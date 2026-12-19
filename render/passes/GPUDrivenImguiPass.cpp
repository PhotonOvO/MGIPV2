#include "GPUDrivenImguiPass.h"
#include "../ImGuiOverlayHost.h"
#include <array>
#include <utility>

namespace demo
{
	GPUDrivenImguiPass::GPUDrivenImguiPass(ImGuiOverlayHost* imguiHost,
	                                       const Presentation* presentation,
	                                       std::function<rhi::Extent2D()> displayExtentProvider,
	                                       OverlayCallbacks overlayCallbacks)
		: m_imguiHost(imguiHost)
		, m_presentation(presentation)
		, m_displayExtentProvider(std::move(displayExtentProvider))
		, m_overlayCallbacks(std::move(overlayCallbacks))
	{
	}

	PassNode::HandleSlice<PassResourceDependency> GPUDrivenImguiPass::getDependencies() const
	{
		static const std::array dependencies{
			// ImGui samples the offscreen viewport image and draws over it. PresentPass owns the
			// transfer-source transition for that target, so this pass only needs the sampled-read
			// layout. A readWrite/General declaration made the graph emit its own
			// TransferSrc -> General transition for a target PresentPass had already left in
			// General, which validation reported as VUID-VkImageMemoryBarrier2-oldLayout-01197.
			PassResourceDependency::texture(
				kPassOutputHandle, ResourceAccess::read,
				rhi::StageFlags::fragmentShader, rhi::HazardFlags::textureWrites, rhi::ResourceState::ShaderRead).required(),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

    void GPUDrivenImguiPass::prepareUi(const RenderParams& params) const
    {
        if (params.renderUi && m_imguiHost && m_imguiHost->isInitialized())
            m_imguiHost->renderer()->prepareUi(params, m_overlayCallbacks);
    }

	void GPUDrivenImguiPass::execute(const PassContext& context) const
	{
		if (context.commandBuffer == nullptr || context.params == nullptr)
		{
			return;
		}

		const RenderParams& params = *context.params;
		if (!params.renderUi)
		{
			if (params.recordUi)
			{
				params.recordUi();
			}
			return;
		}

		if (m_imguiHost == nullptr || !m_imguiHost->isInitialized() || m_presentation == nullptr)
		{
			if (params.recordUi)
			{
				params.recordUi();
			}
			return;
		}

		if (!params.preparedUi)
			prepareUi(params);

		const rhi::Extent2D displayExtent =
			m_displayExtentProvider ? m_displayExtentProvider() : rhi::Extent2D{};
		m_imguiHost->renderToPresentation(
			*context.commandBuffer,
			*m_presentation,
			displayExtent,
			context.frameIndex, params.preparedUi);
		// No trailing barrier here. The pass's dependency (readWrite + General) already
		// makes the graph leave the offscreen output in the persistent General layout, and
		// PresentPass blits from it afterwards. A second explicit transition to General
		// contradicted the tracked layout (VUID-VkImageMemoryBarrier2-oldLayout-01197).
	}
} // namespace demo
