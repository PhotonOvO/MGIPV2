#include "SurfaceHistoryCapturePass.h"

#include "../GPUDrivenRenderer.h"

#include <array>

namespace demo
{
	SurfaceHistoryCapturePass::SurfaceHistoryCapturePass(GPUDrivenRenderer* renderer)
		: m_renderer(renderer)
	{
	}

	PassNode::HandleSlice<PassResourceDependency> SurfaceHistoryCapturePass::getDependencies() const
	{
		static const std::array<PassResourceDependency, 2> dependencies = {
			PassResourceDependency::texture(kPassSceneDepthHandle, ResourceAccess::read, rhi::ShaderStage::compute,
			                                rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassGBuffer1Handle, ResourceAccess::read, rhi::ShaderStage::compute,
			                                rhi::ResourceState::ShaderRead),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	void SurfaceHistoryCapturePass::execute(const PassContext& context) const
	{
		if (m_renderer == nullptr || context.commandBuffer == nullptr || context.params == nullptr)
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
		m_renderer->getTemporalSurfaceHistory().encodeCapture(*context.commandBuffer, context.frameIndex, extent);
		context.commandBuffer->endEvent();
	}
} // namespace demo
