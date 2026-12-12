#include "GPUDrivenDepthPyramidPass.h"

#include "../GPUDrivenRenderer.h"
#include "../HiZDepthPyramid.h"
#include "../PassBindings.h"
#include "../RenderTypes.h"
#include "../VisibilityResources.h"

#include <array>

namespace demo
{
	GPUDrivenDepthPyramidPass::GPUDrivenDepthPyramidPass(GPUDrivenRenderer* renderer,
	                                                     HiZDepthPyramid* pyramid)
		: m_renderer(renderer)
		, m_pyramid(pyramid)
	{
	}

	PassNode::HandleSlice<PassResourceDependency> GPUDrivenDepthPyramidPass::getDependencies() const
	{
		static const std::array<PassResourceDependency, 2> dependencies = {
			PassResourceDependency::texture(kPassSceneDepthHandle, ResourceAccess::read, rhi::ShaderStage::compute,
			                                rhi::ResourceState::ShaderRead),
			// The pyramid is consumed as a sampled image by GPU-driven culling, and the
			// descriptor is written with VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
			// (VulkanDevice's default for a sampled binding that is not readWrite).
			// Declaring General here left the image in a layout the descriptor was not
			// written for, which validation reports as both an imageLayout mismatch on
			// the descriptor and an oldLayout mismatch on the later barrier.
			PassResourceDependency::texture(kPassDepthPyramidHandle, ResourceAccess::write, rhi::ShaderStage::compute,
			                                rhi::ResourceState::General),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	void GPUDrivenDepthPyramidPass::execute(const PassContext& context) const
	{
		if (m_pyramid == nullptr || context.commandBuffer == nullptr || context.params == nullptr
			|| context.executor == nullptr || context.visibility == nullptr)
		{
			return;
		}
		const GPUDrivenFrameTargets* frameTargets = context.params->frameTargets;
		if (frameTargets == nullptr || frameTargets->surface.sceneDepthView.isNull())
		{
			return;
		}

		context.commandBuffer->beginEvent("GPUDrivenDepthPyramid");
		const rhi::TextureHandle sourceDepthRHI =
			context.executor->getTextureRHIHandle(kPassSceneDepthHandle);
		m_pyramid->generate(context.frameIndex,
		                    *context.commandBuffer,
		                    frameTargets->surface.sceneDepthExtent,
		                    frameTargets->surface.sceneDepthView,
		                    kPassSceneDepthHandle,
		                    sourceDepthRHI);

		// Publish the chain into the culling bind group and mark it bound, exactly where the
		// former renderer-side helper did it (same point in the pass graph).
		rhi::Device* device = context.executor->getDevice();
		const rhi::ArgumentTableHandle cullingTable = context.visibility->cullingArgumentTable;
		if (device != nullptr && !cullingTable.isNull())
		{
			writeCullingDepthPyramidBinding(*device, cullingTable,
			                                m_pyramid->getMipViewsData(), m_pyramid->getMipCount());
			m_pyramid->markBoundForCulling(cullingTable, kCullingDepthPyramidBinding);
		}

		context.commandBuffer->endEvent();
	}
} // namespace demo
