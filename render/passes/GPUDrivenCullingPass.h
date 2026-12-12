#pragma once

#include "../Pass.h"

namespace demo
{
	// A313: no GPUDrivenRenderer pointer. Every input this pass needs is an explicit
	// frame input (VisibilityFrameData through PassContext) or the pass parameters.
	class GPUDrivenCullingPass : public ComputePassNode
	{
	public:
		GPUDrivenCullingPass() = default;

		[[nodiscard]] const char* getName() const override { return "GPUDrivenCulling"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;
	};
} // namespace demo
