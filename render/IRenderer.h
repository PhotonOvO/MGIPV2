#pragma once

#include "../rhi/RHITypes.h"
#include "RendererSettings.h"
#include "ScreenOverlay.h"

namespace demo
{
	namespace rhi { class Surface; }
	struct RenderParams;

	struct RenderInput
	{
		// Borrowed for the duration of record(). Null skips the frame.
		const RenderParams* params{nullptr};
		// Optional full settings update on the recording thread, before frame preparation.
		const RendererSettings* settings{nullptr};
	};

	struct RenderOutput
	{
		// Submission does not imply GPU completion or successful presentation.
		bool recorded{false};
		const char* diagnostic{""};
		bool usedRasterFallback{};
	};

	class IRenderer
	{
	public:
		virtual ~IRenderer() = default;
		IRenderer(const IRenderer&) = delete;
		IRenderer& operator=(const IRenderer&) = delete;

		// The caller keeps the window and surface alive through shutdown().
		[[nodiscard]] virtual bool initialize(void* window, rhi::Surface& surface, bool vSync, std::unique_ptr<ScreenOverlay> overlay = {}) = 0;
		[[nodiscard]] virtual bool initializeHeadless(rhi::Extent2D size, rhi::TextureFormat format) = 0;
		virtual void shutdown() = 0;
		[[nodiscard]] virtual const RendererSupport& support() const noexcept = 0;
		virtual void resize(rhi::Extent2D size) = 0;

		// Overwrite output on every call. Set recorded only for a submitted frame.
		virtual void record(const RenderInput& input, RenderOutput& output) = 0;

	protected:
		IRenderer() = default;
	};
} // namespace demo
