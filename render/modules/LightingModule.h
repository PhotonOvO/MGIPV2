#pragma once

#include "../GPUDrivenLightResources.h"
#include "../LightResources.h"
#include "../IBLResources.h"
#include "../ArgumentTableOwner.h"
#include "../PassExecutor.h"
#include "../RenderTypes.h"
#include "../passes/GPUDrivenClusteredLightCullingPass.h"
#include "../passes/GPUDrivenLightPass.h"
#include "../passes/GPUDrivenSkyboxPass.h"
#include <memory>
#include <vector>

namespace demo
{
	struct LightingModule
	{
		ArgumentTableOwner lightingBindings;
		LightResources sceneLightResources{};
		GPUDrivenLightResources lightResources;
		rhi::ArgumentLayoutHandle lightingArgumentLayout{};
		rhi::ArgumentLayoutHandle lightingSceneArgumentLayout{};
		rhi::ArgumentLayoutHandle lightCoarseCullingArgumentLayout{};
		std::vector<rhi::BufferHandle> lightCoarseCullingBufferHandles;
		std::vector<rhi::BufferHandle> lightingInputBufferHandles;
		std::vector<rhi::ArgumentTableHandle> lightCoarseCullingArgumentTables;
		std::vector<rhi::ArgumentTableHandle> lightingSceneArgumentTables;
		std::vector<rhi::ArgumentTableHandle> lightingInputArgumentTables;
		std::vector<rhi::ArgumentTableHandle> lightOpaqueInputArgumentTables;
		rhi::SamplerHandle iblCubeSamplerHandle{};
		rhi::SamplerHandle iblLutSamplerHandle{};
		std::array<rhi::ArgumentLayoutHandle, 2> lightPipelineArgumentLayouts{};
		PipelineHandle gpuDrivenLightHdrPipeline{};
		PipelineHandle gpuDrivenSkyboxPipeline{};
		PipelineHandle clusteredLightCullingPipeline{};
		std::vector<shaderio::LightData> gpuDrivenPointLights;
		std::vector<shaderio::LightData> gpuDrivenSpotLights;
		rhi::TextureHandle iblEnvironmentImage{};
		rhi::TextureViewHandle iblEnvironmentView{};
		IBLResources iblResources{};
		rhi::TextureFormat iblEnvironmentFormat{rhi::TextureFormat::undefined};
		rhi::Extent2D iblEnvironmentExtent{};
		uint32_t iblEnvironmentMipCount{0};
		uint64_t iblEnvironmentEstimatedBytes{0};
		bool iblEnvironmentLoaded{false};
		bool iblUsingFallback{true};
		bool cachedIBLEnvironmentEnabled{false};
		std::string iblEnvironmentPath;
		std::string iblEnvironmentStatus{"Not initialized"};
		std::unique_ptr<GPUDrivenClusteredLightCullingPass> clusteredLightCullingPass;
		std::unique_ptr<GPUDrivenLightPass> lightPass;
		std::unique_ptr<GPUDrivenSkyboxPass> skyboxPass;

		void scheduleClusters(PassExecutor& graph) const
		{
			graph.addPass(*clusteredLightCullingPass);
		}

		void scheduleLighting(PassExecutor& graph) const
		{
			graph.addPass(*lightPass);
			graph.addPass(*skyboxPass);
		}

		void bindClusters(uint32_t frameIndex)
		{
			if (clusteredLightCullingPass == nullptr)
			{
				return;
			}
			clusteredLightCullingPass->setBindings(GPUDrivenClusteredLightCullingPass::Bindings{
				.pipeline = clusteredLightCullingPipeline,
				.coarseCullingArgumentTable = frameIndex < lightCoarseCullingArgumentTables.size()
					? lightCoarseCullingArgumentTables[frameIndex] : rhi::ArgumentTableHandle{},
				.clusterStatsBuffer = lightResources.getClusterStatsBuffer(frameIndex),
				.clusterStatsReadbackBuffer = lightResources.getClusterStatsReadbackBuffer(frameIndex),
			});
		}

		void releasePasses()
		{
			skyboxPass.reset();
			lightPass.reset();
			clusteredLightCullingPass.reset();
		}
	};
}
