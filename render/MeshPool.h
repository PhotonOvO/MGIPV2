#pragma once

#include "../common/Common.h"
#include "../common/Handles.h"
#include "../common/HandlePool.h"
#include "../rhi/RHICommandBuffer.h"
#include "../rhi/RHIQueue.h"
#include "UploadUtils.h"
#include "scene/MeshRecord.h"

#include <exception>
#include <cstdint>
#include <cassert>

namespace demo::rhi
{
	class Device;
}

namespace demo
{
	class BatchUploadContext;
	struct GltfMeshData; // Forward declaration
	struct SceneMeshData;

	class MeshPool
	{
	public:
		MeshPool() = default;
		~MeshPool() { assert((std::uncaught_exceptions() > 0 || m_rhiDevice == nullptr) && "Missing deinit()"); }

		void init(rhi::Device* rhiDevice, upload::StaticBufferUploadPolicy staticUploadPolicy = {});
		void deinit();

		MeshHandle uploadMesh(const GltfMeshData& meshData, rhi::CommandBuffer& cmd,
		                      BatchUploadContext* batchUpload = nullptr);
		MeshHandle uploadMesh(const SceneMeshData& meshData, rhi::CommandBuffer& cmd,
		                      BatchUploadContext* batchUpload = nullptr);
		void destroyMesh(MeshHandle handle);
		void updateTransform(MeshHandle handle, const glm::mat4& transform);
		void setMeshAlphaMode(MeshHandle handle, int32_t alphaMode, float alphaCutoff);
		void setMeshMaterialData(MeshHandle handle,
		                         const glm::vec4& baseColorFactor,
		                         int32_t baseColorTextureIndex,
		                         int32_t normalTextureIndex,
		                         int32_t metallicRoughnessTextureIndex,
		                         int32_t occlusionTextureIndex,
		                         int32_t emissiveTextureIndex,
		                         float metallicFactor,
		                         float roughnessFactor,
		                         float normalScale,
		                         float occlusionStrength,
		                         const glm::vec4& emissiveFactor,
		                         int32_t materialWorkflow);

		[[nodiscard]] const MeshRecord* tryGet(MeshHandle handle) const;
		void reserve(uint64_t additionalVertexBytes, uint64_t additionalIndexBytes, rhi::CommandBuffer& cmd);
		// Owned RHI handles for the shared arenas; recreated on arena realloc, so
		// RenderEncoder-based passes must fetch them each frame.
		[[nodiscard]] rhi::BufferHandle getSharedVertexBufferRHIHandle() const { return m_sharedVertexBuffer.buffer; }
		[[nodiscard]] rhi::BufferHandle getSharedIndexBufferRHIHandle() const { return m_sharedIndexBuffer.buffer; }
		[[nodiscard]] size_t getDeferredStagingBufferCount() const;
		[[nodiscard]] uint64_t getDeferredStagingBufferBytes() const;

		// An upload may collect earlier batches while recording. Use a stable
		// serial rather than a vector index to identify the buffers it produces.
		[[nodiscard]] uint64_t nextRetirementId() const noexcept { return m_nextRetirementId; }
		void deferStagingBuffer(rhi::BufferHandle buffer, uint64_t bytes);
		void markUploadSubmitted(uint64_t firstId, rhi::SubmissionToken token);
		void collectCompletedUploads();

		template <typename Fn>
		void forEachActive(Fn&& fn)
		{
			m_pool.forEachActive(std::forward<Fn>(fn));
		}

	private:
		struct SharedBufferArena
		{
			rhi::BufferHandle buffer{}; // owned
			uint64_t capacity{0};
			uint64_t bytesUsed{0};
		};

		void prepareGeometry(MeshRecord& record, uint64_t vertexBytes, uint64_t indexBytes,
		                     rhi::CommandBuffer& cmd);
		void ensureSharedCapacity(SharedBufferArena& arena,
		                          uint64_t requiredSize,
		                          rhi::BufferUsageFlags usage,
		                          rhi::CommandBuffer& cmd);
		void resetSharedBuffers();

		rhi::Device* m_rhiDevice = nullptr;
		upload::StaticBufferUploadPolicy m_staticUploadPolicy{};
		HandlePool<MeshHandle, MeshRecord> m_pool;
		SharedBufferArena m_sharedVertexBuffer{};
		SharedBufferArena m_sharedIndexBuffer{};
		struct DeferredBuffer
		{
			rhi::BufferHandle buffer;
			uint64_t bytes;
			uint64_t id;
			rhi::SubmissionToken submission{};
		};
		uint64_t m_nextRetirementId{0};
		std::vector<DeferredBuffer> m_deferredBuffers;
	};
} // namespace demo
