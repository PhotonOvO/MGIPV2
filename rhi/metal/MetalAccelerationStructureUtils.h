#pragma once

#include "../RHIAccelerationStructure.h"
#include "MetalResourceTable.h"

#include <Metal/MTL4AccelerationStructure.hpp>
#include <Metal/MTLAccelerationStructure.hpp>
#include <Metal/MTLBuffer.hpp>
#include <Foundation/NSArray.hpp>

#include <stdexcept>
#include <vector>

namespace demo::rhi::metal {

[[nodiscard]] inline MTL::AccelerationStructureUsage toMetalASUsage(
  AccelerationStructureBuildFlags flags) noexcept
{
  NS::UInteger usage = MTL::AccelerationStructureUsageNone;
  if(any(flags & AccelerationStructureBuildFlags::allowUpdate))
    usage |= MTL::AccelerationStructureUsageRefit;
  if(any(flags & AccelerationStructureBuildFlags::preferFastBuild))
    usage |= MTL::AccelerationStructureUsagePreferFastBuild;
  if(any(flags & AccelerationStructureBuildFlags::preferFastTrace))
    usage |= MTL::AccelerationStructureUsagePreferFastIntersection;
  if(any(flags & AccelerationStructureBuildFlags::allowCompaction))
    usage |= MTL::AccelerationStructureUsageMinimizeMemory;
  return static_cast<MTL::AccelerationStructureUsage>(usage);
}

struct Metal4ASDescriptorOwner
{
  MTL4::AccelerationStructureDescriptor* descriptor{nullptr};
  std::vector<MTL::Buffer*> referencedBuffers;

  Metal4ASDescriptorOwner() = default;
  ~Metal4ASDescriptorOwner()
  {
    if(descriptor != nullptr)
      descriptor->release();
  }
  Metal4ASDescriptorOwner(const Metal4ASDescriptorOwner&) = delete;
  Metal4ASDescriptorOwner& operator=(const Metal4ASDescriptorOwner&) = delete;
  Metal4ASDescriptorOwner(Metal4ASDescriptorOwner&& other) noexcept
    : descriptor(other.descriptor),
      referencedBuffers(std::move(other.referencedBuffers))
  {
    other.descriptor = nullptr;
  }
  Metal4ASDescriptorOwner& operator=(Metal4ASDescriptorOwner&& other) noexcept
  {
    if(this != &other)
    {
      if(descriptor != nullptr)
        descriptor->release();
      descriptor = other.descriptor;
      referencedBuffers = std::move(other.referencedBuffers);
      other.descriptor = nullptr;
    }
    return *this;
  }
};

// Builds a Metal 4 Primitive or Instance acceleration-structure descriptor from a
// portable RHI build description. When requireBufferAddresses is false (size query
// before buffers are bound), missing buffer handles fall back to zero ranges.
[[nodiscard]] inline Metal4ASDescriptorOwner buildMetal4ASDescriptor(
  const AccelerationStructureBuildDesc& desc,
  const MetalResourceTable& resources,
  bool requireBufferAddresses)
{
  Metal4ASDescriptorOwner out;
  const MTL::AccelerationStructureUsage usage = toMetalASUsage(desc.buildFlags);

  if(desc.type == AccelerationStructureType::bottomLevel)
  {
    std::vector<MTL4::AccelerationStructureTriangleGeometryDescriptor*> geoDescs;
    geoDescs.reserve(desc.geometries.size());
    try
    {
      for(const RTTriangleGeometryDesc& g : desc.geometries)
      {
        auto* tri = MTL4::AccelerationStructureTriangleGeometryDescriptor::alloc()->init();
        geoDescs.push_back(tri);
        tri->setVertexFormat(MTL::AttributeFormatFloat3);
        tri->setVertexStride(g.vertexStride);
        tri->setIndexType(g.indexFormat == IndexFormat::uint16
                            ? MTL::IndexTypeUInt16
                            : MTL::IndexTypeUInt32);
        tri->setTriangleCount(g.indexCount / 3u);
        tri->setOpaque(any(g.flags & RTGeometryFlags::opaque));
        tri->setAllowDuplicateIntersectionFunctionInvocation(
          !any(g.flags & RTGeometryFlags::noDuplicateAnyHitInvocation));

        const uint64_t vertexBytes =
          static_cast<uint64_t>(g.vertexCount) * static_cast<uint64_t>(g.vertexStride);
        const uint64_t indexElemBytes =
          g.indexFormat == IndexFormat::uint16 ? sizeof(uint16_t) : sizeof(uint32_t);
        const uint64_t indexBytes = static_cast<uint64_t>(g.indexCount) * indexElemBytes;

        if(g.vertexBuffer.isValid())
        {
          const MetalBufferRecord* vb = resources.tryGetBuffer(g.vertexBuffer);
          if(vb == nullptr || vb->nativeBuffer == nullptr)
            throw std::invalid_argument("Metal BLAS build references a stale vertex buffer");
          tri->setVertexBuffer(MTL4::BufferRange::Make(
            vb->nativeBuffer->gpuAddress() + g.vertexOffset, vertexBytes));
          out.referencedBuffers.push_back(vb->nativeBuffer);
        }
        else if(requireBufferAddresses)
        {
          throw std::invalid_argument("Metal BLAS build requires a valid vertex buffer");
        }

        if(g.indexBuffer.isValid())
        {
          const MetalBufferRecord* ib = resources.tryGetBuffer(g.indexBuffer);
          if(ib == nullptr || ib->nativeBuffer == nullptr)
            throw std::invalid_argument("Metal BLAS build references a stale index buffer");
          tri->setIndexBuffer(MTL4::BufferRange::Make(
            ib->nativeBuffer->gpuAddress() + g.indexOffset, indexBytes));
          out.referencedBuffers.push_back(ib->nativeBuffer);
        }
        else if(requireBufferAddresses && g.indexCount > 0u)
        {
          throw std::invalid_argument("Metal BLAS build requires a valid index buffer");
        }
      }

      NS::Array* geoArray = geoDescs.empty()
        ? NS::Array::array()
        : NS::Array::array(reinterpret_cast<NS::Object* const*>(geoDescs.data()),
                           geoDescs.size());
      auto* prim = MTL4::PrimitiveAccelerationStructureDescriptor::alloc()->init();
      prim->setGeometryDescriptors(geoArray);
      prim->setUsage(usage);
      out.descriptor = prim;
    }
    catch(...)
    {
      for(auto* tri : geoDescs)
        if(tri != nullptr) tri->release();
      throw;
    }
    for(auto* tri : geoDescs)
      if(tri != nullptr) tri->release();
    return out;
  }

  auto* inst = MTL4::InstanceAccelerationStructureDescriptor::alloc()->init();
  inst->setInstanceCount(desc.instanceCount);
  inst->setInstanceDescriptorType(
    MTL::AccelerationStructureInstanceDescriptorTypeIndirect);
  inst->setInstanceDescriptorStride(
    sizeof(MTL::IndirectAccelerationStructureInstanceDescriptor));
  inst->setInstanceTransformationMatrixLayout(MTL::MatrixLayoutColumnMajor);
  inst->setUsage(usage);

  const uint64_t instanceBytes =
    static_cast<uint64_t>(desc.instanceCount) *
    sizeof(MTL::IndirectAccelerationStructureInstanceDescriptor);
  if(desc.instanceBuffer.isValid())
  {
    const MetalBufferRecord* ib = resources.tryGetBuffer(desc.instanceBuffer);
    if(ib == nullptr || ib->nativeBuffer == nullptr)
    {
      inst->release();
      throw std::invalid_argument("Metal TLAS build references a stale instance buffer");
    }
    inst->setInstanceDescriptorBuffer(MTL4::BufferRange::Make(
      ib->nativeBuffer->gpuAddress() + desc.instanceBufferOffset, instanceBytes));
    out.referencedBuffers.push_back(ib->nativeBuffer);
  }
  else if(requireBufferAddresses && desc.instanceCount > 0u)
  {
    inst->release();
    throw std::invalid_argument("Metal TLAS build requires a valid instance buffer");
  }

  out.descriptor = inst;
  return out;
}

}  // namespace demo::rhi::metal
