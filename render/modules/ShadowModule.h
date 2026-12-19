#pragma once
#include "../PersistentRenderTargets.h"

#include "../CSMShadowResources.h"
#include "../PassExecutor.h"
#include "../RenderTypes.h"
#include "../RendererPipelines.h"
#include "../passes/GPUDrivenCSMShadowPass.h"
#include "../passes/GPUDrivenShadowAtlasPass.h"
#include <memory>
#include <vector>

namespace demo
{
	struct ShadowModule
	{
		ShadowTargets targets{};
		PipelineResources pipelines;
		CSMShadowResources csmShadowResources{};
		std::array<rhi::TextureViewHandle, shaderio::LCascadeCount> csmCascadeViewHandles{};
		rhi::TextureViewHandle csmCascadeArrayViewHandle{};
		rhi::BufferHandle shadowPackedVertexBufferRHI{};
		rhi::BufferHandle shadowPackedIndexBufferRHI{};
		rhi::SamplerHandle shadowPointClampSamplerHandle{};
		uint32_t shadowAtlasTileSize{512u};
		uint32_t shadowAtlasAllocatedTiles{0};
		uint64_t shadowContentVersion{1};
		std::unique_ptr<GPUDrivenCSMShadowPass> csmShadowPass;
		std::unique_ptr<GPUDrivenShadowAtlasPass> shadowAtlasPass;

		void schedule(PassExecutor& graph) const
		{
			graph.addPass(*csmShadowPass);
			graph.addPass(*shadowAtlasPass);
		}

		void bindAtlas(rhi::ArgumentTableHandle table, RTSubstituteCounters& counters)
		{
			if (shadowAtlasPass == nullptr)
			{
				return;
			}
			shadowAtlasPass->setView(ShadowAtlasPassView{
				.csmResources = &csmShadowResources,
				.atlasImage = targets.shadowAtlasImage,
				.atlasView = targets.shadowAtlasView,
				.atlasExtent = targets.shadowAtlasExtent,
				.tileSize = shadowAtlasTileSize,
				.shadowPipeline = pipelines.getCSMShadowPipelineHandle(),
				.drawArgumentTable = table,
				.shadowPackedVertexBuffer = shadowPackedVertexBufferRHI,
				.shadowPackedIndexBuffer = shadowPackedIndexBufferRHI,
				.substituteCounters = &counters,
			});
		}

		void buildCulling(rhi::Device& device, rhi::ArgumentLayoutHandle layout)
		{
			buildShadowCullingPipeline(device, layout, pipelines);
		}

		void releasePasses()
		{
			shadowAtlasPass.reset();
			csmShadowPass.reset();
		}

		void build(rhi::Device& device, const RasterPipelineInputs& inputs)
		{
			setRasterLayouts(inputs, pipelines);
			buildShadowPipelines(device, inputs, pipelines);
		}
	};
}
