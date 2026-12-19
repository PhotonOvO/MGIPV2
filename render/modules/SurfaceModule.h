#pragma once

#include "../HiZDepthPyramid.h"
#include "../PassExecutor.h"
#include "../RenderTypes.h"
#include "../RendererPipelines.h"
#include "../passes/GPUDrivenDepthPrepass.h"
#include "../passes/GPUDrivenDepthPyramidPass.h"
#include "../passes/GPUDrivenGBufferPass.h"
#include "../passes/SurfaceHistoryCapturePass.h"
#include "../passes/GPUDrivenVelocityPass.h"
#include "../passes/GPUDrivenForwardPass.h"
#include <memory>
#include <vector>

namespace demo
{
	struct SurfaceModule
	{
		PipelineResources pipelines;
		HiZDepthPyramid hiZDepthPyramid;
		PipelineHandle gpuDrivenVelocityPipeline{};
		std::unique_ptr<GPUDrivenDepthPrepass> depthPrepass;
		std::unique_ptr<GPUDrivenDepthPyramidPass> depthPyramidPass;
		std::unique_ptr<GPUDrivenGBufferPass> gbufferPass;
		std::unique_ptr<SurfaceHistoryCapturePass> surfaceHistoryCapturePass;
		std::unique_ptr<GPUDrivenVelocityPass> velocityPass;
		std::unique_ptr<GPUDrivenForwardPass> forwardPass;

		void scheduleDepth(PassExecutor& graph) const
		{
			graph.addPass(*depthPrepass);
			graph.addPass(*depthPyramidPass);
		}

		void scheduleGBuffer(PassExecutor& graph) const
		{
			graph.addPass(*gbufferPass);
		}

		void scheduleVelocity(PassExecutor& graph) const
		{
			graph.addPass(*velocityPass);
		}

		void scheduleForward(PassExecutor& graph) const
		{
			graph.addPass(*forwardPass);
		}

		void scheduleHistoryCapture(PassExecutor& graph) const
		{
			graph.addPass(*surfaceHistoryCapturePass);
		}

		void releasePasses()
		{
			forwardPass.reset();
			velocityPass.reset();
			surfaceHistoryCapturePass.reset();
			gbufferPass.reset();
			depthPyramidPass.reset();
			depthPrepass.reset();
		}

		void build(rhi::Device& device, const RasterPipelineInputs& inputs)
		{
			setRasterLayouts(inputs, pipelines);
			buildDepthPipelines(device, inputs, pipelines);
			buildGBufferPipelines(device, inputs, pipelines);
			buildForwardPipelines(device, inputs, pipelines);
		}
	};
}
