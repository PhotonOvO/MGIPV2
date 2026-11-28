#include "GPUGeometryMaterialDB.h"

#include "../../common/logger.h"

#include <algorithm>
#include <cstring>
#include <unordered_map>

namespace demo
{
	namespace
	{
		uint64_t alignUp(uint64_t value, uint64_t alignment) noexcept
		{
			return (value + alignment - 1u) & ~(alignment - 1u);
		}
	} // namespace

	void GPUGeometryMaterialDB::destroyArenaBuffers(rhi::Device& device)
	{
		if (!m_vertexArena.isNull())
		{
			device.destroyBuffer(m_vertexArena);
			m_vertexArena = {};
		}
		if (!m_indexArena.isNull())
		{
			device.destroyBuffer(m_indexArena);
			m_indexArena = {};
		}
		m_vertexArenaCapacity = 0;
		m_indexArenaCapacity = 0;
	}

	void GPUGeometryMaterialDB::shutdown(rhi::Device& device)
	{
		destroyArenaBuffers(device);
		if (!m_instanceShadingBuffer.isNull())
		{
			device.destroyBuffer(m_instanceShadingBuffer);
			m_instanceShadingBuffer = {};
		}
		if (!m_materialBuffer.isNull())
		{
			device.destroyBuffer(m_materialBuffer);
			m_materialBuffer = {};
		}
		m_instanceShadingCapacity = 0;
		m_materialCapacity = 0;
		m_instanceCount = 0;
		m_geometryValidCount = 0;
		m_bindlessTextureViews.clear();
		m_cpuInstanceShading.clear();
	}

	bool GPUGeometryMaterialDB::rebuild(
		rhi::Device& device,
		const std::function<void(std::function<void(rhi::CommandBuffer&)>)>& executeUpload,
		std::span<const SceneUploadResult::SceneDrawRecord> drawRecords,
		const std::function<const MeshRecord*(MeshHandle)>& meshLookup,
		const std::function<MaterialResolve(const SceneUploadResult::SceneDrawRecord&, const MeshRecord&)>& materialLookup,
		rhi::BufferHandle sharedVertexArray,
		rhi::BufferHandle sharedIndexArray,
		std::span<const rhi::TextureViewHandle> bindlessTextureViews)
	{
		m_cpuInstanceShading.clear();
		m_instanceCount = 0;
		m_geometryValidCount = 0;

		const size_t clampedTexCount = std::min<size_t>(bindlessTextureViews.size(), kMaxBindlessMaterialTextures);
		m_bindlessTextureViews.assign(bindlessTextureViews.begin(),
		                              bindlessTextureViews.begin() + static_cast<std::ptrdiff_t>(clampedTexCount));

		struct PackedMeshSlice
		{
			rhi::BufferHandle srcVertex{};
			uint64_t srcVertexOffset{0};
			uint64_t vertexBytes{0};
			uint64_t dstVertexOffset{0};
			rhi::BufferHandle srcIndex{};
			uint64_t srcIndexOffset{0};
			uint64_t indexBytes{0};
			uint64_t dstIndexOffset{0};
			uint32_t vertexStride{48};
		};

		std::vector<PackedMeshSlice> packedMeshes;
		std::unordered_map<uint64_t, uint32_t> meshKeyToSlice;
		uint64_t totalVertexBytes = 0;
		uint64_t totalIndexBytes = 0;

		std::vector<GPUMaterialData> cpuMaterials;
		cpuMaterials.reserve(drawRecords.size());
		m_cpuInstanceShading.reserve(drawRecords.size());

		for (const auto& rec : drawRecords)
		{
			const MeshRecord* mesh = meshLookup(rec.meshHandle);
			if (mesh == nullptr || mesh->indexCount < 3u || mesh->vertexCount == 0u)
			{
				continue;
			}
			const rhi::BufferHandle srcVb = !mesh->vertexBuffer.isNull() ? mesh->vertexBuffer : sharedVertexArray;
			const rhi::BufferHandle srcIb = !mesh->indexBuffer.isNull() ? mesh->indexBuffer : sharedIndexArray;
			if (srcVb.isNull() || srcIb.isNull())
			{
				continue;
			}

			const uint64_t meshKey =
				(static_cast<uint64_t>(rec.meshHandle.generation) << 32u) | static_cast<uint64_t>(rec.meshHandle.index);
			uint32_t sliceIndex = 0u;
			const auto found = meshKeyToSlice.find(meshKey);
			if (found == meshKeyToSlice.end())
			{
				sliceIndex = static_cast<uint32_t>(packedMeshes.size());
				meshKeyToSlice.emplace(meshKey, sliceIndex);
				PackedMeshSlice slice{};
				slice.srcVertex = srcVb;
				slice.srcVertexOffset = mesh->vertexBufferOffset;
				slice.vertexBytes = static_cast<uint64_t>(mesh->vertexCount) * static_cast<uint64_t>(mesh->vertexStride);
				slice.dstVertexOffset = alignUp(totalVertexBytes, 16u);
				totalVertexBytes = slice.dstVertexOffset + slice.vertexBytes;

				slice.srcIndex = srcIb;
				slice.srcIndexOffset = mesh->indexBufferOffset;
				slice.indexBytes = static_cast<uint64_t>(mesh->indexCount) * sizeof(uint32_t);
				slice.dstIndexOffset = alignUp(totalIndexBytes, 16u);
				totalIndexBytes = slice.dstIndexOffset + slice.indexBytes;
				slice.vertexStride = mesh->vertexStride;
				packedMeshes.push_back(slice);
			}
			else
			{
				sliceIndex = found->second;
			}

			const PackedMeshSlice& slice = packedMeshes[sliceIndex];
			const MaterialResolve mat = materialLookup(rec, *mesh);

			SceneRayTracingStructure::InstanceShading shading{};
			shading.baseColor = mat.baseColorFactor;
			shading.material = glm::vec4(mat.metallicFactor, mat.roughnessFactor, 1.0f,
			                             static_cast<float>(mat.alphaMode));
			shading.emissive = mat.emissiveFactor;
			const bool fits32BitOffsets =
				slice.dstVertexOffset <= UINT32_MAX && slice.dstIndexOffset <= UINT32_MAX;
			shading.geometry = glm::uvec4(
				static_cast<uint32_t>(slice.dstVertexOffset),
				static_cast<uint32_t>(slice.dstIndexOffset),
				slice.vertexStride,
				fits32BitOffsets ? 1u : 0u);
			const glm::mat3 normalMatrix = glm::transpose(glm::inverse(glm::mat3(rec.worldTransform)));
			shading.normalRow0 = glm::vec4(normalMatrix[0][0], normalMatrix[1][0], normalMatrix[2][0], 0.0f);
			shading.normalRow1 = glm::vec4(normalMatrix[0][1], normalMatrix[1][1], normalMatrix[2][1], 0.0f);
			shading.normalRow2 = glm::vec4(normalMatrix[0][2], normalMatrix[1][2], normalMatrix[2][2], 0.0f);
			m_cpuInstanceShading.push_back(shading);
			if (fits32BitOffsets)
			{
				++m_geometryValidCount;
			}

			GPUMaterialData gpuMat{};
			gpuMat.baseColorFactor = mat.baseColorFactor;
			gpuMat.emissiveFactor = glm::vec4(glm::vec3(mat.emissiveFactor), 1.0f);
			gpuMat.pbrFactors = glm::vec4(mat.metallicFactor, mat.roughnessFactor,
			                              mat.normalScale, mat.occlusionStrength);
			gpuMat.alphaAndWorkflow = glm::vec4(mat.alphaCutoff,
			                                    static_cast<float>(mat.alphaMode),
			                                    static_cast<float>(mat.materialWorkflow),
			                                    0.0f);
			gpuMat.textureIndices0 = glm::ivec4(mat.baseColorTextureIndex,
			                                    mat.normalTextureIndex,
			                                    mat.metallicRoughnessTextureIndex,
			                                    mat.occlusionTextureIndex);
			gpuMat.textureIndices1 = glm::ivec4(mat.emissiveTextureIndex, 0, 0, 0);
			cpuMaterials.push_back(gpuMat);
		}

		m_instanceCount = static_cast<uint32_t>(m_cpuInstanceShading.size());
		if (m_instanceCount == 0u || totalVertexBytes == 0u || totalIndexBytes == 0u)
		{
			return false;
		}

		// Wait before mutating shared RT arenas/tables on rare scene rebuilds.
		if (!m_vertexArena.isNull() || !m_instanceShadingBuffer.isNull())
		{
			device.waitIdle();
		}

		if (m_vertexArena.isNull() || m_vertexArenaCapacity < totalVertexBytes)
		{
			if (!m_vertexArena.isNull())
			{
				device.destroyBuffer(m_vertexArena);
			}
			const uint64_t capacity = std::max<uint64_t>(totalVertexBytes, 4096u);
			m_vertexArena = device.createBuffer(rhi::BufferDesc{
				.size = capacity,
				.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::transferDst
				       | rhi::BufferUsageFlags::shaderDeviceAddress,
				.memoryUsage = rhi::MemoryUsage::gpuOnly,
				.allowGpuAddress = true,
				.debugName = "GPUGeometryMaterialDB.VertexArena",
			});
			m_vertexArenaCapacity = capacity;
		}
		if (m_indexArena.isNull() || m_indexArenaCapacity < totalIndexBytes)
		{
			if (!m_indexArena.isNull())
			{
				device.destroyBuffer(m_indexArena);
			}
			const uint64_t capacity = std::max<uint64_t>(totalIndexBytes, 4096u);
			m_indexArena = device.createBuffer(rhi::BufferDesc{
				.size = capacity,
				.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::transferDst
				       | rhi::BufferUsageFlags::shaderDeviceAddress,
				.memoryUsage = rhi::MemoryUsage::gpuOnly,
				.allowGpuAddress = true,
				.debugName = "GPUGeometryMaterialDB.IndexArena",
			});
			m_indexArenaCapacity = capacity;
		}

		// GPU-pack all unique meshes' vertices and indices into contiguous RT arenas.
		if (executeUpload)
		{
			executeUpload([&](rhi::CommandBuffer& cmd)
			{
				rhi::ComputeEncoder* enc = cmd.beginComputePass();
				for (const PackedMeshSlice& slice : packedMeshes)
				{
					enc->copyBuffer(slice.srcVertex, slice.srcVertexOffset,
					                m_vertexArena, slice.dstVertexOffset, slice.vertexBytes);
					enc->copyBuffer(slice.srcIndex, slice.srcIndexOffset,
					                m_indexArena, slice.dstIndexOffset, slice.indexBytes);
				}
				cmd.endEncoding();
				cmd.barrier(rhi::StageFlags::transfer, rhi::StageFlags::compute,
				            rhi::HazardFlags::bufferWrites);
			});
		}

		// Upload instance-ordered shading table (aligned with TLAS CommittedInstanceID).
		if (m_instanceShadingBuffer.isNull() || m_instanceShadingCapacity < m_instanceCount)
		{
			if (!m_instanceShadingBuffer.isNull())
			{
				device.destroyBuffer(m_instanceShadingBuffer);
			}
			const uint32_t capacity = std::max<uint32_t>(m_instanceCount, 64u);
			m_instanceShadingBuffer = device.createBuffer(rhi::BufferDesc{
				.size = sizeof(SceneRayTracingStructure::InstanceShading) * static_cast<uint64_t>(capacity),
				.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::shaderDeviceAddress,
				.memoryUsage = rhi::MemoryUsage::cpuToGpu,
				.allowGpuAddress = true,
				.debugName = "GPUGeometryMaterialDB.InstanceShading",
			});
			m_instanceShadingCapacity = capacity;
		}
		if (void* mapped = device.mapBuffer(m_instanceShadingBuffer))
		{
			std::memcpy(mapped, m_cpuInstanceShading.data(),
			            sizeof(SceneRayTracingStructure::InstanceShading) * m_cpuInstanceShading.size());
			device.unmapBuffer(m_instanceShadingBuffer);
		}

		// Upload unified GPUMaterialData table.
		if (m_materialBuffer.isNull() || m_materialCapacity < m_instanceCount)
		{
			if (!m_materialBuffer.isNull())
			{
				device.destroyBuffer(m_materialBuffer);
			}
			const uint32_t capacity = std::max<uint32_t>(m_instanceCount, 64u);
			m_materialBuffer = device.createBuffer(rhi::BufferDesc{
				.size = sizeof(GPUMaterialData) * static_cast<uint64_t>(capacity),
				.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::shaderDeviceAddress,
				.memoryUsage = rhi::MemoryUsage::cpuToGpu,
				.allowGpuAddress = true,
				.debugName = "GPUGeometryMaterialDB.Materials",
			});
			m_materialCapacity = capacity;
		}
		if (void* mapped = device.mapBuffer(m_materialBuffer))
		{
			std::memcpy(mapped, cpuMaterials.data(), sizeof(GPUMaterialData) * cpuMaterials.size());
			device.unmapBuffer(m_materialBuffer);
		}

		LOGI("[GPUGeometryMaterialDB] packed %zu meshes (%u/%u instances geometry-valid, %.2f MiB VB, %.2f MiB IB, %zu bindless textures)",
		     packedMeshes.size(), m_geometryValidCount, m_instanceCount,
		     static_cast<double>(totalVertexBytes) / (1024.0 * 1024.0),
		     static_cast<double>(totalIndexBytes) / (1024.0 * 1024.0),
		     m_bindlessTextureViews.size());
		return true;
	}
} // namespace demo
