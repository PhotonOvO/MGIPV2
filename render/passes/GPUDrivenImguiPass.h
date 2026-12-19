#pragma once

#include "../Pass.h"
#include "../RenderTypes.h"

#include <functional>

namespace demo
{
	class ImGuiOverlayHost;
	struct Presentation;

	struct OverlayCallbacks
	{
		std::function<shaderio::GPUCullStats()> getGPUCullingStats;
		std::function<RuntimeProfileSnapshot()> getRuntimeProfileSnapshot;
	};

	class GPUDrivenImguiPass : public RenderPassNode
	{
	public:
		using OverlayCallbacks = demo::OverlayCallbacks;
		GPUDrivenImguiPass(ImGuiOverlayHost* imguiHost,
		                   const Presentation* presentation,
		                   std::function<rhi::Extent2D()> displayExtentProvider,
		                   OverlayCallbacks overlayCallbacks = {});

		[[nodiscard]] const char* getName() const override { return "GPUDrivenImgui"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void prepareUi(const RenderParams& params) const;
		void execute(const PassContext& context) const override;

	private:
		ImGuiOverlayHost* m_imguiHost{nullptr};
		const Presentation* m_presentation{nullptr};
		std::function<rhi::Extent2D()> m_displayExtentProvider{};
		OverlayCallbacks m_overlayCallbacks{};
	};
} // namespace demo
