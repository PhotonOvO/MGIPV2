#pragma once

// Constant-block packing for `intro_reference_pt.slang` (feature 002, T016 runtime prerequisite).
//
// The struct MUST match `IntroReferenceConstants` in shaders/intro/intro_reference_pt.slang field for
// field and in order; the contract test asserts the size so a drift is caught without a GPU.
//
// Why this is a separate, device-free function: the CBV is the only channel through which camera,
// sun, path budget and accumulator state reach the kernel. Packing it by hand at the call site is how
// the previous pipeline ended up with a sun that disagreed with the reference renderer - the fields
// were assembled in three places. One pure function, one test.

#include "ReferencePathTracer.h"

#include <cstdint>
#include <cmath>

namespace demo
{
	struct IntroReferenceConstants
	{
		float cameraPosition[4]{};
		float cameraForward[4]{};   // xyz forward, w tanHalfFovY
		float cameraRight[4]{};     // xyz right, w aspect
		float sunDirection[4]{};    // xyz to-light, w intensity
		float sunColor[4]{};        // rgb
		float params0[4]{};         // x resolvedSamples, y maxBounces, z maxDiffuseBounces, w restarted
		float params1[4]{};         // x fireflyThreshold, y sunAngularRadius, z lightCount, w envIntensity
		float extentAndInv[4]{};    // xy extent, zw 1/extent
	};

	// Inputs the renderer already has; nothing here is invented.
	struct IntroReferenceInputs
	{
		float cameraPosition[3]{};
		float cameraForward[3]{};
		float cameraRight[3]{};
		float verticalFovRadians{0.7853982f};
		float aspect{1.0f};
		float sunToLight[3]{};      // normalized direction toward the sun
		float sunIntensity{0.0f};
		float sunColor[3]{};
		float environmentIntensity{1.0f};
		uint32_t lightCount{0u};
		uint32_t width{0u};
		uint32_t height{0u};
	};

	// Fills the constant block. Returns false (and leaves the block zeroed) for inputs the kernel
	// cannot use - zero extent, zero aspect, or a non-finite camera position - rather than dispatching
	// a pass that would trace garbage rays.
	[[nodiscard]] bool introFillReferenceConstants(const IntroReferenceInputs& in,
	                                               const ReferenceAccumulatorState& state,
	                                               IntroReferenceConstants& out);
} // namespace demo
