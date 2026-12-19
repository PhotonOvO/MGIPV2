#pragma once
#include "RendererSession.h"

namespace demo
{
	class MobileRenderer final : public RendererSession
	{
	public:
		// Keep the existing GPU-driven raster path and the transaction DrawStream path.
		MobileRenderer() : RendererSession(rhi::BackendType::vulkan,
			{RendererType::mobile, [](const RasterGraph& stages) { stages.raster(); }}) {}

	private:
		void applyOptions(DebugPassOptions& options, const RendererSettings& settings) const override
		{
			if (const auto* config = std::get_if<MobileSettings>(&settings.pipeline))
			{
				if (config->occlusionCulling) options.enableGPUOcclusionCulling = *config->occlusionCulling;
				if (config->ambientOcclusion) options.enableAO = *config->ambientOcclusion;
				if (config->screenSpaceReflections) options.enableSSR = *config->screenSpaceReflections;
			}
		}
	};
}
