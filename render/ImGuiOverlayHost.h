#pragma once

#include "ScreenOverlay.h"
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
		          void* window, std::unique_ptr<ScreenOverlay> overlay)
		{
			m_renderer = std::move(overlay);
			if (!m_renderer) return;
			ScreenOverlay::InitInfo rendererInfo{
				.device = &device,
				.swapchainFormat = swapchainFormat,
				.frameCount = frameCount,
				.window = window,
			};
			m_renderer->init(rendererInfo);
		}

		void shutdown()
		{
			if (m_renderer) m_renderer->shutdown();
			m_renderer.reset();
		}

		[[nodiscard]] bool isInitialized() const
		{
			return m_renderer && m_renderer->isInitialized();
		}

		[[nodiscard]] ScreenOverlay* renderer() noexcept
		{
			return m_renderer.get();
		}

		[[nodiscard]] const ScreenOverlay* renderer() const noexcept
		{
			return m_renderer.get();
		}

		void beginFrame()
		{
			if (isInitialized())
			{
				m_renderer->newFrame();
			}
		}

		[[nodiscard]] ScreenOverlay::TextureID registerDebugTexture(rhi::TextureViewHandle view)
		{
			if (!isInitialized())
			{
				return 0u;
			}
			return m_renderer->registerTexture(view, rhi::ArgumentAccessIntent::readWrite);
		}

		void unregisterDebugTexture(ScreenOverlay::TextureID textureId)
		{
			if (textureId != 0u && isInitialized())
			{
				m_renderer->unregisterTexture(textureId);
			}
		}

		void renderToPresentation(rhi::CommandBuffer& cmdBuffer,
		                          const Presentation& presentation,
		                          rhi::Extent2D targetExtent,
		                          uint32_t frameIndex, ImDrawData* prepared = nullptr)
		{
			if (!isInitialized() || presentation.swapchain == nullptr)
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

			m_renderer->render(
				cmdBuffer,
				targetHandle,
				targetView,
				resolvedExtent,
				frameIndex, prepared);
		}

	private:
		std::unique_ptr<ScreenOverlay> m_renderer;
	};
} // namespace demo
