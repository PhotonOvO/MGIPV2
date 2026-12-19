#include "app/SceneFileWatch.h"
#include "render/DebugResourceRegistry.h"
#include "render/RenderTelemetry.h"

#include <tiny_gltf.h>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>

namespace
{
class Exports final : public demo::DebugResourceRegistry
{
public:
  unsigned calls{};
  bool supports(demo::DebugResource resource) const noexcept override
  {
    return resource == demo::DebugResource::outputLdr;
  }
private:
  bool writeResource(demo::DebugResource, const char*) override
  {
    if(++calls == 1) throw std::runtime_error("write failed");
    return true;
  }
};
}

int main()
{
  using namespace std::chrono_literals;
  using namespace demo;
  GltfLoader loader;
  tinygltf::Model source;
  source.asset.version = "2.0";
  source.asset.generator = "Blender";
  source.extensionsUsed = {"KHR_materials_clearcoat"};
  source.extensionsRequired = source.extensionsUsed;
  GltfModel active;
  active.name = "original";
  if(loader.decodeRuntime(source, {}, std::nullopt, {}, active) ||
     active.name != "original" || loader.getLastError().find("KHR_materials_clearcoat") == std::string::npos)
    return 8;

  RuntimeProfileSnapshot profile{};
  profile.gpuValid = true;
  profile.passNames = {"opaque", "missing", "unavailable", "invalid"};
  profile.gpuPassDurationsMs = {2.5, 0., 17., std::numeric_limits<double>::quiet_NaN()};
  profile.gpuPassAvailable = {1, 1, 0, 1};
  if(RenderTelemetry::from(profile).availablePasses) return 1;
  profile.identity.submission = {{1, 2}, 42};
  const auto summary = RenderTelemetry::from(profile);
  if(summary.availablePasses != 2 || summary.gpuPassSumMs != 2.5 ||
     summary.identity.submission.value != 42) return 2;

  Exports exports;
  if(exports.exportResource(DebugResource::outputHdr, "image") ||
     exports.exportResource(DebugResource::outputLdr, nullptr) || exports.calls) return 3;
  try
  {
    (void)exports.exportResource(DebugResource::outputLdr, "image");
    return 4;
  }
  catch(const std::runtime_error&) {}
  if(!exports.exportResource(DebugResource::outputLdr, "image") ||
     exports.stats().failed != 3 || exports.stats().written != 1) return 5;

  namespace fs = std::filesystem;
  const auto start = std::chrono::steady_clock::now();
  const auto dir = fs::temp_directory_path() /
      ("mgif-watch-" + std::to_string(start.time_since_epoch().count()));
  if(!fs::create_directory(dir)) return 6;
  const auto model = dir / "scene.gltf";
  const auto buffer = dir / "mesh.bin";
  std::ofstream(model) << "{}";
  std::ofstream(buffer) << "a";
  editor::GltfDependency dependency;
  dependency.resolvedPath = buffer;
  const std::span<const editor::GltfDependency> dependencies(&dependency, 1);
  app::SceneFileWatch watch;
  bool ok = !watch.changed(model, dependencies, start);
  std::ofstream(buffer) << "new";
  ok &= !watch.changed(model, dependencies, start + 500ms);
  std::ofstream(buffer) << "complete";
  ok &= !watch.changed(model, dependencies, start + 1s);
  ok &= !watch.changed(model, dependencies, start + 1500ms);
  ok &= watch.changed(model, dependencies, start + 2s);
  ok &= !watch.changed(model, dependencies, start + 3s);
  fs::remove(buffer);
  fs::remove(model);
  fs::remove(dir);
  return ok ? 0 : 7;
}
