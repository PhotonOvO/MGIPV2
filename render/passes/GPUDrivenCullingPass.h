#pragma once

#include "../Pass.h"

namespace demo
{
	// A313: no GPUDrivenRenderer pointer. Every input this pass needs is an explicit
	// frame input (VisibilityFrameData through setFrameInputs) or the pass parameters.
	class GPUDrivenCullingPass : public ComputePassNode
	{
	private:
		const VisibilityFrameData* m_visibility{};
	public:
		void setFrameInputs(const VisibilityFrameData* visibility) noexcept
		{
			m_visibility = visibility;
		}

	public:
		GPUDrivenCullingPass() = default;

		[[nodiscard]] const char* getName() const override { return "GPUDrivenCulling"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		[[nodiscard]] bool shouldRecord(const PassContext& context) const override;
		void execute(const PassContext& context) const override;
	};
} // namespace demo
