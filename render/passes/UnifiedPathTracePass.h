#pragma once

#include "../Pass.h"

namespace demo
{
	class GPUDrivenRenderer;

	// Feature 002 T016: the reference path tracer. Runs only when the intro schedule is in Reference
	// mode, which bypasses the Step 0-8 table entirely - a realtime step never reaches this pass.
	//
	// It is deliberately thin. All of the decision-making (schedule, accumulator state, constant
	// packing) lives in the renderer and in the tested intro/ units; this node only declares the frame
	// dependency and forwards, so a schedule change cannot be smuggled in at the pass level.
	class UnifiedPathTracePass final : public ComputePassNode
	{
	public:
		explicit UnifiedPathTracePass(GPUDrivenRenderer* renderer);

		[[nodiscard]] const char* getName() const override { return "UnifiedPathTracePass"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		GPUDrivenRenderer* m_renderer{nullptr};
	};
} // namespace demo
