#pragma once
#include "WorldDebugDraw.h"

#include "../PassExecutor.h"
#include "../RenderTypes.h"
#include "../RendererPipelines.h"
#include "../passes/DDGIDebugPass.h"
#include <memory>
#include <vector>

namespace demo
{
	struct DebugDrawModule
	{
		PipelineResources pipelines;
		std::unique_ptr<DDGIDebugPass> ddgiDebugPass;

		void schedule(PassExecutor& graph) const
		{
			graph.addPass(*ddgiDebugPass);
		}

		void releasePasses()
		{
			ddgiDebugPass.reset();
		}

		void build(rhi::Device& device, const RasterPipelineInputs& inputs)
		{
			setRasterLayouts(inputs, pipelines);
			buildDebugPipelines(device, inputs, pipelines);
		}
	};
}
