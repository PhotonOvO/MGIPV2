#pragma once

#include "../RenderDevice.h"
#include "MaterialResources.h"
#include <unordered_map>

namespace demo
{
	static_assert(RenderDevice::kDemoMaterialSlotCount == MaterialResources::defaultSlotCount);

#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
	// A complete resource generation constructed away from all legacy pools.
	// The bridge publishes one shared pointer only after the immutable renderer
	// generation has been accepted, so readers never observe partial tables.
	struct RenderDevice::SceneTransactionResources
	{
		struct FrameUseState
		{
			rhi::QueueIdentity queue{};
			std::atomic<uint64_t> latestSubmissionValue{0u};
			std::atomic<uint32_t> recordingCount{0u};
		};

		struct MeshEntry
		{
			MeshHandle handle{};
			MeshRecord record{};
		};
		struct TextureEntry
		{
			TextureHandle handle{};
			MaterialResources::TextureRecord record{};
		};
		struct MaterialEntry
		{
			MaterialHandle handle{};
			MaterialResources::MaterialRecord record{};
		};

		std::vector<MeshEntry> meshes;
		// O(1) lookup for the per-draw mesh resolve, keyed by packed handle
		// (generation << 32 | index). The per-draw linear scan over `meshes` made
		// the direct-draw recording O(draws * meshes).
		std::unordered_map<uint64_t, size_t> meshIndexByHandle;
		std::vector<TextureEntry> textures;
		std::vector<MaterialEntry> materials;
		rhi::ArgumentLayoutHandle descriptorLayout{};
		rhi::ArgumentTableHandle descriptorTable{};
		rhi::SamplerHandle sampler{};
		uint64_t descriptorGeneration{0u};
		uint64_t publicationGeneration{0u};
		std::shared_ptr<FrameUseState> frameUse;
	};
#endif
} // namespace demo
