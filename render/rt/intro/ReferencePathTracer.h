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
	// Samples the reference kernel gathers per dispatch before merging into the running mean.
	//
	// The accumulator target is rgba16Sfloat (the RHI has no 32-bit float render/attachment target), and a
	// per-sample running mean cannot survive it: `mean += (sample - mean) / (n + 1)` falls below the ulp of
	// the stored mean once n reaches a few thousand, so the accumulator silently stops updating and the
	// "reference" drifts. Measured on the Sponza view: mean luminance read 0.0305 / 0.0271 / 0.0247 /
	// 0.0205 at 256 / 1024 / 2048 / 4096 spp -- i.e. the 4096-spp image was *further* from the truth than
	// the 256-spp one, not closer.
	//
	// Gathering N samples per dispatch keeps the merge weight at N/(n+N), N times larger than 1/(n+1), so
	// the update stays representable ~N times longer (N = 32 here: safe past 100k samples) for the same
	// total work.
	inline constexpr uint32_t kReferenceSamplesPerDispatch = 32u;

	struct ReferenceAccumulatorState
	{
		// Running mean of linear radiance (see kReferenceSamplesPerDispatch for the precision constraint).
		uint32_t accumulatedSamples{0u};
		// Samples merged per dispatch. Defaults to kReferenceSamplesPerDispatch so the rgba16F mean stays
		// representable; the furnace overrides it to 1 because its analytic identity (E must be exactly PI)
		// is a per-sample property, not a per-block average of noisy samples.
		uint32_t samplesPerDispatch{kReferenceSamplesPerDispatch};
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
			// Merge weight of one dispatch-sized block into the running mean: N / (n + N).
			// Weight the kernel used for the dispatch just advanced: N/((n-N)+N) = N/n, i.e. 1.0 on the
			// first block of a run. Mirrors what `CS_ReferencePathTrace` computes from params0.x.
			const float block = static_cast<float>(samplesPerDispatch != 0u ? samplesPerDispatch : 1u);
			if (accumulatedSamples == 0u || restartedThisFrame)
			{
				return 1.0f;
			}
			return block / static_cast<float>(accumulatedSamples);
		}
	};

	// Advances the accumulator for one frame.
	//   revisionHash  - hybrid frame schedule revision (camera, TLAS, light layout, config)
	//   furnaceActive - forces the firefly clamp off so analytic identities stay exact
	// Returns true when the frame should be dispatched at all (false once converged).
	[[nodiscard]] bool introAdvanceReference(ReferenceAccumulatorState& state, uint64_t revisionHash,
	                                         bool furnaceActive);
} // namespace demo
