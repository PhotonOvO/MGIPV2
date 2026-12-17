#pragma once

#include "../Pass.h"
#include "../PassBindings.h"

namespace demo
{
	class GPUDrivenBloomDownsamplePass : public RenderPassNode
	{
	public:
		using Bindings = BloomDownsamplePassBindings;

		GPUDrivenBloomDownsamplePass() = default;
		explicit GPUDrivenBloomDownsamplePass(Bindings bindings);
		void setBindings(Bindings bindings) { m_bindings = bindings; }
		void setTemporalView(PostProcessTemporalView temporal) { m_bindings.temporal = temporal; }

		[[nodiscard]] const char* getName() const override { return "GPUDrivenBloomDownsample"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		Bindings m_bindings{};
	};
} // namespace demo
