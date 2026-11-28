#pragma once

// Scene ray-tracing acceleration structure. Render-layer facade over the
// backend-agnostic rhi::Device scene-AS interface (Metal implements it; other
// backends no-op). Builds BLAS-per-mesh + instance TLAS from the live scene
// (MeshPool geometry + scene draw-record world transforms) for hardware-RT
// DDGI / reflections. No backend headers are included here (RHI boundary).

#include "../rhi/RHIDevice.h"
#include <glm/glm.hpp>
#include "MeshPool.h"
#include "RenderTypes.h"
#include <cstdint>
#include <functional>
#include <vector>

namespace demo
{
class SceneRayTracingStructure
{
public:
  SceneRayTracingStructure() = default;

  // Rebuild BLAS/TLAS from the current scene via the RHI device. meshLookup maps a
  // draw-record mesh handle to its MeshRecord (MeshPool or scene-transaction). A
  // mesh uses its own vertexBuffer/indexBuffer when present, else the shared arena
  // handles + per-mesh offsets. Returns false on non-RT backends / empty geometry.
  // Per-instance material, in the exact order instances are appended to the TLAS.
  // RTGI indexes this with CommittedInstanceID(), so it must never be reordered.
  // Must match RTInstance in shaders/rt_hit_shading.slang (7 x 16B = 112B).
  struct InstanceShading
  {
    glm::vec4 baseColor{1.0f};                 // rgb albedo
    glm::vec4 material{0.0f, 1.0f, 0.0f, 0.0f}; // x metallic, y roughness, z emissiveStrength, w alphaMode
    glm::vec4 emissive{0.0f};                  // rgb emissiveFactor
    glm::uvec4 geometry{0u, 0u, 48u, 0u};      // x vertexByteOffset, y indexByteOffset, z stride, w flags(bit0 valid)
    glm::vec4 normalRow0{1.0f, 0.0f, 0.0f, 0.0f}; // inverse-transpose(world) 3x3, rows
    glm::vec4 normalRow1{0.0f, 1.0f, 0.0f, 0.0f};
    glm::vec4 normalRow2{0.0f, 0.0f, 1.0f, 0.0f};
  };
  bool rebuild(rhi::Device& device,
               const std::vector<SceneUploadResult::SceneDrawRecord>& drawRecords,
               const std::function<const MeshRecord*(MeshHandle)>& meshLookup,
               rhi::BufferHandle sharedVertexArray = {},
               rhi::BufferHandle sharedIndexArray = {},
               std::vector<InstanceShading>* outInstanceShading = nullptr);

  void destroy(rhi::Device& device);

  [[nodiscard]] bool valid(const rhi::Device& device) const;
  // Native TLAS resource ID for RT shader binding (0 when invalid / unsupported).
  [[nodiscard]] uint64_t tlasResourceID(const rhi::Device& device) const;

private:
  bool m_valid{false};
};
} // namespace demo