#pragma once

#include "../Pass.h"

namespace demo
{
	namespace rhi
	{
		class Device;
	}

	class GPUDrivenVelocityPass final : public RenderPassNode
	{
	public:
		struct Bindings
		{
			rhi::Device* device{nullptr};
			PipelineHandle velocityPipeline{};
		};

		GPUDrivenVelocityPass() = default;
		explicit GPUDrivenVelocityPass(Bindings bindings);
		void setBindings(Bindings bindings) { m_bindings = bindings; }

		[[nodiscard]] const char* getName() const override { return "GPUDrivenVelocityPass"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		[[nodiscard]] bool shouldRecord(const PassContext& context) const override;
		void execute(const PassContext& context) const override;

	private:
		Bindings m_bindings{};
		mutable rhi::BufferHandle m_velBuf{};
		mutable uint64_t m_velPendingFrame{0};
		mutable bool m_velDone{false};
		void maybeReadbackVelocity(const PassContext& context, rhi::TextureHandle velTex, rhi::Extent2D ext) const;
	};
} // namespace demo
