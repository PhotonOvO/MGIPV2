#pragma once

#include "../Pass.h"
#include "../PassBindings.h"

#include <functional>
#include <utility>

namespace demo
{
	class GPUDrivenSSRPass final : public ComputePassNode
	{
	private:
		const FeatureSchedule* m_rtSchedule{};
	public:
		void setFrameInputs(const FeatureSchedule* rtSchedule) noexcept
		{
			m_rtSchedule = rtSchedule;
		}

	public:
		struct Bindings
		{
			ScreenSpaceEffectView effect{};
			// Optional lazy per-frame-slot trace table provider keyed by the
			// active camera UBO slice. Used when effect.traceArgumentTable is null.
			std::function<rhi::ArgumentTableHandle(rhi::BufferHandle, uint32_t)> acquireTraceArgumentTable{};
		};

		GPUDrivenSSRPass() = default;
		explicit GPUDrivenSSRPass(Bindings bindings);
		void setBindings(Bindings bindings) { m_bindings = std::move(bindings); }
		void setEffectView(ScreenSpaceEffectView effect) { m_bindings.effect = effect; }

		[[nodiscard]] const char* getName() const override { return "GPUDrivenSSRPass"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		[[nodiscard]] rhi::TextureHandle getSSRDenoisedImageHandle() const noexcept
		{
			return m_bindings.effect.denoisedImage;
		}

		Bindings m_bindings{};
	};
} // namespace demo
