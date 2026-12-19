#pragma once

#include "../DDGIConfig.h"
#include "../FlaxDDGIResources.h"
#include "../rt/RadianceCache.h"
#include "../rt/intro/SHaRCRenderer.h"
#include "../PassExecutor.h"
#include "../RenderTypes.h"
#include "../passes/SHaRCUpdatePass.h"
#include "../passes/SHaRCResolvePass.h"
#include "../passes/GlobalSDFPass.h"
#include "../passes/GlobalSurfaceAtlasPass.h"
#include "../passes/SurfaceAtlasRasterPass.h"
#include "../passes/FlaxDDGIPass.h"
#include <memory>
#include <vector>

namespace demo
{
	struct RadianceCacheModule
	{
		DDGIConfig ddgiConfig{};
		SHaRCRenderer sharcRenderer{};
		FlaxDDGIResources flaxDDGIResources;
		GlobalSurfaceAtlasPass surfaceAtlasPass;
		SurfaceAtlasRasterPass surfaceAtlasRasterPass;
		std::vector<DDGICascadeDesc> flaxDDGICascades;
		std::vector<uint32_t> flaxCascadeFrameCounters;
		glm::vec3 flaxLastCameraPosition{0.0f};
		bool flaxCascadesNeedUpdate{true};
		glm::vec3 cachedLightDirection{0.4f, 0.7f, 0.3f};
		glm::vec3 cachedLightColor{0.7f, 0.55f, 0.35f};
		bool cachedFlaxLightValid{false};
		GlobalSDFMeshEntry ddgiMeshSDFEntry{};
		bool ddgiMeshSDFLoaded{false};
		std::string ddgiMeshSDFPath;
		RadianceCache radianceCache{};
		std::vector<shaderio::FlaxDDGIRadianceSource> flaxRadianceSources;
		std::unique_ptr<SHaRCUpdatePass> sharcUpdatePass;
		std::unique_ptr<SHaRCResolvePass> sharcResolvePass;
		std::unique_ptr<GlobalSDFPass> globalSDFPass;
		std::unique_ptr<FlaxDDGIPass> flaxDDGIPass;

		void scheduleProbes(PassExecutor& graph) const
		{
			graph.addPass(*globalSDFPass);
			graph.addPass(*flaxDDGIPass);
		}

		void scheduleCache(PassExecutor& graph) const
		{
			graph.addPass(*sharcUpdatePass);
			graph.addPass(*sharcResolvePass);
		}

		void updateCascades(const glm::vec3& cameraPos, const glm::vec3& coverageCenter)
		{
			if (!flaxDDGIResources.isInitialized()) return;

			const uint32_t cascadeCount = flaxDDGIResources.getCascadeCount();
			if (cascadeCount == 0) return;

			// Init counters on first call
			if (flaxCascadeFrameCounters.size() < cascadeCount)
				flaxCascadeFrameCounters.assign(cascadeCount, 0u);

			// Detect camera movement for snapping.
			// Threshold: half the smallest cascade's probe spacing.
			const float moveDist = glm::length(cameraPos - flaxLastCameraPosition);
			const auto& ppc = flaxDDGIResources.getProbesPerCascade();
			float snapThreshold = 0.0f;
			if (!ppc.empty()) {
				// Use half the first (inner) cascade's spacing as snap threshold
				const DDGIConfig& config = ddgiConfig;
				snapThreshold = config.probeSpacing * 0.5f;
			}
			const bool cameraMoved = moveDist > snapThreshold;

			if (cameraMoved)
				flaxCascadesNeedUpdate = true;

			// Increment per-cascade frame counters; each cascade updates at its own frequency
			for (uint32_t c = 0; c < cascadeCount; ++c)
			{
				flaxCascadeFrameCounters[c]++;
			}

			const bool historyInvalidated = FlaxDDGIResources::computeCascades(
				ddgiConfig, cameraPos, coverageCenter, ppc, flaxDDGICascades);
			if (historyInvalidated && flaxDDGIPass != nullptr)
			{
				flaxDDGIPass->requestRuntimeReset();
			}

			flaxLastCameraPosition = cameraPos;
		}

		void releasePasses()
		{
			flaxDDGIPass.reset();
			globalSDFPass.reset();
			sharcResolvePass.reset();
			sharcUpdatePass.reset();
		}
	};
}
