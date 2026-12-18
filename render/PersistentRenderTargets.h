#pragma once

#include "../rhi/RHIDevice.h"
#include <functional>

namespace demo
{
	// Owns the screen-space, shadow atlas and hybrid RT images. Passes only borrow handles.
	struct PersistentRenderTargets
	{
		PersistentRenderTargets() = default;
		PersistentRenderTargets(const PersistentRenderTargets&) = delete;
		PersistentRenderTargets& operator=(const PersistentRenderTargets&) = delete;

		using Upload = std::function<void(std::function<void(rhi::CommandBuffer&)>)>;
		enum class Change { none, traceOnly, full };
		Change resize(rhi::Device&, rhi::Extent2D sceneExtent, float rtgiScale, const Upload&);
		void shutdown(rhi::Device&);

		// Phase-7 compute targets: RHI-owned textures + their sampled/storage views.
		rhi::TextureHandle aoRawImage{};
		rhi::TextureViewHandle aoRawView{};
		// RTGI / RT-reflection targets (T1.2). Raw + temporal history run at the trace
		// resolution (rtgiResolutionScale); the resolved outputs are always full res.
		rhi::TextureHandle rtgiDiffuseRaw{};
		rhi::TextureViewHandle rtgiDiffuseRawView{};
		rhi::TextureHandle rtReflectionRaw{};
		rhi::TextureViewHandle rtReflectionRawView{};
		rhi::TextureHandle rtgiDiffuseHistory[2]{};
		rhi::TextureViewHandle rtgiDiffuseHistoryView[2]{};
		rhi::TextureHandle rtReflectionHistory[2]{};
		rhi::TextureViewHandle rtReflectionHistoryView[2]{};
		rhi::TextureHandle rtgiDiffuseResolved{};
		rhi::TextureViewHandle rtgiDiffuseResolvedView{};
		rhi::TextureHandle rtReflectionResolved{};
		rhi::TextureViewHandle rtReflectionResolvedView{};
		float rtgiAppliedResolutionScale{0.0f};
		rhi::Extent2D rtgiTraceExtent{};
		rhi::TextureHandle aoDenoisedImage{};
		rhi::TextureViewHandle aoDenoisedView{};
		rhi::TextureHandle ssrRawImage{};
		rhi::TextureViewHandle ssrRawView{};
		rhi::TextureHandle ssrDenoisedImage{};
		rhi::TextureViewHandle ssrDenoisedView{};
		rhi::TextureHandle shadowAtlasImage{};
		rhi::TextureViewHandle shadowAtlasView{};
		rhi::Extent2D phase7HalfExtent{};
		rhi::Extent2D shadowAtlasExtent{2048u, 2048u};

	private:
		rhi::Extent2D m_sceneExtent{};
	};
}
