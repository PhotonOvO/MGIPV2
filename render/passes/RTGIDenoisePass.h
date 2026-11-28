#pragma once

#include "../Pass.h"

namespace demo
{
	class GPUDrivenRenderer;

	// Batch-6 RTGI denoise (T4.1/T4.2/T4.3): temporal accumulation + a-trous spatial
	// filter write the full-res *Resolved targets the lighting pass samples. Runs
	// after RTGITracePass for both the diffuse and reflection raw targets. Also
	// snapshots the current depth into prev-depth for the next frame's reprojection.
	class RTGIDenoisePass final : public ComputePassNode
	{
	public:
		explicit RTGIDenoisePass(GPUDrivenRenderer* renderer);

		[[nodiscard]] const char* getName() const override { return "RTGIDenoisePass"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		void denoiseTarget(const PassContext& context, rhi::TextureViewHandle rawView,
		                   rhi::TextureViewHandle historyRead, rhi::TextureViewHandle historyWrite,
		                   rhi::TextureViewHandle resolvedView, rhi::TextureHandle rawImage,
		                   rhi::TextureHandle historyWriteImage, rhi::TextureHandle resolvedImage) const;
		GPUDrivenRenderer* m_renderer{nullptr};
	};
} // namespace demo