#pragma once

#include "../Pass.h"
#include "../PassBindings.h"

namespace demo
{
	class GPUDrivenBloomPrefilterPass : public RenderPassNode
	{
	public:
		using Bindings = PostProcessPassBindings;

		GPUDrivenBloomPrefilterPass() = default;
		explicit GPUDrivenBloomPrefilterPass(Bindings bindings);
		void setBindings(Bindings bindings) { m_bindings = bindings; }
		void setTemporalView(PostProcessTemporalView temporal) { m_bindings.temporal = temporal; }

		[[nodiscard]] const char* getName() const override { return "GPUDrivenBloomPrefilter"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		Bindings m_bindings{};
	};
} // namespace demo
