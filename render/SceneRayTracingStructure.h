#pragma once

// Scene ray-tracing acceleration structure. Render-layer facade over the
// backend-agnostic rhi::Device scene-AS interface (Metal implements it; other
// backends no-op). Builds BLAS-per-mesh + instance TLAS from the live scene
// (MeshPool geometry + scene draw-record world transforms) for hardware-RT
// DDGI / reflections. No backend headers are included here (RHI boundary).

#include "../rhi/RHIDevice.h"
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
  bool rebuild(rhi::Device& device,
               const std::vector<SceneUploadResult::SceneDrawRecord>& drawRecords,
               const std::function<const MeshRecord*(MeshHandle)>& meshLookup,
               rhi::BufferHandle sharedVertexArray = {},
               rhi::BufferHandle sharedIndexArray = {});

  void destroy(rhi::Device& device);

  [[nodiscard]] bool valid(const rhi::Device& device) const;
  // Native TLAS resource ID for RT shader binding (0 when invalid / unsupported).
  [[nodiscard]] uint64_t tlasResourceID(const rhi::Device& device) const;

private:
  bool m_valid{false};
};
} // namespace demo