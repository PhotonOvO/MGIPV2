#include "MetalSceneAccelerationStructure.h"

#include <Metal/MTLAccelerationStructureCommandEncoder.hpp>
#include <Metal/MTLCommandBuffer.hpp>
#include <Metal/MTLCommandQueue.hpp>
#include <algorithm>
#include <cstring>

namespace demo::rhi::metal
{
MetalSceneAccelerationStructure::~MetalSceneAccelerationStructure()
{
  destroy();
}

void MetalSceneAccelerationStructure::destroy()
{
  for(auto* b : m_blas) if(b) b->release();
  m_blas.clear();
  if(m_tlas) { m_tlas->release(); m_tlas = nullptr; }
  if(m_instanceBuffer) { m_instanceBuffer->release(); m_instanceBuffer = nullptr; }
  if(m_scratch) { m_scratch->release(); m_scratch = nullptr; }
  for(auto* d : m_blasDescs) if(d) d->release();
  m_blasDescs.clear();
}

bool MetalSceneAccelerationStructure::build(
  MTL::Device* device,
  const std::vector<SceneBlasInput>& meshes,
  const std::vector<SceneInstanceInput>& instances)
{
  destroy();
  if(device == nullptr || meshes.empty() || instances.empty())
    return false;

  // --- BLAS descriptors + sizes (Metal 3 triangle geometry) ---
  uint64_t maxScratch = 0;
  for(const auto& m : meshes)
  {
    auto* geo = MTL::AccelerationStructureTriangleGeometryDescriptor::alloc()->init();
    geo->setVertexBuffer(m.vertexBuffer);
    geo->setVertexBufferOffset(m.vertexBufferOffset);
    geo->setVertexStride(m.vertexStride);
    geo->setVertexFormat(MTL::AttributeFormatFloat3);
    geo->setIndexBuffer(m.indexBuffer);
    geo->setIndexBufferOffset(m.indexBufferOffset);
    geo->setIndexType(MTL::IndexTypeUInt32);
    geo->setTriangleCount(m.indexCount / 3);
    NS::Array* geos = NS::Array::array(reinterpret_cast<NS::Object* const*>(&geo), 1);
    auto* desc = MTL::PrimitiveAccelerationStructureDescriptor::alloc()->init();
    desc->setGeometryDescriptors(geos);
    geo->release();
    m_blasDescs.push_back(desc);
    MTL::AccelerationStructureSizes sizes = device->accelerationStructureSizes(desc);
    maxScratch = std::max<uint64_t>(maxScratch, sizes.buildScratchBufferSize);
    m_blas.push_back(device->newAccelerationStructure(sizes.accelerationStructureSize));
  }

  // --- Instance buffer (default descriptors index into the BLAS array) ---
  std::vector<MTL::AccelerationStructureInstanceDescriptor> insts(instances.size());
  for(size_t i = 0; i < instances.size(); ++i)
  {
    const auto& in = instances[i];
    auto& d = insts[i];
    std::memset(&d, 0, sizeof(d));
    const float* t = in.transform; // column-major 4x4 -> 4x3 (drop last row)
    d.transformationMatrix.columns[0] = MTL::PackedFloat3(t[0], t[1], t[2]);
    d.transformationMatrix.columns[1] = MTL::PackedFloat3(t[4], t[5], t[6]);
    d.transformationMatrix.columns[2] = MTL::PackedFloat3(t[8], t[9], t[10]);
    d.transformationMatrix.columns[3] = MTL::PackedFloat3(t[12], t[13], t[14]);
    d.mask = in.mask;
    d.options = in.opaque ? (MTL::AccelerationStructureInstanceOptions)(MTL::AccelerationStructureInstanceOptionOpaque | MTL::AccelerationStructureInstanceOptionDisableTriangleCulling)
                          : MTL::AccelerationStructureInstanceOptionNone;
    d.intersectionFunctionTableOffset = 0;
    d.accelerationStructureIndex = in.blasIndex;
  }
  m_instanceBuffer = device->newBuffer(insts.data(),
    insts.size() * sizeof(MTL::AccelerationStructureInstanceDescriptor),
    MTL::ResourceStorageModeShared);

  // --- TLAS descriptor ---
  auto* tlasDesc3 = MTL::InstanceAccelerationStructureDescriptor::alloc()->init();
  tlasDesc3->setInstanceCount(instances.size());
  tlasDesc3->setInstanceDescriptorBuffer(m_instanceBuffer);
  tlasDesc3->setInstanceDescriptorStride(sizeof(MTL::AccelerationStructureInstanceDescriptor));
  NS::Array* blasArr = NS::Array::array(
    reinterpret_cast<NS::Object* const*>(m_blas.data()), m_blas.size());
  tlasDesc3->setInstancedAccelerationStructures(blasArr);
  MTL::AccelerationStructureSizes tlasSizes = device->accelerationStructureSizes(tlasDesc3);
  m_tlas = device->newAccelerationStructure(tlasSizes.accelerationStructureSize);
  maxScratch = std::max<uint64_t>(maxScratch, tlasSizes.buildScratchBufferSize);
  if(maxScratch == 0) maxScratch = 256;
  m_scratch = device->newBuffer(maxScratch, MTL::ResourceStorageModePrivate);

  // --- Build on a Metal 3 acceleration-structure encoder (proven path) ---
  MTL::CommandQueue* queue = device->newCommandQueue();
  MTL::CommandBuffer* cb = queue->commandBuffer();
  MTL::AccelerationStructureCommandEncoder* enc = cb->accelerationStructureCommandEncoder();
  for(size_t i = 0; i < m_blas.size(); ++i)
    enc->buildAccelerationStructure(m_blas[i], m_blasDescs[i], m_scratch, 0);
  enc->buildAccelerationStructure(m_tlas, tlasDesc3, m_scratch, 0);
  enc->endEncoding();
  cb->commit();
  cb->waitUntilCompleted();
  tlasDesc3->release();
  queue->release();
  return m_tlas != nullptr;
}
} // namespace demo::rhi::metal