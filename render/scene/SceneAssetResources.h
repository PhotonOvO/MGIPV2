#pragma once

#include "../RenderDevice.h"

#include <filesystem>

namespace demo
{
	struct MaterialResources;

	// Owns the legacy pools and resolves transaction records when a generation is published.
	// The device supplies the active mesh binding and tracks GPU submissions and staging.
	class SceneAssetResources
	{
		RenderDevice& m_owner;
		ArgumentTableOwner m_materialBindings;
		std::unique_ptr<MaterialResources> m_materials;

		const auto* tryGetTextureHot(TextureHandle handle) const;
		const auto* tryGetMaterial(MaterialHandle handle) const;
		auto* tryGetMaterial(MaterialHandle handle);
		const auto* tryGetTextureCold(TextureHandle handle) const;
		UploadBufferRecord createShadowPackedUploadBuffer(rhi::CommandBuffer& cmd,
			std::span<const std::byte> data,
			rhi::BufferUsageFlags usage,
			const char* debugName);
		void rebuildShadowPackedBuffers(const GltfModel& model, GltfUploadResult& result,
			rhi::CommandBuffer& cmd);

	public:
		explicit SceneAssetResources(RenderDevice& owner);
		~SceneAssetResources();
		rhi::SamplerHandle sampler() const;
		void destroySampler();
		void resetBindings();
		rhi::ArgumentTableHandle defaultTable() const;
		rhi::ArgumentTableHandle table(uint32_t slot) const;
		bool needsUpdate(uint32_t slot) const;
		void markUpdated(uint32_t slot);
		static shaderio::DrawUniforms buildShadowDrawUniforms(const MeshRecord& mesh);
		void resetMaterials();
		void createDefaults(rhi::CommandBuffer& rhiCmd);
		void destroyMaterials();
		void initMeshBinding();
		void destroyMeshBinding();
		void createMaterialArgumentTable();
		void ensureMaterialTables();
		void initializeBindings();
		rhi::ArgumentTableHandle getCurrentMaterialArgumentTable() const;
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		bool isMaterialHandleLive(MaterialHandle handle) const noexcept;
		const MeshRecord* tryGetSceneTransactionMesh(MeshHandle handle) const noexcept;
		bool updateMaterialParameters(
			MaterialHandle handle,
			const editor::SceneMaterialParametersValue& parameters) noexcept;
		bool updateMaterialTextureBinding(
			MaterialHandle handle,
			editor::SceneTextureSemantic semantic,
			TextureHandle texture) noexcept;
#endif
		GltfUploadResult uploadGltfModel(const GltfModel& model, rhi::CommandBuffer& cmd);
		SceneUploadResult commitSceneUploadPlan(const SceneAsset& asset, const SceneUploadPlan& plan,
			rhi::CommandBuffer& cmd);
		void initializeGltfUploadResult(const GltfModel& model, GltfUploadResult& outResult) const;
		void uploadGltfModelBatch(const GltfModel& model,
			std::span<const uint32_t> textureIndices,
			std::span<const uint32_t> materialIndices,
			std::span<const uint32_t> meshIndices,
			GltfUploadResult& ioResult,
			rhi::CommandBuffer& cmd);
		void rebuildShadowPackedBuffers(const SceneAsset& asset, SceneUploadResult& result,
			rhi::CommandBuffer& cmd);
		void destroyGltfResources(const GltfUploadResult& result);
		void updateMeshTransform(MeshHandle handle, const glm::mat4& transform);
		RenderDevice::ViewportTextureRef resolveViewportTexture(TextureHandle handle) const;
		MaterialHandle getMaterialHandle(uint32_t slot) const;
		// CPU material pool only. No argument table or in-flight buffer writes.
		[[nodiscard]] bool setRuntimeMaterialFactors(MaterialHandle handle, glm::vec4 baseColor,
		                                            float metallic, float roughness, const glm::vec3* emissive, bool validateOnly);
		glm::vec4 getMaterialBaseColorFactor(MaterialHandle handle) const;
		int32_t getMaterialBaseColorTextureIndex(MaterialHandle materialHandle,
			const GltfUploadResult* gltfModel) const;
		RenderDevice::MaterialTextureIndices getMaterialTextureIndices(
			MaterialHandle materialHandle, const GltfUploadResult* gltfModel) const;
		void updateBindlessTexture(uint32_t index, TextureHandle textureHandle);
		void invalidateBindlessTexture(uint32_t index);
		std::vector<rhi::ArgumentWrite> buildWrites() const;
		// Loads the equirect HDR environment KTX2 that RenderDevice reports in its
		// status and lighting uniforms; the renderer keeps no device-side image.
		struct IblEnvironmentSource
		{
			bool usable = false;
			std::string status{"Not initialized"};
			rhi::TextureFormat format = rhi::TextureFormat::undefined;
			uint32_t width = 0;
			uint32_t height = 0;
			uint32_t mipLevels = 0;
			uint64_t estimatedBytes = 0;
		};
		void refreshEnvironment();
		void resetEnvironment() { m_environment = {}; }
		[[nodiscard]] const IblEnvironmentSource& environment() const noexcept { return m_environment; }
		[[nodiscard]] const std::string& environmentPath() const noexcept { return m_environmentPath; }

	private:
		IblEnvironmentSource m_environment{};
		std::string m_environmentPath;
		IblEnvironmentSource loadIblEnvironment(const std::filesystem::path& environmentPath) const;
	};
} // namespace demo
