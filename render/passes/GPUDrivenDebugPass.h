#pragma once

#include "../Pass.h"
#include "../ShaderInterop.h"

#include <span>

namespace demo
{
	class GPUDrivenDebugPass : public RenderPassNode
	{
	private:
		const VisibilityFrameData* m_visibility{};
	public:
		void setFrameInputs(const VisibilityFrameData* visibility) noexcept
		{
			m_visibility = visibility;
		}

	public:
		struct Bindings
		{
			PipelineHandle debugPipeline{};
			// Non-owning slice of per-frame debug line vertices. Callers backed by a
			// resizable container must refresh bindings after building debug lines for
			// the frame and clear bindings before container destruction/reset.
			std::span<const shaderio::DebugLineVertex> debugLineVertices{};
		};

		GPUDrivenDebugPass() = default;
		explicit GPUDrivenDebugPass(Bindings bindings);
		void setBindings(Bindings bindings) { m_bindings = bindings; }

		[[nodiscard]] const char* getName() const override { return "GPUDrivenDebug"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		// Relocated debug-overlay recording. Currently not invoked from execute()
		// (the pass is disabled), matching the prior commented-out call site.
		void renderDebugOverlay(const PassContext& context) const;

		Bindings m_bindings{};
	};
} // namespace demo
