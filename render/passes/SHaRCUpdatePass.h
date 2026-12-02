#pragma once

#include "../Pass.h"

namespace demo
{
	class GPUDrivenRenderer;

	// SHaRC quarter-res deep-bounce training (feature 002 T026/T035).
	//
	// This runs as its own pass node rather than inside RTGITracePass so the pass profiler gives it
	// its own GPU timestamp pair: the two SHaRC dispatches are the only cost SC-006 clause 3 talks
	// about, and folding them into the trace pass made that number unmeasurable.
	class SHaRCUpdatePass final : public ComputePassNode
	{
	public:
		explicit SHaRCUpdatePass(GPUDrivenRenderer* renderer);

		[[nodiscard]] const char* getName() const override { return "SHaRCUpdatePass"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		GPUDrivenRenderer* m_renderer{nullptr};
	};
} // namespace demo
