#pragma once

#include <cstdint>

namespace demo
{
  enum class DebugResource : std::uint8_t { outputLdr, outputHdr, sharcPairs };

  struct DebugExportStats
  {
    std::uint64_t requested{};
    std::uint64_t written{};
    std::uint64_t failed{};
  };

  // Session-owned. Export only at a recording boundary. Consumers never retain
  // resource handles, descriptors or pointers into frame-owned GPU memory.
  class DebugResourceRegistry
  {
  public:
    virtual ~DebugResourceRegistry() = default;
    [[nodiscard]] virtual bool supports(DebugResource resource) const noexcept = 0;
    [[nodiscard]] DebugExportStats stats() const noexcept { return m_stats; }

    // Called by the session owner after draining recording. No resource is
    // looked up on capability queries or until a valid request arrives.
    [[nodiscard]] bool exportResource(DebugResource resource, const char* path)
    {
      ++m_stats.requested;
      if(!path || !*path || m_exporting || !supports(resource))
      {
        ++m_stats.failed;
        return false;
      }
      m_exporting = true;
      struct Finish
      {
        bool& active;
        DebugExportStats& stats;
        bool written{};
        ~Finish()
        {
          active = false;
          if(written) ++stats.written;
          else ++stats.failed;
        }
      } finish{m_exporting, m_stats};
      finish.written = writeResource(resource, path);
      return finish.written;
    }

  private:
    virtual bool writeResource(DebugResource resource, const char* path) = 0;
    DebugExportStats m_stats{};
    bool m_exporting{};
  };
}
