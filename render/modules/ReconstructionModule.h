#pragma once
#include "../PersistentRenderTargets.h"

#include "../FrameHistory.h"
#include "../rt/SignalReconstruction.h"
#include "../PassExecutor.h"
#include "../RenderTypes.h"
#include "../passes/RTGIDenoisePass.h"
#include "../passes/GPUDrivenTAAResolvePass.h"
#include <memory>
#include <vector>

namespace demo
{
	struct ReconstructionModule
	{
		ReconstructionTargets targets{};
		std::vector<rhi::ArgumentTableHandle> taaResolveInputArgumentTables;
		PipelineHandle gpuDrivenTAAResolvePipeline{};
		FrameHistory history;
		SignalReconstruction signalReconstruction{};
		std::unique_ptr<RTGIDenoisePass> rtgiDenoisePass;
		std::unique_ptr<GPUDrivenTAAResolvePass> taaResolvePass;

		void scheduleDenoise(PassExecutor& graph) const
		{
			graph.addPass(*rtgiDenoisePass);
		}

		void scheduleTemporal(PassExecutor& graph) const
		{
			graph.addPass(*taaResolvePass);
		}

		void bindTemporal(rhi::Device* device, rhi::TextureHandle depth, rhi::ArgumentTableHandle table)
		{
			if (taaResolvePass != nullptr)
			{
				const glm::vec2 jitterUv = history.frame.currentTAAJitterUv;
				taaResolvePass->setView(TAAResolveView{
					.device = device,
					.sceneDepthImage = depth,
					.pipeline = gpuDrivenTAAResolvePipeline,
					.inputArgumentTable = table,
					.currentJitterUvX = jitterUv.x,
					.currentJitterUvY = jitterUv.y,
					.taaHistoryValid = history.frame.taaHistoryValid,
					.metalFxTemporalActive = history.frame.metalFxTemporalActive,
					.metalFxHistoryValid = history.frame.metalFxHistoryValid,
				});
			}
		}

		void releasePasses()
		{
			taaResolvePass.reset();
			rtgiDenoisePass.reset();
		}
	};
}
