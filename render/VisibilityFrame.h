#pragma once

// A301 / A314: explicit frame inputs for the Visibility module.
//
// The culling pass used to read its pipeline, argument table, per-frame buffers,
// staging targets and object counts back off `GPUDrivenRenderer` (13 call sites),
// which is why visibility could not be owned by a module. This struct is the
// module's explicit per-frame input for the slice that moves the *consumer* side
// first; the resource ownership transfer (A317) follows in the same module.
//
// Contract:
//   * POD, no ownership. Handles belong to the visibility (culling) resources and
//     stay valid until the publishing frame's SubmissionToken completes.
//   * Per-frame ring values: the publisher fills it for the frame index that is
//     about to be recorded, after the scene view has been refreshed.
//   * No renderer pointer, no accessors, no feature flags. Algorithm scheduling
//     stays in the schedules (`FeatureSchedule` / `IntroFrameSchedule`).
//   * `previousResultCount` is CPU metadata from the readback of the *same* slot's
//     previous submission; it is therefore only valid after that slot has retired.

#include "../common/Handles.h"
#include "../rhi/RHITypes.h"
#include "../rhi/RHIHandles.h"

#include <cstdint>

namespace demo
{
	struct VisibilityFrameData
	{
		// Session-lifetime pipeline owned by the visibility resources today.
		PipelineHandle cullingPipeline{};

		// Per-frame (frame ring) bindings.
		rhi::ArgumentTableHandle cullingArgumentTable{};
		rhi::BufferHandle indirectBuffer{};
		rhi::BufferHandle drawCountBuffer{};

		// Readback pair for the culling stats/draw counts, plus the compacted
		// visible-object result list used by the overlay and diagnostics.
		rhi::BufferHandle statsBuffer{};
		rhi::BufferHandle statsStaging{};
		rhi::BufferHandle resultBuffer{};
		rhi::BufferHandle resultStaging{};
		rhi::BufferHandle drawCountStaging{};

		// RHI mirrors of the indirect/count buffers: the render-encoder binding path uses
		// these, while the native handles above are what the dispatch writes.
		rhi::BufferHandle indirectBufferRHI{};
		rhi::BufferHandle drawCountBufferRHI{};

		// Shader-visible address of the compacted result list (overlay/diagnostics).
		// The culling *input* object buffer address is scene state and travels in
		// RenderParams::visibilityInputs instead of being duplicated here.
		rhi::GpuPtr resultBufferAddress{};

		// Draw debug visualization pipeline (only valid when the overlay is enabled).
		PipelineHandle debugPipeline{};

		// Size of one indirect command record for this backend. Draw-command offsets are
		// computed from it. Passes read this copy; RenderParams::visibilityInputs carries the
		// scene-side copy for algorithms that build the commands, and the publisher fills both
		// from the same backend query in the same frame.
		uint32_t indirectCommandStride{0};

		// Object count registered for this slot by the scene upload (may be smaller than
		// `objectCount` below while the ring is still catching up).
		uint32_t cullingObjectCount{0};

		// Objects the visibility stream is allowed to touch this frame. It is the
		// minimum of the scene object count and the authoritative mesh/overlay
		// counts, so a culling dispatch can never index past the bound buffers.
		uint32_t objectCount{0};
		// Size of the compacted visible list that the previous submission of this
		// slot wrote (0 when the readback has not been consumed yet).
		uint32_t previousResultCount{0};
	};
} // namespace demo
