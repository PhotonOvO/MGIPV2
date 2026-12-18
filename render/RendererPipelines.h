#pragma once

#include "PipelineResources.h"
#include "../rhi/RHIBackend.h"

namespace demo
{
	// Borrowed layouts remain owned by the frame/scene binding producers.
	struct RasterPipelineInputs
	{
		rhi::BackendType backend{};
		uint32_t materialSlotCount{};
		rhi::ArgumentLayoutHandle material{}, scene{}, camera{}, geometryCamera{}, draw{}, mdiDraw{};
		std::array<rhi::TextureFormat, 3> colorFormats{};
		rhi::TextureFormat depth{}, shadow{}, output{}, hdr{};
	};

	void setRasterLayouts(const RasterPipelineInputs& inputs, PipelineResources& outPipelines);
	void buildSampleRasterPipelines(rhi::Device& device, const RasterPipelineInputs& inputs, PipelineResources& outPipelines);
	void buildDepthPipelines(rhi::Device& device, const RasterPipelineInputs& inputs, PipelineResources& outPipelines);
	void buildGBufferPipelines(rhi::Device& device, const RasterPipelineInputs& inputs, PipelineResources& outPipelines);
	void buildShadowPipelines(rhi::Device& device, const RasterPipelineInputs& inputs, PipelineResources& outPipelines);
	void buildForwardPipelines(rhi::Device& device, const RasterPipelineInputs& inputs, PipelineResources& outPipelines);
	void buildDebugPipelines(rhi::Device& device, const RasterPipelineInputs& inputs, PipelineResources& outPipelines);
	void buildSampleComputePipeline(rhi::Device& device, PipelineResources& outPipelines);
	void buildVisibilityPipeline(rhi::Device& device, rhi::ArgumentLayoutHandle layout, PipelineResources& outPipelines);
	void buildShadowCullingPipeline(rhi::Device& device, rhi::ArgumentLayoutHandle layout, PipelineResources& outPipelines);
}
