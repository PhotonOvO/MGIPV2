#pragma once

#include "../Pass.h"
#include "../PassBindings.h"

#include <cstdint>
#include <functional>
#include <utility>

namespace demo
{
	class GPUDrivenShadowAtlasPass final : public RenderPassNode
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
			ShadowAtlasPassView view{};
			std::function<void(uint32_t)> setAllocatedTiles{};
		};

		GPUDrivenShadowAtlasPass() = default;
		explicit GPUDrivenShadowAtlasPass(Bindings bindings);
		void setBindings(Bindings bindings) { m_bindings = std::move(bindings); }
		void setView(ShadowAtlasPassView view) { m_bindings.view = view; }

		[[nodiscard]] const char* getName() const override { return "GPUDrivenShadowAtlas"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		Bindings m_bindings{};
	};
} // namespace demo
