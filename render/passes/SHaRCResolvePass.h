#pragma once

#include "../Pass.h"

namespace demo
{
	class GPUDrivenRenderer;

	// SHaRC temporal blend + stale eviction + accumulation clear (feature 002 T026/T035).
	// Separate pass node for the same reason as SHaRCUpdatePass: SC-006 clause 3 budgets
	// update + resolve GPU time, so each stage needs its own profiler timestamps.
	class SHaRCResolvePass final : public ComputePassNode
	{
	public:
		explicit SHaRCResolvePass(GPUDrivenRenderer* renderer);

		[[nodiscard]] const char* getName() const override { return "SHaRCResolvePass"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		GPUDrivenRenderer* m_renderer{nullptr};
	};
} // namespace demo
