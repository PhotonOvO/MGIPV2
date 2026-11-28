#pragma once

#include "SceneAsset.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace demo {

struct SceneProxyResolveOptions {
  bool enableTerrain{true};
  bool enableFoliage{true};
  bool hideProxies{true};
  uint32_t maxTerrainSubdivisions{256u};
  uint32_t maxInstancesPerFoliageProxy{2500u};
};

struct SceneProxyResolutionStats {
  uint32_t terrainProxyCount{0u};
  uint32_t foliageProxyCount{0u};
  uint32_t hiddenProxyNodes{0u};
  uint32_t generatedTerrainMeshes{0u};
  uint32_t generatedFoliagePrototypes{0u};
  uint32_t generatedFoliageInstances{0u};
  std::vector<std::string> warnings;

  [[nodiscard]] bool hasProxies() const noexcept {
    return terrainProxyCount > 0u || foliageProxyCount > 0u;
  }
};

// Pure-CPU resolver that expands Blender-authored placeholder nodes (marked via
// glTF node.extras custom properties) into renderer-ready geometry and
// instanced SceneNodes inside SceneAsset. Keeps all backend/RHI layers
// completely unaware of DCC conventions.
class SceneProxyResolver {
public:
  static SceneProxyResolutionStats resolve(SceneAsset& asset);
  static SceneProxyResolutionStats resolve(SceneAsset& asset,
                                           const SceneProxyResolveOptions& options);
};

}  // namespace demo
