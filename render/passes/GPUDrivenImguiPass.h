#pragma once

#include "../Pass.h"

namespace demo
{
	class RenderDevice;

	class GPUDrivenImguiPass : public RenderPassNode
	{
	public:
		explicit GPUDrivenImguiPass(RenderDevice* renderer);

		[[nodiscard]] const char* getName() const override { return "GPUDrivenImgui"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		RenderDevice* m_renderer{nullptr};
	};
} // namespace demo
