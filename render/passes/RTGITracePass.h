#pragma once

#include "../Pass.h"

namespace demo
{
	class GPUDrivenRenderer;

	// Pure ray-traced GI trace: dispatches the inline-RayQuery kernel against the
	// scene TLAS and writes the screen-space irradiance target consumed by the
	// deferred lighting pass. Split out of GPUDrivenLightPass (T1.1) so the trace
	// runs as its own compute pass before AO/SSR/lighting.
	class RTGITracePass final : public ComputePassNode
	{
	public:
		explicit RTGITracePass(GPUDrivenRenderer* renderer);

		[[nodiscard]] const char* getName() const override { return "RTGITracePass"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		GPUDrivenRenderer* m_renderer{nullptr};
	};
} // namespace demo