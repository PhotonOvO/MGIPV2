#pragma once

#include "ImGuiRhiRenderer.h"
#include "Presentation.h"
#include "../rhi/RHICommandBuffer.h"
#include "../rhi/RHIDevice.h"
#include "../rhi/RHITypes.h"

#include <cstdint>
#include <span>

namespace demo
{
	// A109: externalized ImGui RHI host previously owned by RenderDevice.
	// Owned by the application/renderer layer (e.g., GPUDrivenRenderer) and safe to
	// leave uninitialized in headless mode.
	class ImGuiOverlayHost
	{
	public:
		ImGuiOverlayHost() = default;
		~ImGuiOverlayHost() = default;

		ImGuiOverlayHost(const ImGuiOverlayHost&) = delete;
		ImGuiOverlayHost& operator=(const ImGuiOverlayHost&) = delete;

		void init(rhi::Device& device,
		          rhi::TextureFormat swapchainFormat,
		          uint32_t frameCount,
		          void* window)
		{
			ImGuiRhiRenderer::InitInfo rendererInfo{
				.device = &device,
				.swapchainFormat = swapchainFormat,
				.frameCount = frameCount,
				.window = window,
			};
			m_renderer.init(rendererInfo);
		}

		void shutdown()
		{
			m_renderer.shutdown();
		}

		[[nodiscard]] bool isInitialized() const
		{
			return m_renderer.isInitialized();
		}

		[[nodiscard]] ImGuiRhiRenderer* renderer() noexcept
		{
			return &m_renderer;
		}

		[[nodiscard]] const ImGuiRhiRenderer* renderer() const noexcept
		{
			return &m_renderer;
		}

		void beginFrame()
		{
			if (m_renderer.isInitialized())
			{
				m_renderer.newFrame();
			}
		}

		[[nodiscard]] ImGuiRhiRenderer::TextureID registerDebugTexture(rhi::TextureViewHandle view)
		{
			if (!m_renderer.isInitialized())
			{
				return 0u;
			}
			return m_renderer.registerTexture(view, rhi::ArgumentAccessIntent::readWrite);
		}

		void unregisterDebugTexture(ImGuiRhiRenderer::TextureID textureId)
		{
			if (textureId != 0u && m_renderer.isInitialized())
			{
				m_renderer.unregisterTexture(textureId);
			}
		}

		void renderToPresentation(rhi::CommandBuffer& cmdBuffer,
		                          const Presentation& presentation,
		                          rhi::Extent2D targetExtent,
		                          uint32_t frameIndex)
		{
			if (!m_renderer.isInitialized() || presentation.swapchain == nullptr)
			{
				return;
			}

			rhi::TextureHandle targetHandle{};
			rhi::TextureViewHandle targetView{};
			if (presentation.swapchain->frameGenerationActive())
			{
				// FG: draw ImGui into the screen-space overlay (never interpolated); the
				// present thread alpha-blends it onto each drawable after the copy.
				targetHandle = presentation.swapchain->frameGenerationUiOverlayTexture();
				targetView = presentation.swapchain->frameGenerationUiOverlayView();
				if (!targetHandle.isNull())
				{
					const rhi::TextureSubresourceRange range{rhi::TextureAspect::color, 0, 1, 0, 1};
					const rhi::TextureBarrier toClear{
						.texture = targetHandle,
						.before = rhi::ResourceState::General,
						.after = rhi::ResourceState::General,
						.range = range,
					};
					cmdBuffer.resourceBarrier(std::span{&toClear, 1}, {});
					cmdBuffer.clearColorTexture(targetHandle, range, rhi::ClearColorValue{0.0f, 0.0f, 0.0f, 0.0f});
				}
			}
			else
			{
				if (!presentation.hasAcquiredImage)
				{
					return;
				}
				targetHandle = presentation.swapchain->currentTexture();
				targetView = presentation.swapchain->textureView(presentation.currentImageIndex);
			}

			if (targetHandle.isNull() || targetView.isNull())
			{
				return;
			}

			const rhi::Extent2D resolvedExtent =
				(targetExtent.width > 0u && targetExtent.height > 0u)
					? targetExtent
					: presentation.swapchain->getExtent();

			m_renderer.render(
				cmdBuffer,
				targetHandle,
				targetView,
				resolvedExtent,
				frameIndex);
		}

	private:
		ImGuiRhiRenderer m_renderer;
	};
} // namespace demo
