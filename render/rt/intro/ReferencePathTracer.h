#pragma once

// Progressive reference accumulator for `Mode = Reference` (feature 002, task T015).
//
// Contract: specs/002-rtxpt-hybrid-pipeline/contracts/intro-frame-schedule.md (C-FS-2)
// Entity: data-model.md ReferenceAccumulatorState
//
// Mirrors the accumulating reference path tracer in Rtxpt/IntroSample/IntroPathTracer.hlsl: it runs on
// the exact same scene, materials and grouped light list as RealTime mode, so comparing the two needs
// no external renderer, no unit conversion and no tone-mapping assumptions - the three things that
// invalidated every earlier comparison in this project.
//
// This header owns the accumulation state machine only (pure CPU, unit testable). The GPU dispatch
// and the pipeline are the renderer's job.

#include <cstdint>

namespace demo
{
	struct ReferenceAccumulatorState
	{
		// Running mean of linear radiance. rgba32Sfloat on the GPU; 16-bit half is not enough to hold
		// a converged mean without quantising the low end.
		uint32_t accumulatedSamples{0u};
		// 0 = accumulate for as long as the camera is still.
		uint32_t targetSamples{256u};
		// Bounce budget of the reference path tracer. Deeper than the real-time steps on purpose.
		uint32_t maxBounces{8u};
		uint32_t maxDiffuseBounces{8u};
		// Firefly clamp. MUST be 0 while a furnace check runs, otherwise the analytic identity is
		// biased by the clamp rather than measured.
		float fireflyClampThreshold{0.0f};
		uint64_t lastRevisionHash{0u};
		// Set when accumulation restarted this frame, so the GPU pass can overwrite instead of blend.
		bool restartedThisFrame{true};

		[[nodiscard]] bool converged() const
		{
			return targetSamples != 0u && accumulatedSamples >= targetSamples;
		}

		[[nodiscard]] float blendWeight() const
		{
			// Running mean: 1/(n+1) for the incoming sample.
			return accumulatedSamples == 0u || restartedThisFrame
				? 1.0f
				: 1.0f / (static_cast<float>(accumulatedSamples) + 1.0f);
		}
	};

	// Advances the accumulator for one frame.
	//   revisionHash  - hybrid frame schedule revision (camera, TLAS, light layout, config)
	//   furnaceActive - forces the firefly clamp off so analytic identities stay exact
	// Returns true when the frame should be dispatched at all (false once converged).
	[[nodiscard]] bool introAdvanceReference(ReferenceAccumulatorState& state, uint64_t revisionHash,
	                                         bool furnaceActive);
} // namespace demo
