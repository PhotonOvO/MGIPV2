#include "SurfaceHistoryCapturePass.h"

#include "../RenderTypes.h"
#include "../scene/TemporalSurfaceHistory.h"

#include <array>

namespace demo
{
	SurfaceHistoryCapturePass::SurfaceHistoryCapturePass(TemporalSurfaceHistory* surfaceHistory)
		: m_surfaceHistory(surfaceHistory)
	{
	}

	PassNode::HandleSlice<PassResourceDependency> SurfaceHistoryCapturePass::getDependencies() const
	{
		static const std::array<PassResourceDependency, 2> dependencies = {
			PassResourceDependency::texture(kPassSceneDepthHandle, ResourceAccess::read, rhi::StageFlags::compute, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).required(),
			PassResourceDependency::texture(kPassGBuffer1Handle, ResourceAccess::read, rhi::StageFlags::compute, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).required(),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	void SurfaceHistoryCapturePass::execute(const PassContext& context) const
	{
		if (m_surfaceHistory == nullptr || context.commandBuffer == nullptr || context.params == nullptr)
		{
			return;
		}
		const GPUDrivenFrameTargets* frameTargets = context.params->frameTargets;
		if (frameTargets == nullptr)
		{
			return;
		}
		const rhi::Extent2D extent = frameTargets->surface.sceneDepthExtent;
		if (extent.width == 0u || extent.height == 0u)
		{
			return;
		}
		context.commandBuffer->beginEvent("SurfaceHistoryCapturePass");
		m_surfaceHistory->encodeCapture(*context.commandBuffer, context.frameIndex, extent);
		context.commandBuffer->endEvent();
	}
} // namespace demo
