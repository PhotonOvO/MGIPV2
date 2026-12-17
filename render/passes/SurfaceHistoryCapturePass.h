#pragma once

#include "../Pass.h"

namespace demo
{
	class TemporalSurfaceHistory;

	// Captures current-frame full-res SceneDepth + GBuffer1 octahedral normal
	// into TemporalSurfaceHistory for NEXT frame's spatiotemporal denoisers.
	class SurfaceHistoryCapturePass final : public ComputePassNode
	{
	public:
		explicit SurfaceHistoryCapturePass(TemporalSurfaceHistory* surfaceHistory);

		[[nodiscard]] const char* getName() const override { return "SurfaceHistoryCapturePass"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		TemporalSurfaceHistory* m_surfaceHistory{nullptr};
	};
} // namespace demo
