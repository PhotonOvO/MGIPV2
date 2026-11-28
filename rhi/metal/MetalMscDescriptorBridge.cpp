#include "MetalMscDescriptorBridge.h"

#include "MetalCommandAllocator.h"
#include "MetalCommandBuffer.h"
#include "MetalResourceTable.h"

#include <Metal/Metal.hpp>

#if __has_include(<metal_irconverter_runtime/metal_irconverter_runtime.h>)
#define DEMO_HAS_MSC_RUNTIME_HEADER 1
#define IR_PRIVATE_IMPLEMENTATION
#define IR_RUNTIME_METALCPP
#include <metal_irconverter_runtime/metal_irconverter_runtime.h>
#else
#define DEMO_HAS_MSC_RUNTIME_HEADER 0
#endif

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace demo::rhi::metal {

namespace {

inline NS::Object* asObj(MTL::Buffer* p) noexcept { return reinterpret_cast<NS::Object*>(p); }
inline NS::Object* asObj(MTL::Texture* p) noexcept { return reinterpret_cast<NS::Object*>(p); }
inline NS::Object* asObj(MTL::SamplerState* p) noexcept { return reinterpret_cast<NS::Object*>(p); }
inline NS::Object* asObj(MTL::AccelerationStructure* p) noexcept { return reinterpret_cast<NS::Object*>(p); }

const MetalBoundTable* findBoundTable(
  const std::vector<MetalBoundTable>& tables, uint32_t slot) noexcept
{
  for(const MetalBoundTable& entry : tables)
  {
    if(entry.slot == slot)
      return &entry;
  }
  return nullptr;
}

const MetalRootValue* findRootValue(
  const std::vector<MetalRootValue>& roots, uint32_t slot) noexcept
{
  for(const MetalRootValue& entry : roots)
  {
    if(entry.slot == slot)
      return &entry;
  }
  return nullptr;
}

}  // namespace

uint64_t materializeMscGlobalRootSignature(
  MetalCommandBuffer& commandBuffer,
  const MetalEncoderBindingState& state,
  const MetalPipelineRecord& pipeline)
{
#if !DEMO_HAS_MSC_RUNTIME_HEADER
  (void)commandBuffer;
  (void)state;
  (void)pipeline;
  throw std::runtime_error(
    "Metal MSC descriptor bridge is unavailable (metal_irconverter_runtime.h not found)");
#else
  const uint32_t srvCount = std::max(pipeline.bindingLayout.mscSrvCount, 1u);
  const uint32_t uavCount = std::max(pipeline.bindingLayout.mscUavCount, 1u);
  const uint32_t smpCount = std::max(pipeline.bindingLayout.mscSamplerCount, 1u);

  const MetalRootDataAllocation srvAlloc = commandBuffer.allocator().allocateArgumentData(
    static_cast<uint64_t>(srvCount) * sizeof(IRDescriptorTableEntry), 16u);
  const MetalRootDataAllocation uavAlloc = commandBuffer.allocator().allocateArgumentData(
    static_cast<uint64_t>(uavCount) * sizeof(IRDescriptorTableEntry), 16u);
  const MetalRootDataAllocation smpAlloc = commandBuffer.allocator().allocateArgumentData(
    static_cast<uint64_t>(smpCount) * sizeof(IRDescriptorTableEntry), 16u);

  auto* srvEntries = reinterpret_cast<IRDescriptorTableEntry*>(
    static_cast<uint8_t*>(srvAlloc.buffer->contents()) + srvAlloc.offset);
  auto* uavEntries = reinterpret_cast<IRDescriptorTableEntry*>(
    static_cast<uint8_t*>(uavAlloc.buffer->contents()) + uavAlloc.offset);
  auto* smpEntries = reinterpret_cast<IRDescriptorTableEntry*>(
    static_cast<uint8_t*>(smpAlloc.buffer->contents()) + smpAlloc.offset);

  std::memset(srvEntries, 0, static_cast<size_t>(srvCount) * sizeof(IRDescriptorTableEntry));
  std::memset(uavEntries, 0, static_cast<size_t>(uavCount) * sizeof(IRDescriptorTableEntry));
  std::memset(smpEntries, 0, static_cast<size_t>(smpCount) * sizeof(IRDescriptorTableEntry));

  const auto writeTextureEntry = [&](IRDescriptorTableEntry& dst, TextureViewHandle viewHandle)
  {
    if(viewHandle.isNull())
      return;
    const MetalTextureViewRecord* view = commandBuffer.resources().tryGetTextureView(viewHandle);
    if(view == nullptr)
      throw std::runtime_error("Metal MSC bridge references a stale texture view");
    uint64_t id = view->resourceId;
    if(id == 0 && view->nativeTextureView != nullptr)
      id = view->nativeTextureView->gpuResourceID()._impl;
    dst.gpuVA = 0;
    dst.textureViewID = id;
    dst.metadata = 0;
    commandBuffer.trackTextureView(viewHandle);
    if(view->parentTexture.isValid())
    {
      if(const MetalTextureRecord* parent = commandBuffer.resources().tryGetTexture(view->parentTexture))
      {
        commandBuffer.trackTexture(view->parentTexture);
        if(parent->nativeTexture != nullptr)
          commandBuffer.retainNative(asObj(parent->nativeTexture));
      }
    }
    if(view->nativeTextureView != nullptr)
      commandBuffer.retainNative(asObj(view->nativeTextureView));
  };

  const auto writeBufferEntry = [&](IRDescriptorTableEntry& dst, const MetalArgumentValue& value)
  {
    if(value.buffer.isNull())
      return;
    const MetalBufferRecord* buf = commandBuffer.resources().tryGetBuffer(value.buffer);
    if(buf == nullptr || buf->nativeBuffer == nullptr)
      throw std::runtime_error("Metal MSC bridge references a stale buffer");
    const uint64_t byteOffset = value.offset;
    const uint64_t byteSize = value.size != 0u
      ? value.size
      : (buf->desc.size > byteOffset ? buf->desc.size - byteOffset : 0u);
    IRDescriptorTableSetBuffer(
      &dst,
      buf->nativeBuffer->gpuAddress() + byteOffset,
      byteSize & kIRBufSizeMask);
    commandBuffer.trackBuffer(value.buffer);
    commandBuffer.retainNative(asObj(buf->nativeBuffer));
  };

  const auto writeAccelerationStructureEntry = [&](IRDescriptorTableEntry& dst,
                                                   AccelerationStructureHandle asHandle)
  {
    if(asHandle.isNull())
      return;
    const MetalAccelerationStructureRecord* accel =
      commandBuffer.resources().tryGetAccelerationStructure(asHandle);
    if(accel == nullptr || accel->nativeAS == nullptr)
      throw std::runtime_error("Metal MSC bridge references a stale acceleration structure");
    const uint64_t headerBytes =
      sizeof(IRRaytracingAccelerationStructureGPUHeader) + sizeof(uint32_t);
    const MetalRootDataAllocation headerAlloc =
      commandBuffer.allocator().allocateArgumentData(headerBytes, 16u);
    uint8_t* headerPtr = static_cast<uint8_t*>(headerAlloc.buffer->contents()) + headerAlloc.offset;
    uint32_t contributions[1] = {0u};
    IRRaytracingSetAccelerationStructure(
      headerPtr,
      accel->nativeAS->gpuResourceID(),
      headerPtr + sizeof(IRRaytracingAccelerationStructureGPUHeader),
      headerAlloc.gpuAddress + sizeof(IRRaytracingAccelerationStructureGPUHeader),
      contributions,
      1u);
    IRDescriptorTableSetAccelerationStructure(&dst, headerAlloc.gpuAddress);
    commandBuffer.trackAccelerationStructure(asHandle);
    commandBuffer.retainNative(asObj(accel->nativeAS));
  };

  // --- Slot 0: SRV table (t0..t(srvCount-1)) ---
  if(const MetalBoundTable* srvBound = findBoundTable(state.tables, 0u))
  {
    const MetalArgumentTableRecord* table =
      commandBuffer.resources().tryGetArgumentTable(srvBound->table);
    if(table == nullptr)
      throw std::runtime_error("Metal MSC SRV argument table is stale");
    commandBuffer.trackArgumentTable(srvBound->table);
    for(const MetalArgumentValue& val : table->values)
    {
      if(!val.written)
        continue;
      const uint32_t reg = val.binding + val.arrayElement;
      if(reg >= srvCount)
        continue;
      switch(val.type)
      {
      case ArgumentType::sampledTexture:
        writeTextureEntry(srvEntries[reg], val.textureView);
        break;
      case ArgumentType::storageBuffer:
      case ArgumentType::uniformBuffer:
        writeBufferEntry(srvEntries[reg], val);
        break;
      case ArgumentType::accelerationStructure:
        writeAccelerationStructureEntry(srvEntries[reg], val.accelerationStructure);
        break;
      default:
        break;
      }
    }
  }

  // --- Slot 1: UAV table (u0..u(uavCount-1)) ---
  if(const MetalBoundTable* uavBound = findBoundTable(state.tables, 1u))
  {
    const MetalArgumentTableRecord* table =
      commandBuffer.resources().tryGetArgumentTable(uavBound->table);
    if(table == nullptr)
      throw std::runtime_error("Metal MSC UAV argument table is stale");
    commandBuffer.trackArgumentTable(uavBound->table);
    for(const MetalArgumentValue& val : table->values)
    {
      if(!val.written)
        continue;
      const uint32_t reg = val.binding + val.arrayElement;
      if(reg >= uavCount)
        continue;
      switch(val.type)
      {
      case ArgumentType::storageTexture:
        writeTextureEntry(uavEntries[reg], val.textureView);
        break;
      case ArgumentType::storageBuffer:
        writeBufferEntry(uavEntries[reg], val);
        break;
      default:
        break;
      }
    }
  }

  // --- Slot 2: Sampler table (s0..s(smpCount-1)) ---
  if(const MetalBoundTable* smpBound = findBoundTable(state.tables, 2u))
  {
    const MetalArgumentTableRecord* table =
      commandBuffer.resources().tryGetArgumentTable(smpBound->table);
    if(table == nullptr)
      throw std::runtime_error("Metal MSC sampler argument table is stale");
    commandBuffer.trackArgumentTable(smpBound->table);
    for(const MetalArgumentValue& val : table->values)
    {
      if(!val.written || val.type != ArgumentType::sampler || val.sampler.isNull())
        continue;
      const uint32_t reg = val.binding + val.arrayElement;
      if(reg >= smpCount)
        continue;
      const MetalSamplerRecord* sampler = commandBuffer.resources().tryGetSampler(val.sampler);
      if(sampler == nullptr || sampler->nativeSampler == nullptr)
        throw std::runtime_error("Metal MSC bridge references a stale sampler");
      IRDescriptorTableSetSampler(&smpEntries[reg], sampler->nativeSampler, 0.0f);
      commandBuffer.trackSampler(val.sampler);
      commandBuffer.retainNative(asObj(sampler->nativeSampler));
    }
  }

  // --- CBV b0: prefer slot 3 uniformBuffer (for large CBVs > 128B, 100% portable
  // with Vulkan/D3D12), else fall back to root slot 0 inline constants (<= 128B). ---
  uint64_t cbvGpuAddress = 0;
  if(const MetalBoundTable* cbvBound = findBoundTable(state.tables, 3u))
  {
    const MetalArgumentTableRecord* table =
      commandBuffer.resources().tryGetArgumentTable(cbvBound->table);
    if(table == nullptr)
      throw std::runtime_error("Metal MSC CBV argument table is stale");
    commandBuffer.trackArgumentTable(cbvBound->table);
    for(const MetalArgumentValue& val : table->values)
    {
      if(!val.written || val.binding != 0u || val.buffer.isNull())
        continue;
      const MetalBufferRecord* buf = commandBuffer.resources().tryGetBuffer(val.buffer);
      if(buf == nullptr || buf->nativeBuffer == nullptr)
        throw std::runtime_error("Metal MSC CBV references a stale buffer");
      cbvGpuAddress = buf->nativeBuffer->gpuAddress() + val.offset;
      commandBuffer.trackBuffer(val.buffer);
      commandBuffer.retainNative(asObj(buf->nativeBuffer));
      break;
    }
  }
  if(cbvGpuAddress == 0)
  {
    if(const MetalRootValue* root = findRootValue(state.roots, 0u);
       root != nullptr && !root->constants.empty())
    {
      const uint64_t paddedSize = std::max<uint64_t>((root->constants.size() + 15u) & ~15ull, 16u);
      const MetalRootDataAllocation cbvAlloc =
        commandBuffer.allocator().allocateArgumentData(paddedSize, 16u);
      uint8_t* dst = static_cast<uint8_t*>(cbvAlloc.buffer->contents()) + cbvAlloc.offset;
      std::memset(dst, 0, static_cast<size_t>(paddedSize));
      std::memcpy(dst, root->constants.data(), root->constants.size());
      cbvGpuAddress = cbvAlloc.gpuAddress;
    }
    else
    {
      const MetalRootDataAllocation emptyCbv =
        commandBuffer.allocator().allocateArgumentData(16u, 16u);
      std::memset(static_cast<uint8_t*>(emptyCbv.buffer->contents()) + emptyCbv.offset, 0, 16u);
      cbvGpuAddress = emptyCbv.gpuAddress;
    }
  }

  // --- Global Root Signature (4 x uint64 GPU pointers: SRV, UAV, Sampler, CBV) ---
  const uint64_t grs[4] = {
    srvAlloc.gpuAddress,
    uavAlloc.gpuAddress,
    smpAlloc.gpuAddress,
    cbvGpuAddress,
  };
  const MetalRootDataAllocation grsAlloc =
    commandBuffer.allocator().allocateRootData(std::as_bytes(std::span{grs}), 16u);
  return grsAlloc.gpuAddress;
#endif
}

}  // namespace demo::rhi::metal
