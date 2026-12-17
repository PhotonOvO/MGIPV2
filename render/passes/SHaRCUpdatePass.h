#pragma once

#include "../Pass.h"
#include "../PassBindings.h"

#include <functional>
#include <utility>

namespace demo
{
	// SHaRC quarter-res deep-bounce training (feature 002 T026/T035).
	//
	// This runs as its own pass node rather than inside RTGITracePass so the pass profiler gives it
	// its own GPU timestamp pair: the two SHaRC dispatches are the only cost SC-006 clause 3 talks
	// about, and folding them into the trace pass made that number unmeasurable.
	class SHaRCUpdatePass final : public ComputePassNode
	{
	public:
		struct Bindings
		{
			SHaRCUpdateView view{};
			// Frame-owner callback for the lazily created furnace environment view.
			std::function<rhi::TextureViewHandle()> furnaceEnvironmentView{};
		};

		SHaRCUpdatePass() = default;
		explicit SHaRCUpdatePass(Bindings bindings);
		void setBindings(Bindings bindings) { m_bindings = std::move(bindings); }
		void setView(SHaRCUpdateView view) { m_bindings.view = view; }

		[[nodiscard]] const char* getName() const override { return "SHaRCUpdatePass"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		Bindings m_bindings{};
	};
} // namespace demo
