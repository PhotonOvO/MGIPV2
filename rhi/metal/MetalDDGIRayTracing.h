#pragma once

// Metal shader converter (MSC) GRS + descriptor-table binding for the DDGI
// inline-RayQuery probe trace kernel. Builds the global root signature (GRS)
// argument buffer, the SRV/UAV/sampler descriptor tables, the TLAS acceleration
// structure GPU header, and the cascade push-constant CBV, then exposes the GRS
// GPU address for binding at kIRArgumentBufferBindPoint.
//
// IMPORTANT: the GRS/descriptor tables are CPU-written, GPU-read shared memory.
// Per the MSC "top-level argument buffer synchronization" contract, every
// in-flight dispatch needs its OWN set (otherwise the GPU only sees the last
// CPU write). Sets are indexed by the caller's frame*cascade slot.
//
// Metal-only; compiled under DEMO_HAS_METAL4.

#include <Metal/Metal.hpp>
#include <cstdint>
#include <vector>

namespace demo::rhi::metal
{
class MetalDDGIRayTracing
{
public:
  // Native resources for one DDGI trace dispatch (resolved from RHI handles by
  // MetalDevice). Texture bindings use the record's bindable resource ID (for
  // pool views this is the TextureViewPool slot ID, NOT the native view object's
  // own gpuResourceID).
  struct Binding
  {
    uint64_t probesDataID{0};              // t0
    uint64_t globalSDFID{0};               // t1
    MTL::Buffer* ddgiData{nullptr};        // t4 (StructuredBuffer, 1 elem)
    uint64_t ddgiDataSize{0};
    uint64_t globalAlbedoID{0};            // t5
    uint64_t environmentID{0};             // t6
    uint64_t probesDataHistoryID{0};       // t7
    uint64_t probesDistanceHistoryID{0};   // t8
    uint64_t probesIrradianceHistoryID{0}; // t9
    MTL::Buffer* activeProbes{nullptr};    // u0 (RWStructuredBuffer)
    uint64_t activeProbesSize{0};
    uint64_t probesTraceID{0};             // u1 (RWTexture2D)
    MTL::SamplerState* linearSampler{nullptr};      // s0
    MTL::SamplerState* sdfSampler{nullptr};         // s1
    MTL::SamplerState* dataHistorySampler{nullptr}; // s2
    MTL::SamplerState* distanceHistorySampler{nullptr};     // s3
    MTL::SamplerState* irradianceHistorySampler{nullptr};   // s4
    uint32_t cascadeIndex{0};                       // b0 CBV
  };

  MetalDDGIRayTracing() = default;
  ~MetalDDGIRayTracing();

  // Grow to at least `count` independent argument sets (idempotent).
  bool ensureCapacity(MTL::Device* device, uint32_t count);
  void destroy();
  [[nodiscard]] uint32_t setCount() const noexcept { return static_cast<uint32_t>(m_sets.size()); }

  // Fill one set's descriptor tables + AS header + CBV + GRS for a dispatch.
  void update(uint32_t slot, const Binding& binding, MTL::AccelerationStructure* tlas);

  [[nodiscard]] MTL::Buffer* grsBuffer(uint32_t slot) const noexcept;

  // Append every buffer this helper owns so the command buffer can make them
  // resident alongside the TLAS/BLAS.
  void collectAllocations(std::vector<const MTL::Allocation*>& out) const;

private:
  struct Set
  {
    MTL::Buffer* grs{nullptr};          // 4 x uint64 (table GPU addresses)
    MTL::Buffer* srvTable{nullptr};     // 11 entries t0..t10
    MTL::Buffer* uavTable{nullptr};     // 2 entries u0..u1
    MTL::Buffer* samplerTable{nullptr}; // 5 entries s0..s4
    MTL::Buffer* asHeader{nullptr};     // GPU header + instance contribution
    MTL::Buffer* cascadeCBV{nullptr};   // FlaxDDGICascadePush (uint)
  };
  std::vector<Set> m_sets;
};
} // namespace demo::rhi::metal
