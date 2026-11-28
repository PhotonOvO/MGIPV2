#include "MetalRTGIRayTracing.h"

#include <Metal/MTLAccelerationStructure.hpp>
#include <Metal/MTLBuffer.hpp>
#include <Metal/MTLDevice.hpp>
#include <Metal/MTLSampler.hpp>
#include <Metal/MTLTexture.hpp>

// The MSC runtime implementation is emitted once by MetalDDGIRayTracing.cpp;
// this TU only needs the declarations, otherwise the runtime symbols are
// defined twice and the final link fails with duplicate symbols.
#define IR_RUNTIME_METALCPP
#include <metal_irconverter_runtime/metal_irconverter_runtime.h>

#include <cstring>

namespace demo::rhi::metal
{
namespace
{
constexpr uint32_t kSrvCount = 16;    // t0..t15 (T1.3)
constexpr uint32_t kUavCount = 4;     // u0..u3 (T1.3)
constexpr uint32_t kSamplerCount = 5; // s0..s4
constexpr uint32_t kGrsSlots = 4;     // srv, uav, sampler, cbv

MTL::Buffer* newSharedBuffer(MTL::Device* device, uint64_t size, const char* label)
{
  MTL::Buffer* buffer = device->newBuffer(size, MTL::ResourceStorageModeShared);
  if(buffer != nullptr && label != nullptr)
    buffer->setLabel(NS::String::string(label, NS::UTF8StringEncoding));
  return buffer;
}

uint64_t structuredMetadata(uint64_t size)
{
  return size & 0xffffffffull;
}

void releaseBuffer(MTL::Buffer*& buffer)
{
  if(buffer != nullptr)
  {
    buffer->release();
    buffer = nullptr;
  }
}
} // namespace

MetalRTGIRayTracing::~MetalRTGIRayTracing()
{
  destroy();
}

bool MetalRTGIRayTracing::ensureCapacity(MTL::Device* device, uint32_t count)
{
  if(device == nullptr)
    return false;
  while(m_sets.size() < count)
  {
    Set set;
    set.grs = newSharedBuffer(device, kGrsSlots * sizeof(uint64_t), "RTGI.GRS");
    set.srvTable = newSharedBuffer(device, kSrvCount * sizeof(IRDescriptorTableEntry), "RTGI.SRV");
    set.uavTable = newSharedBuffer(device, kUavCount * sizeof(IRDescriptorTableEntry), "RTGI.UAV");
    set.samplerTable = newSharedBuffer(device, kSamplerCount * sizeof(IRDescriptorTableEntry), "RTGI.SMP");
    set.asHeader = newSharedBuffer(device,
      sizeof(IRRaytracingAccelerationStructureGPUHeader) + sizeof(uint32_t), "RTGI.ASHeader");
    set.paramsCBV = newSharedBuffer(device, sizeof(Params), "RTGI.Params");
    if(set.grs == nullptr || set.srvTable == nullptr || set.uavTable == nullptr ||
       set.samplerTable == nullptr || set.asHeader == nullptr || set.paramsCBV == nullptr)
    {
      releaseBuffer(set.grs);
      releaseBuffer(set.srvTable);
      releaseBuffer(set.uavTable);
      releaseBuffer(set.samplerTable);
      releaseBuffer(set.asHeader);
      releaseBuffer(set.paramsCBV);
      return false;
    }
    m_sets.push_back(set);
  }
  return true;
}

void MetalRTGIRayTracing::destroy()
{
  for(Set& set : m_sets)
  {
    releaseBuffer(set.grs);
    releaseBuffer(set.srvTable);
    releaseBuffer(set.uavTable);
    releaseBuffer(set.samplerTable);
    releaseBuffer(set.asHeader);
    releaseBuffer(set.paramsCBV);
  }
  m_sets.clear();
}

MTL::Buffer* MetalRTGIRayTracing::grsBuffer(uint32_t slot) const noexcept
{
  return slot < m_sets.size() ? m_sets[slot].grs : nullptr;
}

void MetalRTGIRayTracing::update(uint32_t slot, const Binding& b, MTL::AccelerationStructure* tlas)
{
  if(slot >= m_sets.size() || tlas == nullptr)
    return;
  const Set& set = m_sets[slot];

  auto* srv = static_cast<IRDescriptorTableEntry*>(set.srvTable->contents());
  auto* uav = static_cast<IRDescriptorTableEntry*>(set.uavTable->contents());
  auto* smp = static_cast<IRDescriptorTableEntry*>(set.samplerTable->contents());
  std::memset(srv, 0, kSrvCount * sizeof(IRDescriptorTableEntry));
  std::memset(uav, 0, kUavCount * sizeof(IRDescriptorTableEntry));
  std::memset(smp, 0, kSamplerCount * sizeof(IRDescriptorTableEntry));

  const auto setTex = [](IRDescriptorTableEntry& entry, uint64_t id)
  {
    entry.gpuVA = 0;
    entry.textureViewID = id;
    entry.metadata = 0;
  };
  setTex(srv[0], b.environmentID);
  setTex(srv[1], b.gbufferPackedID);
  setTex(srv[2], b.depthID);
  if(b.instanceShading != nullptr)
    IRDescriptorTableSetBuffer(&srv[3], b.instanceShading->gpuAddress(),
                              structuredMetadata(b.instanceShadingSize));
  setTex(srv[4], b.gbuffer0ID);
  if(b.vertexArena != nullptr)
    IRDescriptorTableSetBuffer(&srv[5], b.vertexArena->gpuAddress(),
                              structuredMetadata(b.vertexArenaSize));
  if(b.indexArena != nullptr)
    IRDescriptorTableSetBuffer(&srv[6], b.indexArena->gpuAddress(),
                              structuredMetadata(b.indexArenaSize));
  if(b.pointLights != nullptr)
    IRDescriptorTableSetBuffer(&srv[7], b.pointLights->gpuAddress(),
                              structuredMetadata(b.pointLightsSize));
  if(b.spotLights != nullptr)
    IRDescriptorTableSetBuffer(&srv[8], b.spotLights->gpuAddress(),
                              structuredMetadata(b.spotLightsSize));
  setTex(srv[9], b.prevHDRID);

  uint8_t* headerBytes = static_cast<uint8_t*>(set.asHeader->contents());
  uint32_t contributions[1] = {0u};
  IRRaytracingSetAccelerationStructure(
    headerBytes,
    tlas->gpuResourceID(),
    headerBytes + sizeof(IRRaytracingAccelerationStructureGPUHeader),
    set.asHeader->gpuAddress() + sizeof(IRRaytracingAccelerationStructureGPUHeader),
    contributions, 1);
  IRDescriptorTableSetAccelerationStructure(&srv[10], set.asHeader->gpuAddress());
  setTex(srv[11], b.prevDepthID);

  setTex(uav[0], b.outputID);
  if(b.linearSampler != nullptr)
    IRDescriptorTableSetSampler(&smp[0], b.linearSampler, 0.0f);

  std::memcpy(set.paramsCBV->contents(), &b.params, sizeof(Params));

  uint64_t grs[kGrsSlots] = {
    set.srvTable->gpuAddress(),
    set.uavTable->gpuAddress(),
    set.samplerTable->gpuAddress(),
    set.paramsCBV->gpuAddress(),
  };
  std::memcpy(set.grs->contents(), grs, sizeof(grs));
}

void MetalRTGIRayTracing::collectAllocations(std::vector<const MTL::Allocation*>& out) const
{
  const auto add = [&out](MTL::Buffer* buffer)
  {
    if(buffer != nullptr)
      out.push_back(reinterpret_cast<const MTL::Allocation*>(buffer));
  };
  for(const Set& set : m_sets)
  {
    add(set.grs);
    add(set.srvTable);
    add(set.uavTable);
    add(set.samplerTable);
    add(set.asHeader);
    add(set.paramsCBV);
  }
}
} // namespace demo::rhi::metal
