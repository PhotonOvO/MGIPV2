#pragma once

#include "../Pass.h"

#include <functional>

namespace demo
{
	struct Presentation;

	class GPUDrivenPresentPass : public RenderPassNode
	{
	public:
		struct Bindings
		{
			const Presentation* presentation{nullptr};
			std::function<rhi::Extent2D()> getSwapchainExtent{};
			std::function<rhi::TextureHandle()> getSourceTexture{};
		};

		explicit GPUDrivenPresentPass(Bindings bindings);

		[[nodiscard]] const char* getName() const override { return "GPUDrivenPresent"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		Bindings m_bindings{};
	};
} // namespace demo
