#pragma once

#include "../Pass.h"

namespace demo
{
	class RenderDevice;
	class SHaRCRenderer;

	// SHaRC temporal blend + stale eviction + accumulation clear (feature 002 T026/T035).
	// Separate pass node for the same reason as SHaRCUpdatePass: SC-006 clause 3 budgets
	// update + resolve GPU time, so each stage needs its own profiler timestamps.
	class SHaRCResolvePass final : public ComputePassNode
	{
	public:
		struct Bindings
		{
			SHaRCRenderer* sharcRenderer{nullptr};
			RenderDevice* renderDevice{nullptr};
			bool active{false};
			bool pairViewRequested{false};
		};

		SHaRCResolvePass() = default;
		explicit SHaRCResolvePass(Bindings bindings);
		void setBindings(Bindings bindings) { m_bindings = bindings; }

		[[nodiscard]] const char* getName() const override { return "SHaRCResolvePass"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		Bindings m_bindings{};
	};
} // namespace demo
