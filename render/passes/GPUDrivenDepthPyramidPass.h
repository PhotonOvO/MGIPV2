#pragma once

#include "../Pass.h"

namespace demo
{
	class GPUDrivenRenderer;
	class HiZDepthPyramid;

	class GPUDrivenDepthPyramidPass : public ComputePassNode
	{
	public:
		// A301: the pass generates the pyramid and publishes it into the culling bind group
		// itself. The pyramid handle is the only state it borrows from the renderer; the
		// culling table comes from the frame's visibility inputs.
		GPUDrivenDepthPyramidPass(GPUDrivenRenderer* renderer, HiZDepthPyramid* pyramid);

		[[nodiscard]] const char* getName() const override { return "GPUDrivenDepthPyramid"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		GPUDrivenRenderer* m_renderer{nullptr};
		HiZDepthPyramid* m_pyramid{nullptr};
	};
} // namespace demo
