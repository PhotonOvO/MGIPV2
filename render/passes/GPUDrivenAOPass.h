#pragma once

#include "../Pass.h"
#include "../PassBindings.h"

namespace demo
{
	class GPUDrivenAOPass final : public ComputePassNode
	{
	public:
		using Bindings = ScreenSpaceEffectView;

		GPUDrivenAOPass() = default;
		explicit GPUDrivenAOPass(Bindings bindings);
		void setBindings(Bindings bindings) { m_bindings = bindings; }

		[[nodiscard]] const char* getName() const override { return "GPUDrivenAOPass"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		[[nodiscard]] rhi::TextureHandle getAODenoisedImageHandle() const noexcept
		{
			return m_bindings.denoisedImage;
		}

		Bindings m_bindings{};
	};
} // namespace demo
