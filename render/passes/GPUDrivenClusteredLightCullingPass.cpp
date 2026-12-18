#include "GPUDrivenClusteredLightCullingPass.h"

#include "../GPUDrivenLightResources.h"
#include "../PassBindings.h"
#include "../RenderTypes.h"
#include "../ShaderInterop.h"

#include <array>

namespace demo
{
	GPUDrivenClusteredLightCullingPass::GPUDrivenClusteredLightCullingPass(Bindings bindings)
		: m_bindings(bindings)
	{
	}

	PassNode::HandleSlice<PassResourceDependency> GPUDrivenClusteredLightCullingPass::getDependencies() const
	{
		static const std::array<PassResourceDependency, 9> dependencies = {
			PassResourceDependency::buffer(kPassPointLightBufferHandle, ResourceAccess::read,
			                               rhi::StageFlags::compute, rhi::HazardFlags::bufferWrites).optional(),
			PassResourceDependency::buffer(kPassSpotLightBufferHandle, ResourceAccess::read, rhi::StageFlags::compute, rhi::HazardFlags::bufferWrites).optional(),
			PassResourceDependency::buffer(kPassPointLightCoarseBoundsHandle, ResourceAccess::read,
			                               rhi::StageFlags::compute, rhi::HazardFlags::bufferWrites).optional(),
			PassResourceDependency::buffer(kPassSpotLightCoarseBoundsHandle, ResourceAccess::read,
			                               rhi::StageFlags::compute, rhi::HazardFlags::bufferWrites).optional(),
			PassResourceDependency::buffer(kPassLightCoarseCullingUniformHandle, ResourceAccess::read,
			                               rhi::StageFlags::compute, rhi::HazardFlags::bufferWrites).optional(),
			PassResourceDependency::buffer(kPassClusteredLightUniformHandle, ResourceAccess::read,
			                               rhi::StageFlags::compute, rhi::HazardFlags::bufferWrites).required(false),
			PassResourceDependency::buffer(kPassClusterLightCountsHandle, ResourceAccess::write,
			                               rhi::StageFlags::compute, rhi::HazardFlags::bufferWrites).required(),
			PassResourceDependency::buffer(kPassClusterLightIndicesHandle, ResourceAccess::write,
			                               rhi::StageFlags::compute, rhi::HazardFlags::bufferWrites).required(),
			PassResourceDependency::buffer(kPassClusterLightStatsHandle, ResourceAccess::write,
			                               rhi::StageFlags::compute, rhi::HazardFlags::bufferWrites).required(),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	void GPUDrivenClusteredLightCullingPass::execute(const PassContext& context) const
	{
		if (context.commandBuffer == nullptr || context.params == nullptr
			|| context.passBindings == nullptr)
		{
			return;
		}

		context.commandBuffer->beginEvent("GPUDrivenClusteredLightCulling");

		const PipelineHandle pipeline = m_bindings.pipeline;
		const rhi::ArgumentTableHandle argumentTable = m_bindings.coarseCullingArgumentTable;
		if (context.params->debugOptions.enableClusteredLighting && !pipeline.isNull() && !argumentTable.isNull())
		{
			const bool collectStats =
				// A314: binding environment comes from the frame, not from renderer getters.
				(context.passBindings->temporalFrameCounter % shaderio::LClusterStatsPeriod) == 0u;
			const rhi::BufferHandle statsBuffer = m_bindings.clusterStatsBuffer;
			if (collectStats && !statsBuffer.isNull())
			{
				rhi::ComputeEncoder* clear = context.commandBuffer->beginComputePass();
				clear->fillBuffer(statsBuffer, 0, sizeof(GPUDrivenLightResources::ClusterStats), 0u);
				context.commandBuffer->endEncoding();
				// Same-pass barrier: fillBuffer resets cluster stats, then the culling
				// dispatch accumulates into the same buffer below.
				context.commandBuffer->barrier(rhi::StageFlags::transfer, rhi::StageFlags::compute,
				                               rhi::HazardFlags::bufferWrites);
			}

			rhi::ComputeEncoder* enc = context.commandBuffer->beginComputePass();
			enc->setPipeline(pipeline);
			enc->setArgumentTable(0, argumentTable);
			enc->dispatch(rhi::DispatchDesc{(shaderio::LClusterCount + 63u) / 64u, 1u, 1u});
			context.commandBuffer->endEncoding();

			context.produced();
			// Local output barrier: transfer-cleared stats and compute-written light-list/stats
			// buffers feed fragment lighting, while stats also feed the transfer readback below.
			context.commandBuffer->barrier(rhi::StageFlags::transfer | rhi::StageFlags::compute,
			                               rhi::StageFlags::fragmentShader | rhi::StageFlags::transfer,
			                               rhi::HazardFlags::bufferWrites);

			const rhi::BufferHandle statsReadback = m_bindings.clusterStatsReadbackBuffer;
			if (collectStats && !statsBuffer.isNull() && !statsReadback.isNull())
			{
				rhi::ComputeEncoder* copy = context.commandBuffer->beginComputePass();
				copy->copyBuffer(statsBuffer, 0u, statsReadback, 0u,
				                 sizeof(GPUDrivenLightResources::ClusterStats));
				context.commandBuffer->endEncoding();
			}
		}

		context.commandBuffer->endEvent();
	}
} // namespace demo
