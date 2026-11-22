#pragma once

// Scene acceleration structure (BLAS per mesh + instance TLAS) for hardware ray
// tracing on the Metal 4 backend. Foundation for DDGI probe tracing / RT reflections.
//
// Builds triangle BLAS from the shared scene vertex/index arena (MeshPool layout:
// vertexStride 48, position float3 at offset 0) and an instance TLAS from per-draw
// world transforms. The TLAS is bound to RT shaders via
// MTL4::ArgumentTable::setResource(tlas->gpuResourceID(), slot).
//
// Metal-only; compiled under DEMO_HAS_METAL4.

#include <Metal/Metal.hpp>
#include <Metal/MTL4AccelerationStructure.hpp>
#include <Metal/MTL4CommandBuffer.hpp>
#include <Metal/MTLAccelerationStructure.hpp>
#include <cstdint>
#include <vector>

namespace demo::rhi::metal
{
// One triangle mesh referencing the shared vertex/index arena.
struct SceneBlasInput
{
  MTL::Buffer* vertexBuffer{nullptr};   // shared arena
  uint64_t vertexBufferOffset{0};       // bytes into arena for this mesh's vertices
  uint32_t vertexStride{48};            // MeshPool layout
  uint32_t vertexCount{0};
  MTL::Buffer* indexBuffer{nullptr};    // shared arena (uint32)
  uint64_t indexBufferOffset{0};
  uint32_t indexCount{0};               // multiple of 3
};

// One instance referencing a BLAS by index with a world transform (column-major 4x4).
struct SceneInstanceInput
{
  uint32_t blasIndex{0};
  float transform[16]{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
  uint32_t mask{0xFF};
  bool opaque{true};
};

class MetalSceneAccelerationStructure
{
public:
  MetalSceneAccelerationStructure() = default;
  ~MetalSceneAccelerationStructure();

  // Build BLAS + TLAS synchronously on an internal command buffer (Metal 3
  // acceleration-structure encoder, the proven path). Allocates its own scratch +
  // instance buffer; releases prior structures first. Blocks until built.
  bool build(MTL::Device* device,
             const std::vector<SceneBlasInput>& meshes,
             const std::vector<SceneInstanceInput>& instances);

  void destroy();

  [[nodiscard]] MTL::AccelerationStructure* tlas() const noexcept { return m_tlas; }
  [[nodiscard]] bool valid() const noexcept { return m_tlas != nullptr; }
  [[nodiscard]] uint32_t blasCount() const noexcept { return (uint32_t)m_blas.size(); }
  [[nodiscard]] MTL::AccelerationStructure* blas(uint32_t i) const noexcept { return m_blas[i]; }
  [[nodiscard]] MTL::Buffer* scratch() const noexcept { return m_scratch; }
  [[nodiscard]] MTL::Buffer* instanceBuffer() const noexcept { return m_instanceBuffer; }

private:
  std::vector<MTL::AccelerationStructure*> m_blas;
  MTL::AccelerationStructure* m_tlas{nullptr};
  MTL::Buffer* m_instanceBuffer{nullptr};
  MTL::Buffer* m_scratch{nullptr};
  std::vector<MTL::PrimitiveAccelerationStructureDescriptor*> m_blasDescs;
};
} // namespace demo::rhi::metal