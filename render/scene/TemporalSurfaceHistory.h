#pragma once

#include "../../rhi/RHICommandBuffer.h"
#include "../../rhi/RHIDevice.h"
#include "../../rhi/RHIHandles.h"
#include "../../rhi/RHITypes.h"

#include <cstdint>
#include <functional>
#include <vector>

namespace demo
{
	// Owns full-resolution previous-frame surface history (PrevDepth + PrevNormal)
	// shared across all RT and screen-space spatiotemporal denoisers.
	class TemporalSurfaceHistory
	{
	public:
		TemporalSurfaceHistory() = default;
		~TemporalSurfaceHistory() = default;

		TemporalSurfaceHistory(const TemporalSurfaceHistory&) = delete;
		TemporalSurfaceHistory& operator=(const TemporalSurfaceHistory&) = delete;

		void init(rhi::Device& device, uint32_t frameCount);
		void shutdown();

		void resize(rhi::Extent2D extent,
		            const std::function<void(std::function<void(rhi::CommandBuffer&)>)>& executeUpload);
		void invalidate() noexcept { m_valid = false; m_recorded = false; }
		void abandonCapture() noexcept { m_recorded = false; }
		void commitCapture() noexcept { m_valid = m_recorded; m_recorded = false; }

		void updateDescriptors(uint32_t frameIndex,
		                       rhi::TextureViewHandle currDepthView,
		                       rhi::TextureViewHandle currGBuffer1View);

		void encodeCapture(rhi::CommandBuffer& cmd,
		                   uint32_t frameIndex,
		                   rhi::Extent2D extent);

		[[nodiscard]] bool isReady() const noexcept
		{
			return !m_prevDepthImage.isNull() && !m_prevDepthView.isNull()
				&& !m_prevNormalImage.isNull() && !m_prevNormalView.isNull()
				&& !m_capturePipeline.isNull();
		}
		[[nodiscard]] bool isValid() const noexcept { return m_valid && isReady(); }
		[[nodiscard]] rhi::Extent2D getExtent() const noexcept { return m_extent; }
		[[nodiscard]] rhi::TextureHandle getPrevDepthImage() const noexcept { return m_prevDepthImage; }
		[[nodiscard]] rhi::TextureViewHandle getPrevDepthView() const noexcept { return m_prevDepthView; }
		[[nodiscard]] rhi::TextureHandle getPrevNormalImage() const noexcept { return m_prevNormalImage; }
		[[nodiscard]] rhi::TextureViewHandle getPrevNormalView() const noexcept { return m_prevNormalView; }

	private:
		void destroyTargets();

		rhi::Device* m_device{nullptr};
		rhi::Extent2D m_extent{};
		rhi::TextureHandle m_prevDepthImage{};
		rhi::TextureViewHandle m_prevDepthView{};
		rhi::TextureHandle m_prevNormalImage{};
		rhi::TextureViewHandle m_prevNormalView{};
		rhi::ArgumentLayoutHandle m_captureLayout{};
		std::vector<rhi::ArgumentTableHandle> m_captureTables;
		rhi::PipelineHandle m_capturePipeline{};
		rhi::ShaderLibraryHandle m_captureShaderLibrary{};
		bool m_valid{false};
		bool m_recorded{false};
	};
} // namespace demo
