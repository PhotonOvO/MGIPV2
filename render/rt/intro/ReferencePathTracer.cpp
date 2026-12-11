#include "ReferencePathTracer.h"

#include <algorithm>

namespace demo
{
	bool introAdvanceReference(ReferenceAccumulatorState& state, uint64_t revisionHash,
	                           bool furnaceActive)
	{
		// The furnace must measure the estimator, not a clamp.
		state.fireflyClampThreshold = furnaceActive ? 0.0f : state.fireflyClampThreshold;

		// Any camera / scene / light / config change invalidates every accumulated sample: keeping
		// them would blend radiance from two different views into one number.
		const bool revisionChanged = revisionHash != state.lastRevisionHash;
		if (revisionChanged || state.restartedThisFrame)
		{
			state.accumulatedSamples = 0u;
			state.lastRevisionHash = revisionHash;
		}

		if (state.converged())
		{
			state.restartedThisFrame = false;
			return false;
		}

		// One dispatch gathers kReferenceSamplesPerDispatch samples (see the header for why the
		// accumulator cannot take them one at a time).
		state.accumulatedSamples += (state.samplesPerDispatch != 0u ? state.samplesPerDispatch : 1u);
		state.restartedThisFrame = false;
		return true;
	}
} // namespace demo
