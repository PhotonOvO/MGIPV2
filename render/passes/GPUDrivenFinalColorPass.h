#pragma once

#include "../Pass.h"
#include "../PassBindings.h"

namespace demo
{
	class GPUDrivenFinalColorPass : public RenderPassNode
	{
	private:
		const IntroFrameSchedule* m_introSchedule{};
	public:
		void setFrameInputs(const IntroFrameSchedule* introSchedule) noexcept
		{
			m_introSchedule = introSchedule;
		}

	public:
		using Bindings = PostProcessPassBindings;

		GPUDrivenFinalColorPass() = default;
		explicit GPUDrivenFinalColorPass(Bindings bindings);
		void setBindings(Bindings bindings) { m_bindings = bindings; }
		void setTemporalView(PostProcessTemporalView temporal) { m_bindings.temporal = temporal; }

		[[nodiscard]] const char* getName() const override { return "GPUDrivenFinalColor"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		Bindings m_bindings{};
	};
} // namespace demo
