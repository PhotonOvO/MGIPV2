#pragma once

#include "../CSMShadowCache.h"
#include "../Pass.h"
#include "../PassBindings.h"

#include <array>

namespace demo
{
	class GPUDrivenCSMShadowPass final : public RenderPassNode
	{
	private:
		const VisibilityFrameData* m_visibility{};
		const FeatureSchedule* m_rtSchedule{};
	public:
		void setFrameInputs(const VisibilityFrameData* visibility, const FeatureSchedule* rtSchedule) noexcept
		{
			m_visibility = visibility;
			m_rtSchedule = rtSchedule;
		}

	public:
		using Bindings = CSMShadowPassView;

		GPUDrivenCSMShadowPass() = default;
		explicit GPUDrivenCSMShadowPass(Bindings bindings);
		void setBindings(Bindings bindings) { m_bindings = bindings; }

		[[nodiscard]] const char* getName() const override { return "GPUDrivenCSMShadow"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		Bindings m_bindings{};
		mutable CSMShadowCache m_cache{};
		mutable CSMShadowCacheIdentity m_commandWarmupIdentity{};
		mutable std::array<uint8_t, 64> m_commandWarmupPassCounts{};
	};
} // namespace demo
