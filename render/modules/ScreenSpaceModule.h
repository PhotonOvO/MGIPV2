#pragma once
#include "../PersistentRenderTargets.h"

#include "../ArgumentTableOwner.h"
#include "../PassExecutor.h"
#include "../RenderTypes.h"
#include "../passes/GPUDrivenAOPass.h"
#include "../passes/GPUDrivenSSRPass.h"
#include <memory>
#include <vector>

namespace demo
{
	struct ScreenSpaceModule
	{
		ScreenSpaceTargets targets{};
		struct SsrTempArgumentTable
		{
			rhi::ArgumentTableHandle table{};
			rhi::TextureViewHandle historyView{};
			rhi::TextureViewHandle depthView{};
			rhi::TextureViewHandle gbufferView0{};
			rhi::TextureViewHandle gbufferView1{};
			rhi::TextureViewHandle rawView{};
			rhi::BufferHandle cameraBuffer{};
			uint32_t cameraOffset{0};
		};
		ArgumentTableOwner screenBindings;
		rhi::ArgumentLayoutHandle aoArgumentLayout{};
		PipelineHandle gtaoPipelineHandle{};
		PipelineHandle aoDenoisePipelineHandle{};
		PipelineHandle ssrTracePipelineHandle{};
		PipelineHandle ssrDenoisePipelineHandle{};
		rhi::ArgumentLayoutHandle ssrLayoutHandle{};
		std::vector<rhi::ArgumentTableHandle> aoArgumentTables;
		std::vector<rhi::ArgumentTableHandle> aoDenoiseArgumentTables;
		std::vector<rhi::ArgumentTableHandle> ssrDenoiseArgumentTables;
		std::vector<SsrTempArgumentTable> ssrTempArgumentTables;
		std::unique_ptr<GPUDrivenAOPass> aoPass;
		std::unique_ptr<GPUDrivenSSRPass> ssrPass;

		void schedule(PassExecutor& graph) const
		{
			graph.addPass(*aoPass);
			graph.addPass(*ssrPass);
		}

		void bind(uint32_t frameIndex, RTSubstituteCounters& counters)
		{
			const auto table = [frameIndex](const auto& tables) {
				return frameIndex < tables.size() ? tables[frameIndex] : rhi::ArgumentTableHandle{};
			};
			const rhi::Extent2D halfExtent = targets.phase7HalfExtent;
			if (aoPass != nullptr)
			{
				aoPass->setBindings(ScreenSpaceEffectView{
					.halfExtent = halfExtent,
					.rawImage = targets.aoRawImage,
					.denoisedImage = targets.aoDenoisedImage,
					.tracePipeline = gtaoPipelineHandle,
					.denoisePipeline = aoDenoisePipelineHandle,
					.traceArgumentTable = table(aoArgumentTables),
					.denoiseArgumentTable = table(aoDenoiseArgumentTables),
					.substituteCounters = &counters,
				});
			}
			if (ssrPass != nullptr)
			{
				ssrPass->setEffectView(ScreenSpaceEffectView{
					.halfExtent = halfExtent,
					.rawImage = targets.ssrRawImage,
					.denoisedImage = targets.ssrDenoisedImage,
					.tracePipeline = ssrTracePipelineHandle,
					.denoisePipeline = ssrDenoisePipelineHandle,
					.traceArgumentTable = {},
					.denoiseArgumentTable = table(ssrDenoiseArgumentTables),
					.substituteCounters = &counters,
				});
			}
		}

		void releasePasses()
		{
			ssrPass.reset();
			aoPass.reset();
		}
	};
}
