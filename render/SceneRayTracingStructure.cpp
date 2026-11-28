#include "SceneRayTracingStructure.h"

#include "../common/logger.h"
#include <glm/glm.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <cstring>
#include <unordered_map>

namespace demo
{
bool SceneRayTracingStructure::rebuild(
  rhi::Device& device,
  const std::vector<SceneUploadResult::SceneDrawRecord>& drawRecords,
  const std::function<const MeshRecord*(MeshHandle)>& meshLookup,
  rhi::BufferHandle sharedVertexArray,
  rhi::BufferHandle sharedIndexArray,
  std::vector<InstanceShading>* outInstanceShading)
{
  if(outInstanceShading != nullptr)
  {
    outInstanceShading->clear();
  }
  m_valid = false;
  uint32_t geometryValidCount = 0;
  // One BLAS per unique mesh; each draw record becomes an instance.
  std::vector<rhi::Device::SceneBlasGeometryDesc> meshes;
  std::unordered_map<uint32_t, uint32_t> meshToBlas;
  std::vector<rhi::Device::SceneInstanceDesc> instances;
  for(const auto& rec : drawRecords)
  {
    const MeshRecord* mesh = meshLookup(rec.meshHandle);
    if(mesh == nullptr || mesh->indexCount < 3 || mesh->vertexCount == 0)
      continue;
    const bool ownVertex = !mesh->vertexBuffer.isNull();
    const bool ownIndex = !mesh->indexBuffer.isNull();
    const rhi::BufferHandle vb = ownVertex ? mesh->vertexBuffer : sharedVertexArray;
    const rhi::BufferHandle ib = ownIndex ? mesh->indexBuffer : sharedIndexArray;
    if(vb.isNull() || ib.isNull())
      continue;
    uint32_t blasIndex;
    auto it = meshToBlas.find(rec.meshHandle.index);
    if(it == meshToBlas.end())
    {
      blasIndex = static_cast<uint32_t>(meshes.size());
      meshToBlas.emplace(rec.meshHandle.index, blasIndex);
      rhi::Device::SceneBlasGeometryDesc b;
      b.vertexBuffer = vb;
      b.vertexBufferOffset = ownVertex ? 0 : mesh->vertexBufferOffset;
      b.vertexStride = mesh->vertexStride;
      b.vertexCount = mesh->vertexCount;
      b.indexBuffer = ib;
      b.indexBufferOffset = ownIndex ? 0 : mesh->indexBufferOffset;
      b.indexCount = mesh->indexCount;
      meshes.push_back(b);
    }
    else
    {
      blasIndex = it->second;
    }
    rhi::Device::SceneInstanceDesc inst;
    inst.blasIndex = blasIndex;
    std::memcpy(inst.transform, glm::value_ptr(rec.worldTransform), sizeof(inst.transform));
    inst.opaque = (rec.alphaMode == 0u);
    instances.push_back(inst);
    if (outInstanceShading != nullptr)
    {
      InstanceShading shading;
      shading.baseColor = mesh->baseColorFactor;
      shading.material = glm::vec4(mesh->metallicFactor, mesh->roughnessFactor, 1.0f,
                                   static_cast<float>(mesh->alphaMode));
      shading.emissive = mesh->emissiveFactor;
      // Only meshes backed by the shared arena can be read via t5/t6; own-buffer
      // meshes keep flags bit0 = 0 so the shader falls back to the ray normal.
      const bool sharedGeometry = !ownVertex && !ownIndex;
      shading.geometry = glm::uvec4(
        static_cast<uint32_t>(ownVertex ? 0 : mesh->vertexBufferOffset),
        static_cast<uint32_t>(ownIndex ? 0 : mesh->indexBufferOffset),
        mesh->vertexStride,
        sharedGeometry ? 1u : 0u);
      const glm::mat3 normalMatrix = glm::transpose(glm::inverse(glm::mat3(rec.worldTransform)));
      shading.normalRow0 = glm::vec4(normalMatrix[0][0], normalMatrix[1][0], normalMatrix[2][0], 0.0f);
      shading.normalRow1 = glm::vec4(normalMatrix[0][1], normalMatrix[1][1], normalMatrix[2][1], 0.0f);
      shading.normalRow2 = glm::vec4(normalMatrix[0][2], normalMatrix[1][2], normalMatrix[2][2], 0.0f);
      outInstanceShading->push_back(shading);
      if (sharedGeometry)
      {
        ++geometryValidCount;
      }
    }
  }
  if(meshes.empty() || instances.empty())
    return false;

  m_valid = device.buildSceneAccelerationStructure(meshes, instances);
  if (outInstanceShading != nullptr)
  {
    LOGI("[SceneRT] instance shading: geometry-valid %u / %zu instances",
         geometryValidCount, outInstanceShading->size());
  }
  return m_valid;
}

void SceneRayTracingStructure::destroy(rhi::Device& device)
{
  // Rebuilding with empty geometry releases the backend structures; the backend
  // also tears them down on device deinit.
  (void)device;
  m_valid = false;
}

bool SceneRayTracingStructure::valid(const rhi::Device& device) const
{
  return m_valid && device.sceneAccelerationStructureValid();
}

uint64_t SceneRayTracingStructure::tlasResourceID(const rhi::Device& device) const
{
  return valid(device) ? device.sceneTlasResourceID() : 0;
}
} // namespace demo