#pragma once
#include "RendererSession.h"

namespace demo
{
	class HMobileRenderer final : public RendererSession
	{
	public:
		HMobileRenderer() : RendererSession(rhi::BackendType::metal,
			{RendererType::hmobile,
			 [](const RasterGraph& stages) { stages.raster(); },
			 [](const RasterGraph& stages, HybridRTModule& rays) { stages.hybrid(rays); }}) {}

	private:
		void applyFeatures(GPUDrivenRenderer& renderer, const RendererSettings& settings) override
		{
			const auto* config = std::get_if<HMobileSettings>(&settings.pipeline);
			if (!config) return;
			auto gi = renderer.getEditableDDGIConfig();
			if (config->rtgi) gi.rtgiEnabled = *config->rtgi;
			if (config->reflections)
			{
				gi.rtgiReflectionsEnabled = *config->reflections;
				if (*config->reflections) gi.rtgiEnabled = true;
			}
			if (config->rayTracedAO) gi.rtaoEnabled = *config->rayTracedAO;
			if (config->directLighting) gi.hybridRTDirectLightingEnabled = *config->directLighting;
			renderer.setEditableDDGIConfig(gi);
		}
	};
}
