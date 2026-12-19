#pragma once

#include <chrono>
#include <filesystem>
#include <optional>
#include <span>
#include <vector>
#include <mgif/scene_editor/GltfSource.h>

namespace demo::app
{
  // Main-thread polling only. Never retain references to the live document.
  class SceneFileWatch
  {
    using Clock = std::chrono::steady_clock;
    struct Stamp
    {
      std::filesystem::path path;
      std::filesystem::file_time_type modified;
      std::uintmax_t bytes;
      bool operator==(const Stamp&) const = default;
    };
    using Files = std::vector<Stamp>;
    Files m_baseline, m_candidate, m_scratch;
    Clock::time_point m_next{}, m_changed{};

    bool append(const std::filesystem::path& path)
    {
      namespace fs = std::filesystem;
      std::error_code ec;
      const auto modified = fs::last_write_time(path, ec);
      if(ec) return false;
      const auto bytes = fs::file_size(path, ec);
      if(ec || !bytes) return false;
      m_scratch.push_back({path, modified, bytes});
      return true;
    }

  public:
    void reset()
    {
      m_baseline.clear();
      m_candidate.clear();
      m_next = {};
    }

    [[nodiscard]] bool changed(const std::filesystem::path& source,
                               std::span<const editor::GltfDependency> dependencies,
                               Clock::time_point now)
    {
      if(source.empty()) { reset(); return false; }
      if(!m_baseline.empty() && m_baseline.front().path != source) reset();
      if(now < m_next) return false;
      m_next = now + std::chrono::milliseconds(500);
      m_scratch.clear();
      if(!append(source)) { m_candidate.clear(); return false; }
      for(const auto& dependency : dependencies)
      {
        if(dependency.resolvedPath.empty()) continue;
        // A Blender export may replace a sidecar with a newly named file.
        // Once the root changed the bounded loader resolves the new manifest.
        if(!append(dependency.resolvedPath) &&
           (m_baseline.empty() || m_scratch.front() == m_baseline.front()))
        {
          m_candidate.clear();
          return false;
        }
      }
      if(m_baseline.empty() || m_scratch == m_baseline)
      {
        if(m_baseline.empty()) m_baseline.swap(m_scratch);
        m_candidate.clear();
        return false;
      }
      if(m_candidate != m_scratch)
      {
        m_candidate.swap(m_scratch);
        m_changed = now;
        return false;
      }
      if(now - m_changed < std::chrono::seconds(1)) return false;
      m_baseline.swap(m_candidate);
      m_candidate.clear();
      return true;
    }
  };
}
