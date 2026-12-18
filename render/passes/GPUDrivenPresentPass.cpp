#include "GPUDrivenPresentPass.h"

#include "../PassBindings.h"
#include "../Presentation.h"
#include "../RenderTypes.h"

#include <array>
#include <utility>

namespace demo
{
	GPUDrivenPresentPass::GPUDrivenPresentPass(Bindings bindings)
		: m_bindings(std::move(bindings))
	{
	}

	PassNode::HandleSlice<PassResourceDependency> GPUDrivenPresentPass::getDependencies() const
	{
		static const std::array<PassResourceDependency, 2> dependencies = {
			// The pass blits out of this target, so the read side is a transfer source.
			PassResourceDependency::texture(kPassOutputHandle, ResourceAccess::read, rhi::StageFlags::transfer, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::TransferSrc).required(),
			// The blit writes here, so the write side lands in TransferDst; the pass then
			// transitions the swapchain to its presentation layout explicitly.
			PassResourceDependency::texture(kPassSwapchainHandle, ResourceAccess::write, rhi::StageFlags::transfer, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::TransferDst).optional(),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	void GPUDrivenPresentPass::execute(const PassContext& context) const
	{
		if (m_bindings.presentation == nullptr || context.commandBuffer == nullptr || context.params == nullptr
			|| context.passBindings == nullptr)
		{
			return;
		}
		// A314: binding environment comes from the frame, not from renderer getters.
		const PassBindings& bindings = *context.passBindings;

		context.commandBuffer->beginEvent("GPUDrivenPresent");
		// The output texture is display-resolution (post/FinalColor run at the display
		// extent after MetalFX temporal upscaling), so blit from the display extent,
		// not the scaled scene render extent.
		const rhi::Extent2D srcExtent = bindings.displayExtent;
		const rhi::Extent2D dstExtent =
			m_bindings.getSwapchainExtent ? m_bindings.getSwapchainExtent() : rhi::Extent2D{};
		// Wave 6: blit through the registry. Both images are color, single mip/layer, so
		// the resourceBarrier aspect/range pitfalls that block depth/array textures do not
		// apply here. If either handle is unresolved, the pass exits without recording a blit.
		const rhi::TextureHandle srcTex =
			m_bindings.getSourceTexture ? m_bindings.getSourceTexture() : rhi::TextureHandle{};
		const rhi::TextureHandle dstTex =
			(m_bindings.presentation->swapchain != nullptr && m_bindings.presentation->hasAcquiredImage)
				? m_bindings.presentation->swapchain->currentTexture()
				: rhi::TextureHandle{};
		if (srcTex.isNull() || dstTex.isNull()
			|| srcExtent.width == 0u || srcExtent.height == 0u
			|| dstExtent.width == 0u || dstExtent.height == 0u)
		{
			context.commandBuffer->endEvent();
			return;
		}

		const float srcAspect = static_cast<float>(srcExtent.width) / static_cast<float>(srcExtent.height);
		const float dstAspect = static_cast<float>(dstExtent.width) / static_cast<float>(dstExtent.height);
		int32_t dstY0 = 0;
		int32_t dstY1 = static_cast<int32_t>(dstExtent.height);
		int32_t dstX0 = 0;
		int32_t dstX1 = static_cast<int32_t>(dstExtent.width);

		if (dstAspect > srcAspect)
		{
			const int32_t scaledWidth = static_cast<int32_t>(dstExtent.height * srcAspect);
			const int32_t barWidth = (dstExtent.width - scaledWidth) / 2;
			dstX0 = barWidth;
			dstX1 = barWidth + scaledWidth;
		}
		else if (dstAspect < srcAspect)
		{
			const int32_t scaledHeight = static_cast<int32_t>(dstExtent.width / srcAspect);
			const int32_t barHeight = (dstExtent.height - scaledHeight) / 2;
			dstY0 = barHeight;
			dstY1 = barHeight + scaledHeight;
		}

		// Discard the acquired swapchain image, clear the complete target, then
		// aspect-fit the scene into it. The blit may not cover letterbox bars, so a
		// clear is required before transparent ImGui windows are composited.
		const rhi::TextureSubresourceRange colorRange{rhi::TextureAspect::color, 0, 1, 0, 1};
		const rhi::TextureBarrier toClear[] = {
			// srcTex reaches TransferSrc through this pass dependency declaration
			// (read + TransferSrc); the graph knows what the previous pass left behind.
			// Repeating the transition here with a hard-coded source state contradicted
			// the tracked layout. Only the swapchain destination is handled explicitly.
			{
				// Swapchain images are undefined on first acquire and remain in PRESENT
				// between frames; Undefined is the intentional discard boundary for the
				// clear-and-blit destination.
				.texture = dstTex, .before = rhi::ResourceState::Undefined, .after = rhi::ResourceState::General,
				.range = colorRange
			},
		};
		context.commandBuffer->resourceBarrier(toClear, {});
		context.commandBuffer->clearColorTexture(
			dstTex, colorRange, rhi::ClearColorValue{0.0f, 0.0f, 0.0f, 1.0f});
		const std::array toBlit{
			rhi::TextureBarrier{
				.texture = dstTex,
				.before = rhi::ResourceState::General,
				.after = rhi::ResourceState::TransferDst,
				.range = colorRange,
			},
		};
		context.commandBuffer->resourceBarrier(toBlit, {});

		rhi::ComputeEncoder* enc = context.commandBuffer->beginComputePass();
		enc->blitTexture(rhi::TextureBlitDesc{
			.srcTexture = srcTex,
			.dstTexture = dstTex,
			.aspect = rhi::TextureAspect::color,
			.srcOffsets = {
				{0, 0, 0}, {static_cast<int32_t>(srcExtent.width), static_cast<int32_t>(srcExtent.height), 1}
			},
			.dstOffsets = {{dstX0, dstY0, 0}, {dstX1, dstY1, 1}},
		});
		context.commandBuffer->endEncoding();
		context.produced();

		// Leave the swapchain in General only when ImGui will consume it. Headless
		// automation can transition directly to Present in this existing barrier.
		const rhi::ResourceState swapchainAfterBlit = context.params->renderUi
			? rhi::ResourceState::General
			: rhi::ResourceState::Present;
		const rhi::TextureBarrier fromBlit[] = {
			{
				.texture = dstTex, .before = rhi::ResourceState::TransferDst, .after = swapchainAfterBlit,
				.range = colorRange
			},
			// No entry for srcTex. Its transfer-source layout comes from this pass's
			// dependency declaration, and the graph is what tracks layouts between passes:
			// an explicit transfer back to General here was invisible to that tracking, so
			// the next consumer's barrier still used TransferSrc as the current layout
			// (VUID-VkImageMemoryBarrier2-oldLayout-01197). Downstream passes declare the
			// layout they need and the graph performs the transition.
		};
		context.commandBuffer->resourceBarrier(fromBlit, {});

		context.commandBuffer->endEvent();
	}
} // namespace demo
