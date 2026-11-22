#pragma once

#include "../Pass.h"

namespace demo
{
	class GPUDrivenRenderer;

	class GPUDrivenVelocityPass final : public RenderPassNode
	{
	public:
		explicit GPUDrivenVelocityPass(GPUDrivenRenderer* renderer);

		[[nodiscard]] const char* getName() const override { return "GPUDrivenVelocityPass"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		GPUDrivenRenderer* m_renderer{nullptr};
		mutable rhi::BufferHandle m_velBuf{};
		mutable uint64_t m_velPendingFrame{0};
		mutable bool m_velDone{false};
		void maybeReadbackVelocity(const PassContext& context, rhi::TextureHandle velTex, rhi::Extent2D ext) const;
	};
} // namespace demo
