#pragma once

#include "../../rhi/RHICommandBuffer.h"
#include "../../rhi/RHIDevice.h"
#include "../../rhi/RHIHandles.h"
#include "../scene/MeshRecord.h"
#include "../RenderTypes.h"

#include <glm/glm.hpp>

#include <cstdint>
#include <functional>
#include <span>
#include <vector>

namespace demo
{
	// Per-instance material + geometry record aligned with TLAS CommittedInstanceID().
	// Must match RTInstance in shaders/rt_hit_shading.slang (7 x 16B = 112B).
	struct RTInstanceShading
	{
		glm::vec4 baseColor{1.0f};                    // rgb albedo
		glm::vec4 material{0.0f, 1.0f, 0.0f, 0.0f};   // x metallic, y roughness, z emissiveStrength, w alphaMode
		glm::vec4 emissive{0.0f};                     // rgb emissiveFactor
		glm::uvec4 geometry{0u, 0u, 48u, 0u};         // x vertexByteOffset, y indexByteOffset, z stride, w flags(bit0 valid)
		glm::vec4 normalRow0{1.0f, 0.0f, 0.0f, 0.0f}; // inverse-transpose(world) 3x3, rows
		glm::vec4 normalRow1{0.0f, 1.0f, 0.0f, 0.0f};
		glm::vec4 normalRow2{0.0f, 0.0f, 1.0f, 0.0f};
	};
	static_assert(sizeof(RTInstanceShading) == 112u);

	// One analytic emitter for next-event estimation (feature 002, P0-2).
	//
	// float4 + uvec4 only: the MSL ABI aligns a float3 to 16 bytes, so a mixed record would have a
	// different stride on Metal than on HLSL/CPU (see rhi/metal/README.md, "Struct layout hazard").
	// meta = (instanceId, triangleCount, 0, 0); emissive = linear emitted radiance (factor * strength).
	struct EmissiveLightInstance
	{
		glm::vec4 emissive{0.0f};
		glm::uvec4 meta{0u};
	};
	static_assert(sizeof(EmissiveLightInstance) == 32u);

	// GPU-side unified PBR material record shared between Raster and RT Hit Shading / Alpha-Test.
	// 16-byte aligned (96 bytes total).
	struct alignas(16) GPUMaterialData
	{
		glm::vec4 baseColorFactor{1.0f, 1.0f, 1.0f, 1.0f};
		glm::vec4 emissiveFactor{0.0f, 0.0f, 0.0f, 1.0f}; // rgb + emissiveStrength
		glm::vec4 pbrFactors{0.0f, 1.0f, 1.0f, 1.0f};     // x=metallic, y=roughness, z=normalScale, w=occlusionStrength
		glm::vec4 alphaAndWorkflow{0.5f, 0.0f, 0.0f, 0.0f}; // x=alphaCutoff, y=alphaMode, z=materialWorkflow, w=flags
		glm::ivec4 textureIndices0{-1, -1, -1, -1};       // x=baseColor, y=normal, z=metallicRoughness, w=occlusion
		glm::ivec4 textureIndices1{-1, 0, 0, 0};          // x=emissive, yzw=reserved
	};
	static_assert(sizeof(GPUMaterialData) == 96u);

	// Unified GPU Geometry & Material Database for all Hybrid RT passes
	// (Stochastic Direct Light, RTAO, Pure RT Reflection, RTGI).
	// Packs unique scene mesh vertices/indices into contiguous GPU arenas regardless of
	// whether the active scene came from SceneTransaction (per-mesh buffers) or MeshPool
	// (shared arena), and publishes instance-ordered shading + material + bindless texture tables.
	class GPUGeometryMaterialDB
	{
	public:
		static constexpr uint32_t kMaxBindlessMaterialTextures = 512u;

		struct MaterialResolve
		{
			glm::vec4 baseColorFactor{1.0f};
			glm::vec4 emissiveFactor{0.0f};
			float metallicFactor{0.0f};
			float roughnessFactor{1.0f};
			float normalScale{1.0f};
			float occlusionStrength{1.0f};
			float alphaCutoff{0.5f};
			int32_t alphaMode{0};
			int32_t materialWorkflow{0};
			int32_t baseColorTextureIndex{-1};
			int32_t normalTextureIndex{-1};
			int32_t metallicRoughnessTextureIndex{-1};
			int32_t occlusionTextureIndex{-1};
			int32_t emissiveTextureIndex{-1};
		};

		GPUGeometryMaterialDB() = default;
		~GPUGeometryMaterialDB() = default;

		GPUGeometryMaterialDB(const GPUGeometryMaterialDB&) = delete;
		GPUGeometryMaterialDB& operator=(const GPUGeometryMaterialDB&) = delete;

		void shutdown(rhi::Device& device);

		bool rebuild(
			rhi::Device& device,
			const std::function<void(std::function<void(rhi::CommandBuffer&)>)>& executeUpload,
			std::span<const SceneUploadResult::SceneDrawRecord> drawRecords,
			const std::function<const MeshRecord*(MeshHandle)>& meshLookup,
			const std::function<MaterialResolve(const SceneUploadResult::SceneDrawRecord&, const MeshRecord&)>& materialLookup,
			rhi::BufferHandle sharedVertexArray,
			rhi::BufferHandle sharedIndexArray,
			std::span<const rhi::TextureViewHandle> bindlessTextureViews);

		[[nodiscard]] bool isValid() const noexcept
		{
			return m_instanceCount > 0u && !m_vertexArena.isNull() && !m_indexArena.isNull()
				&& !m_instanceShadingBuffer.isNull();
		}
		[[nodiscard]] rhi::BufferHandle getVertexArena() const noexcept { return m_vertexArena; }
		[[nodiscard]] rhi::BufferHandle getIndexArena() const noexcept { return m_indexArena; }
		[[nodiscard]] rhi::BufferHandle getInstanceShadingBuffer() const noexcept { return m_instanceShadingBuffer; }
		[[nodiscard]] rhi::BufferHandle getMaterialBuffer() const noexcept { return m_materialBuffer; }
		[[nodiscard]] uint32_t getInstanceCount() const noexcept { return m_instanceCount; }
		[[nodiscard]] rhi::BufferHandle getEmissiveLightBuffer() const noexcept { return m_emissiveBuffer; }
		[[nodiscard]] uint32_t getEmissiveLightCount() const noexcept
		{
			return static_cast<uint32_t>(m_emissiveLights.size());
		}
		[[nodiscard]] const std::vector<EmissiveLightInstance>& getCpuEmissiveLights() const noexcept
		{
			return m_emissiveLights;
		}
		[[nodiscard]] uint32_t getGeometryValidInstanceCount() const noexcept { return m_geometryValidCount; }
		[[nodiscard]] std::span<const rhi::TextureViewHandle> getBindlessTextureViews() const noexcept
		{
			return m_bindlessTextureViews;
		}
		[[nodiscard]] const std::vector<RTInstanceShading>& getCpuInstanceShading() const noexcept
		{
			return m_cpuInstanceShading;
		}

		struct Patch
		{
			uint32_t instance{};
			const glm::mat4* transform{};
			const glm::vec4* baseColor{};
			const glm::vec3* emissive{};
			float metallic{};
			float roughness{};
		};
		[[nodiscard]] uint32_t instanceForDraw(uint32_t draw) const noexcept
		{ return draw < m_instanceByDraw.size() ? m_instanceByDraw[draw] : UINT32_MAX; }
		// Only after all readers have retired. Publish mapped bytes after refit submission.
		bool patchInstances(rhi::Device&, std::span<const Patch>, const std::function<bool()>& submitRefit);

	private:
		void destroyArenaBuffers(rhi::Device& device);

		rhi::BufferHandle m_vertexArena{};
		rhi::BufferHandle m_indexArena{};
		uint64_t m_vertexArenaCapacity{0};
		uint64_t m_indexArenaCapacity{0};

		rhi::BufferHandle m_instanceShadingBuffer{};
		uint32_t m_instanceShadingCapacity{0};
		rhi::BufferHandle m_materialBuffer{};
		uint32_t m_materialCapacity{0};
		rhi::BufferHandle m_emissiveBuffer{};
		uint32_t m_emissiveCapacity{0};
		std::vector<uint32_t> m_triangleCounts;
		std::vector<uint32_t> m_emitterByInstance;
		std::vector<EmissiveLightInstance> m_emissiveLights;

		uint32_t m_instanceCount{0};
		uint32_t m_geometryValidCount{0};
		std::vector<rhi::TextureViewHandle> m_bindlessTextureViews;
		std::vector<uint32_t> m_instanceByDraw;
		std::vector<GPUMaterialData> m_cpuMaterials;
		std::vector<RTInstanceShading> m_cpuInstanceShading;
	};
} // namespace demo
