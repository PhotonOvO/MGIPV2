#include "MetalDDGIRayTracing.h"

#include <Metal/MTLDevice.hpp>
#include <Metal/MTLBuffer.hpp>
#include <Metal/MTLTexture.hpp>
#include <Metal/MTLSampler.hpp>
#include <Metal/MTLAccelerationStructure.hpp>

#define IR_PRIVATE_IMPLEMENTATION
#define IR_RUNTIME_METALCPP
#include <metal_irconverter_runtime/metal_irconverter_runtime.h>

#include <cstring>

namespace demo::rhi::metal
{
namespace
{
  constexpr uint32_t kSrvCount = 11;     // t0..t10
  constexpr uint32_t kUavCount = 2;      // u0..u1
  constexpr uint32_t kSamplerCount = 5;  // s0..s4
  constexpr uint32_t kGrsSlots = 4;      // srv, uav, sampler, cbv

  MTL::Buffer* newSharedBuffer(MTL::Device* device, uint64_t size, const char* label)
  {
    MTL::Buffer* buffer = device->newBuffer(size, MTL::ResourceStorageModeShared);
    if(buffer != nullptr && label != nullptr)
      buffer->setLabel(NS::String::string(label, NS::UTF8StringEncoding));
    return buffer;
  }

  // Structured-buffer SRV/UAV metadata: buffer byte size in the low 32 bits
  // (stride is baked into the DXIL; see MSC descriptor metadata contract).
  uint64_t structuredMetadata(uint64_t size)
  {
    return size & kIRBufSizeMask;
  }
}

MetalDDGIRayTracing::~MetalDDGIRayTracing()
{
  destroy();
}

bool MetalDDGIRayTracing::ensureCapacity(MTL::Device* device, uint32_t count)
{
  if(device == nullptr)
    return false;
  while(m_sets.size() < count)
  {
    Set s;
    s.grs = newSharedBuffer(device, kGrsSlots * sizeof(uint64_t), "DDGI.RT.GRS");
    s.srvTable = newSharedBuffer(device, kSrvCount * sizeof(IRDescriptorTableEntry), "DDGI.RT.SRV");
    s.uavTable = newSharedBuffer(device, kUavCount * sizeof(IRDescriptorTableEntry), "DDGI.RT.UAV");
    s.samplerTable = newSharedBuffer(device, kSamplerCount * sizeof(IRDescriptorTableEntry), "DDGI.RT.SMP");
    s.asHeader = newSharedBuffer(device,
      sizeof(IRRaytracingAccelerationStructureGPUHeader) + sizeof(uint32_t), "DDGI.RT.ASHeader");
    s.cascadeCBV = newSharedBuffer(device, 16, "DDGI.RT.CascadeCBV");
    if(!s.grs || !s.srvTable || !s.uavTable || !s.samplerTable || !s.asHeader || !s.cascadeCBV)
    {
      auto release = [](MTL::Buffer*& b){ if(b != nullptr){ b->release(); b = nullptr; } };
      release(s.grs); release(s.srvTable); release(s.uavTable);
      release(s.samplerTable); release(s.asHeader); release(s.cascadeCBV);
      return false;
    }
    m_sets.push_back(s);
  }
  return true;
}

void MetalDDGIRayTracing::destroy()
{
  auto release = [](MTL::Buffer*& b){ if(b != nullptr){ b->release(); b = nullptr; } };
  for(Set& s : m_sets)
  {
    release(s.grs); release(s.srvTable); release(s.uavTable);
    release(s.samplerTable); release(s.asHeader); release(s.cascadeCBV);
  }
  m_sets.clear();
}

MTL::Buffer* MetalDDGIRayTracing::grsBuffer(uint32_t slot) const noexcept
{
  return slot < m_sets.size() ? m_sets[slot].grs : nullptr;
}

void MetalDDGIRayTracing::update(uint32_t slot, const Binding& b, MTL::AccelerationStructure* tlas)
{
  if(slot >= m_sets.size() || tlas == nullptr)
    return;
  const Set& s = m_sets[slot];

  auto* srv = static_cast<IRDescriptorTableEntry*>(s.srvTable->contents());
  auto* uav = static_cast<IRDescriptorTableEntry*>(s.uavTable->contents());
  auto* smp = static_cast<IRDescriptorTableEntry*>(s.samplerTable->contents());
  std::memset(srv, 0, kSrvCount * sizeof(IRDescriptorTableEntry));
  std::memset(uav, 0, kUavCount * sizeof(IRDescriptorTableEntry));
  std::memset(smp, 0, kSamplerCount * sizeof(IRDescriptorTableEntry));

  // SRV table t0..t10 (t2/t3 unused -> zeroed). Texture entries carry the
  // bindable resource ID (pool slot ID for non-implicit views).
  const auto setTex = [](IRDescriptorTableEntry& e, uint64_t id)
  {
    e.gpuVA = 0;
    e.textureViewID = id;
    e.metadata = 0;
  };
  setTex(srv[0], b.probesDataID);
  setTex(srv[1], b.globalSDFID);
  if(b.ddgiData) IRDescriptorTableSetBuffer(&srv[4], b.ddgiData->gpuAddress(), structuredMetadata(b.ddgiDataSize));
  setTex(srv[5], b.globalAlbedoID);
  setTex(srv[6], b.environmentID);
  setTex(srv[7], b.probesDataHistoryID);
  setTex(srv[8], b.probesDistanceHistoryID);
  setTex(srv[9], b.probesIrradianceHistoryID);

  // TLAS AS header at t10.
  uint8_t* headerBytes = static_cast<uint8_t*>(s.asHeader->contents());
  uint32_t contributions[1] = {0u};
  IRRaytracingSetAccelerationStructure(
    headerBytes,
    tlas->gpuResourceID(),
    headerBytes + sizeof(IRRaytracingAccelerationStructureGPUHeader),
    s.asHeader->gpuAddress() + sizeof(IRRaytracingAccelerationStructureGPUHeader),
    contributions, 1);
  IRDescriptorTableSetAccelerationStructure(&srv[10], s.asHeader->gpuAddress());

  // UAV table u0..u1.
  if(b.activeProbes) IRDescriptorTableSetBuffer(&uav[0], b.activeProbes->gpuAddress(), structuredMetadata(b.activeProbesSize));
  setTex(uav[1], b.probesTraceID);

  // Sampler table s0..s4.
  if(b.linearSampler) IRDescriptorTableSetSampler(&smp[0], b.linearSampler, 0.0f);
  if(b.sdfSampler) IRDescriptorTableSetSampler(&smp[1], b.sdfSampler, 0.0f);
  if(b.dataHistorySampler) IRDescriptorTableSetSampler(&smp[2], b.dataHistorySampler, 0.0f);
  if(b.distanceHistorySampler) IRDescriptorTableSetSampler(&smp[3], b.distanceHistorySampler, 0.0f);
  if(b.irradianceHistorySampler) IRDescriptorTableSetSampler(&smp[4], b.irradianceHistorySampler, 0.0f);

  // Cascade push CBV (b0).
  std::memset(s.cascadeCBV->contents(), 0, 16);
  std::memcpy(s.cascadeCBV->contents(), &b.cascadeIndex, sizeof(uint32_t));

  // GRS = [srvTable, uavTable, samplerTable, cbv] GPU addresses.
  uint64_t grs[kGrsSlots] = {
    s.srvTable->gpuAddress(),
    s.uavTable->gpuAddress(),
    s.samplerTable->gpuAddress(),
    s.cascadeCBV->gpuAddress(),
  };
  std::memcpy(s.grs->contents(), grs, sizeof(grs));
}

void MetalDDGIRayTracing::collectAllocations(std::vector<const MTL::Allocation*>& out) const
{
  auto add = [&out](MTL::Buffer* b){ if(b != nullptr) out.push_back(reinterpret_cast<const MTL::Allocation*>(b)); };
  for(const Set& s : m_sets)
  {
    add(s.grs); add(s.srvTable); add(s.uavTable);
    add(s.samplerTable); add(s.asHeader); add(s.cascadeCBV);
  }
}
} // namespace demo::rhi::metal
