#pragma once

#include "../Pass.h"

namespace demo
{
	class GPUDrivenRenderer;

	// Batch-6 RTGI denoise (T4.1/T4.2/T4.3): temporal accumulation + a-trous spatial
	// filter write the full-res *Resolved targets the lighting pass samples. Runs
	// after RTGITracePass for both the diffuse and reflection raw targets. Also
	// snapshots the current depth into prev-depth for the next frame's reprojection.
	class RTGIDenoisePass final : public ComputePassNode
	{
	public:
		explicit RTGIDenoisePass(GPUDrivenRenderer* renderer);

		[[nodiscard]] const char* getName() const override { return "RTGIDenoisePass"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		GPUDrivenRenderer* m_renderer{nullptr};
		// Mutable because execute() is const: this is the only state the pass keeps.
		mutable uint64_t m_previousLightKey{0u};
	};
} // namespace demo