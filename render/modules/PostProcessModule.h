#pragma once

#include "../PassExecutor.h"
#include "../RenderTypes.h"
#include "../passes/GPUDrivenBloomPrefilterPass.h"
#include "../passes/GPUDrivenBloomDownsamplePass.h"
#include "../passes/GPUDrivenFinalColorPass.h"
#include <memory>
#include <vector>

namespace demo
{
	struct PostProcessModule
	{
		PostProcessTargets postProcessTargets{};
		std::vector<rhi::ArgumentTableHandle> bloomPrefilterArgumentTables;
		std::vector<std::array<rhi::ArgumentTableHandle, 4>> bloomStepInputArgumentTables;
		rhi::ArgumentLayoutHandle finalColorInputArgumentLayout{};
		std::vector<rhi::ArgumentTableHandle> finalColorInputArgumentTables;
		std::array<rhi::ArgumentLayoutHandle, 2> finalColorPipelineArgumentLayouts{};
		PipelineHandle gpuDrivenBloomPrefilterPipeline{};
		PipelineHandle gpuDrivenBloomDownsamplePipeline{};
		PipelineHandle gpuDrivenBloomUpsamplePipeline{};
		PipelineHandle gpuDrivenFinalColorPipeline{};
		std::unique_ptr<GPUDrivenBloomPrefilterPass> bloomPrefilterPass;
		std::unique_ptr<GPUDrivenBloomDownsamplePass> bloomDownsamplePass;
		std::unique_ptr<GPUDrivenFinalColorPass> finalColorPass;

		void scheduleBloom(PassExecutor& graph) const
		{
			graph.addPass(*bloomPrefilterPass);
			graph.addPass(*bloomDownsamplePass);
		}

		void scheduleComposite(PassExecutor& graph) const
		{
			graph.addPass(*finalColorPass);
		}

		void bindTemporal(const PostProcessTemporalView& temporal)
		{
			if (bloomPrefilterPass != nullptr)
			{
				bloomPrefilterPass->setTemporalView(temporal);
			}
			if (bloomDownsamplePass != nullptr)
			{
				bloomDownsamplePass->setTemporalView(temporal);
			}
			if (finalColorPass != nullptr)
			{
				finalColorPass->setTemporalView(temporal);
			}
		}

		void releasePasses()
		{
			finalColorPass.reset();
			bloomDownsamplePass.reset();
			bloomPrefilterPass.reset();
		}
	};
}
