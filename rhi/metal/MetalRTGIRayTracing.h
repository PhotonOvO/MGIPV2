#pragma once

// Metal shader converter (MSC) GRS + descriptor-table binding for the RTGI
// inline-RayQuery kernel. Mirrors MetalDDGIRayTracing but for the screen-space
// RTGI pass: SRV t0=environment, t1=gbuffer, t2=depth, t3=draw data, t10=TLAS;
// UAV u0=RTGI output; sampler s0; CBV b0=RTGI params.
//
// Metal-only; compiled under DEMO_HAS_METAL4.

#include <Metal/Metal.hpp>
#include <cstdint>
#include <vector>

namespace demo::rhi::metal
{
class MetalRTGIRayTracing
{
public:
  // Matches RTGIParams in shaders/rtgi_trace.slang (160 bytes, 16B aligned).
  struct Params
  {
    float viewProjection[16];
    float inverseViewProjection[16];
    float cameraPosition[4];
    float sunDirection[4];
    float sunColor[4];
    float extentAndInvExtent[4];
    float params0[4];
    float params1[4];
  };

  struct Binding
  {
    uint64_t environmentID{0};      // t0
    uint64_t gbufferPackedID{0};    // t1
    uint64_t depthID{0};            // t2
    MTL::Buffer* instanceShading{nullptr}; // t3 (StructuredBuffer<RTGIInstance>)
    uint64_t instanceShadingSize{0};
    MTL::Buffer* drawData{nullptr}; // t3 (StructuredBuffer<DrawUniforms>)
    uint64_t drawDataSize{0};
    uint64_t outputID{0};           // u0 (RWTexture2D)
    MTL::SamplerState* linearSampler{nullptr}; // s0
    Params params{};
  };

  MetalRTGIRayTracing() = default;
  ~MetalRTGIRayTracing();

  bool ensureCapacity(MTL::Device* device, uint32_t count);
  void destroy();
  void update(uint32_t slot, const Binding& binding, MTL::AccelerationStructure* tlas);
  [[nodiscard]] MTL::Buffer* grsBuffer(uint32_t slot) const noexcept;
  void collectAllocations(std::vector<const MTL::Allocation*>& out) const;

private:
  struct Set
  {
    MTL::Buffer* grs{nullptr};
    MTL::Buffer* srvTable{nullptr};
    MTL::Buffer* uavTable{nullptr};
    MTL::Buffer* samplerTable{nullptr};
    MTL::Buffer* asHeader{nullptr};
    MTL::Buffer* paramsCBV{nullptr};
  };
  std::vector<Set> m_sets;
};
} // namespace demo::rhi::metal
