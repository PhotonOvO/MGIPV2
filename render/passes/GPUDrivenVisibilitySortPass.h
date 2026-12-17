#pragma once

#include "../Pass.h"
#include "../PassBindings.h"

namespace demo
{
	// Records the bitonic visibility-sort compute dispatches for the current frame.
	// Shared by GPUDrivenVisibilitySortPass so the recording logic lives in the
	// pass layer without depending on GPUDrivenRenderer.
	void recordVisibilitySort(const PassContext& context, const VisibilitySortDispatch& sort);

	class GPUDrivenVisibilitySortPass : public ComputePassNode
	{
	public:
		using Bindings = VisibilitySortDispatch;

		GPUDrivenVisibilitySortPass() = default;
		explicit GPUDrivenVisibilitySortPass(Bindings bindings);
		void setBindings(Bindings bindings) { m_bindings = bindings; }

		[[nodiscard]] const char* getName() const override { return "GPUDrivenVisibilitySortPass"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		Bindings m_bindings{};
	};
} // namespace demo
