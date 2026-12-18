#pragma once

#include "../rhi/RHITypes.h"

namespace demo
{
	namespace rhi { class Surface; }
	struct RenderParams;

	struct RenderInput
	{
		// Borrowed for the duration of record(). Null skips the frame.
		const RenderParams* params{nullptr};
	};

	struct RenderOutput
	{
		// Submission does not imply GPU completion or successful presentation.
		bool recorded{false};
	};

	class IRenderer
	{
	public:
		virtual ~IRenderer() = default;
		IRenderer(const IRenderer&) = delete;
		IRenderer& operator=(const IRenderer&) = delete;

		// The caller keeps the window and surface alive through shutdown().
		[[nodiscard]] virtual bool initialize(void* window, rhi::Surface& surface, bool vSync) = 0;
		virtual void shutdown() = 0;
		virtual void resize(rhi::Extent2D size) = 0;

		// Overwrite output on every call. Set recorded only for a submitted frame.
		virtual void record(const RenderInput& input, RenderOutput& output) = 0;

	protected:
		IRenderer() = default;
	};
} // namespace demo
