#pragma once

// A314 / A316 / A319: explicit per-frame pass inputs.
//
// Passes currently reach back into GPUDrivenRenderer for their binding
// environment (`getCameraArgumentTable`, `getDrawArgumentTable`, extents,
// temporal frame counter, ...). That reverse dependency is what keeps a pass
// from being moved into its own module. This struct is the narrow, explicit
// replacement: one POD snapshot per frame, filled once by the frame owner and
// exposed to passes through PassContext.
//
// Contract:
//   * No ownership and no lifetime: every handle stays valid until the frame's
//     SubmissionToken completes, because the frame owner (GPUDrivenRenderer /
//     RenderDevice) retires the underlying tables.
//   * No renderer include, no accessors, no per-feature getters. Only the
//     binding environment that several passes legitimately share. Feature data
//     (schedules, histories, algorithm resources) stays with its module.
//   * Handles are the *frame-local* binding for `frameIndex`; a pass must not
//     cache them across frames.

#include "../rhi/RHIHandles.h"
#include "../rhi/RHITypes.h"

#include <cstdint>

namespace demo
{
	// Fullscreen color/depth render target pair (sceneColorHdr + sceneDepth)
	// consumed by screen-space passes that composite over scene HDR with depth
	// testing (skybox, DDGI probe visualization).
	struct ScreenPassTargets
	{
		rhi::TextureViewHandle colorView{};
		rhi::TextureViewHandle depthView{};
		rhi::TextureAspect depthAspect{rhi::TextureAspect::depth};
		rhi::Extent2D extent{};
		bool valid{false};
	};

	struct PassBindings
	{
		// Bindless tables a pass binds before its draws/dispatches.
		rhi::ArgumentTableHandle cameraArgumentTable{};
		rhi::ArgumentTableHandle drawArgumentTable{};
		// Global material table (not per-frame: materials are mutated in place
		// behind a versioned upload, so the handle is stable for the session).
		rhi::ArgumentTableHandle materialArgumentTable{};
		rhi::ArgumentTableHandle lightingSceneArgumentTable{};
		// Lighting input table whose attachment-era slots (scene colour, velocity,
		// history) are read-only substitutes so fullscreen passes that write those
		// targets can legally bind LSetTextures.
		rhi::ArgumentTableHandle lightingOpaqueInputArgumentTable{};

		// Render (offscreen scene) extent and display (swapchain / export)
		// extent for this frame. They differ whenever upscaling is active.
		rhi::Extent2D sceneExtent{};
		rhi::Extent2D displayExtent{};

		// Current frame's fullscreen sceneColorHdr + sceneDepth target handles.
		ScreenPassTargets screenColorDepthTargets{};

		// Monotonic frame serial, never the frames-in-flight ring index. Per-frame
		// decorrelation keys (TAA jitter, ray seeds) must use this value.
		uint64_t temporalFrameCounter{0};
	};
} // namespace demo
