#pragma once
#include "RendererSession.h"

namespace demo
{
	class FrontierRenderer final : public RendererSession
	{
	public:
		FrontierRenderer() : RendererSession(rhi::BackendType::d3d12,
			{RendererType::frontier, [](const RasterGraph& stages) { stages.raster(); }}) {}

	private:
		void applyOptions(DebugPassOptions& options, const RendererSettings& settings) const override
		{
			if (const auto* config = std::get_if<FrontierSettings>(&settings.pipeline))
			{
				if (config->clusteredLighting) options.enableClusteredLighting = *config->clusteredLighting;
				if (config->shadowAtlas) options.enableShadowAtlas = *config->shadowAtlas;
			}
		}
	};
}
