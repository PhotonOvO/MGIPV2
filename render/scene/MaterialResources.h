#pragma once

#include "../../common/HandlePool.h"
#include "../../rhi/RHIArgumentTable.h"
#include "../../rhi/RHIBindlessTypes.h"

#include <glm/glm.hpp>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace demo
{
	struct MaterialResources
	{
		enum class TextureRuntimeKind
		{
			materialSampled,
			viewportAttachment,
			outputTexture, // OutputTexture for PBR lighting result
		};

		struct TextureHotData
		{
			TextureRuntimeKind runtimeKind{TextureRuntimeKind::materialSampled};
			uint32_t viewportAttachmentIndex{0};
			// RHI view handle used for ArgumentWrite-based material (combinedImageSampler)
			// bindless updates. For material-sampled textures this aliases the owning
			// TextureColdData::ownedTextureView (single owning view, destroyed there).
			rhi::TextureViewHandle sampledViewHandle{};
		};

		struct TextureColdData
		{
			rhi::TextureHandle ownedTexture{};
			rhi::TextureViewHandle ownedTextureView{};
			rhi::Extent2D sourceExtent{};
			uint32_t mipLevels{1};
		};

		struct TextureRecord
		{
			TextureHotData hot{};
			TextureColdData cold{};
		};

		struct MaterialRecord
		{
			// PBR Texture handles (each independent for sharing)
			TextureHandle baseColorTexture{kNullTextureHandle};
			TextureHandle metallicRoughnessTexture{kNullTextureHandle};
			TextureHandle normalTexture{kNullTextureHandle};
			TextureHandle occlusionTexture{kNullTextureHandle};
			TextureHandle emissiveTexture{kNullTextureHandle};

			// Legacy compatibility
			TextureHandle sampledTexture{};

			// PBR Factors (fallback when texture missing)
			glm::vec4 baseColorFactor{1.0f};
			float metallicFactor{1.0f};
			float roughnessFactor{1.0f};
			float normalScale{1.0f};
			float occlusionStrength{1.0f};
			glm::vec3 emissiveFactor{0.0f};

			// Alpha properties
			int32_t alphaMode = 0; // 0=OPAQUE, 1=MASK, 2=BLEND
			float alphaCutoff = 0.5f; // for MASK mode
			bool doubleSided{false};

			// Bindless descriptor slot
			rhi::ResourceIndex descriptorIndex{0};
			const char* debugName{"material"};
		};

		HandlePool<TextureHandle, TextureRecord> texturePool;
		HandlePool<MaterialHandle, MaterialRecord> materialPool;
		static constexpr uint32_t defaultSlotCount = 2;
		MaterialHandle sampleMaterials[defaultSlotCount]{};
		uint32_t maxTextures{10000};
		rhi::SamplerHandle materialSamplerHandle{};
		// Borrowed handles. RenderDevice owns tables and layouts across all domains.
		rhi::ArgumentTableHandle materialArgumentTable{};
		std::vector<rhi::ArgumentTableHandle> materialArgumentTables;

		void resetBindings(uint32_t frameCount);
		void reserveTables(std::size_t frameCount);
		void setTexture(uint32_t index, rhi::TextureViewHandle view);
		void invalidateTexture(uint32_t index);
		void markDescriptorsDirty() { ++m_generation; }
		[[nodiscard]] bool needsUpdate(uint32_t slot) const;
		void markUpdated(uint32_t slot) { m_tableGenerations.at(slot) = m_generation; }
		[[nodiscard]] std::vector<rhi::ArgumentBinding> buildLayout(bool separateSampler) const;
		[[nodiscard]] std::vector<rhi::ArgumentWrite> buildWrites(
			rhi::TextureViewHandle placeholder, bool separateSampler) const;

	private:
		struct Descriptor
		{
			rhi::TextureViewHandle view{};
			bool valid{false};
		};
		std::vector<Descriptor> m_descriptors;
		std::vector<uint64_t> m_tableGenerations;
		uint64_t m_generation{1}; // Zero identifies a newly allocated, unwritten slot.
	};
} // namespace demo
