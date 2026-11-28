#pragma once

// Metal shader converter (MSC) GRS + descriptor-table binding for the RTGI
// inline-RayQuery kernel. Mirrors MetalDDGIRayTracing but for the screen-space
// RTGI pass: SRV t0=environment, t1=gbuffer1, t2=depth, t3=instance shading,
// t4=gbuffer0, t5/t6=vertex/index arena, t7/t8=point/spot lights, t9=prev HDR,
// t10=TLAS, t11=prev depth (t12..t15 reserved); UAV u0=RTGI output; sampler s0;
// CBV b0=RTGI params. Shared by the diffuse and reflection kernels (T1.3).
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
  // Matches RTGIParams in shaders/rtgi_trace.slang (256 bytes, 16B aligned).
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
    float prevViewProjection[16];
    float params2[4];
    float params3[4];
    float params4[4];
  };

  struct Binding
  {
    uint64_t environmentID{0};      // t0
    uint64_t gbufferPackedID{0};    // t1
    uint64_t depthID{0};            // t2
    MTL::Buffer* instanceShading{nullptr}; // t3 (StructuredBuffer<RTGIInstance>)
    uint64_t instanceShadingSize{0};
    uint64_t gbuffer0ID{0};         // t4 (baseColor + roughness)
    MTL::Buffer* vertexArena{nullptr}; // t5 (ByteAddressBuffer)
    uint64_t vertexArenaSize{0};
    MTL::Buffer* indexArena{nullptr};  // t6 (ByteAddressBuffer)
    uint64_t indexArenaSize{0};
    MTL::Buffer* pointLights{nullptr}; // t7 (StructuredBuffer)
    uint64_t pointLightsSize{0};
    MTL::Buffer* spotLights{nullptr};  // t8 (StructuredBuffer)
    uint64_t spotLightsSize{0};
    uint64_t prevHDRID{0};          // t9
    uint64_t prevDepthID{0};        // t11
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
