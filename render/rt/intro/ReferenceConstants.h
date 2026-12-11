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
		float params1[4]{};         // x fireflyThreshold, y samplesPerDispatch, z lightCount, w envIntensity
		float extentAndInv[4]{};    // xy extent, zw 1/extent
		// Local analytic lights (T008/FR-003). The reference tracer samples the same point/spot light
		// buffers the real-time kernels do, so a multi-light scene compares like for like.
		float params2[4]{};         // x pointLightCount, y spotLightCount,
		                            // z diagnostic term mask, w forceDiffuseOnly
		// Sun model shared with the real-time direct path (see intro_reference_pt.slang params3).
		float params3[4]{};         // x sunAngularRadius, y emissiveLightCount,
		                            // z localNeePrimaryOnly (diagnostic), w reserved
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
		uint32_t pointLightCount{0u};
		uint32_t spotLightCount{0u};
		uint32_t width{0u};
		uint32_t height{0u};
		// Diagnostic (MGIP_REF_FORCE_DIFFUSE=1): force a cosine/albedo continuation at every vertex.
		// The real-time kernels trace diffuse transport only past the primary vertex, so this renders
		// the reference with exactly the transport the hybrid pipeline carries and isolates "the
		// reference has a lobe we do not" from "our estimator loses energy".
		uint32_t forceDiffuseOnly{0u};
		// Diagnostic (MGIP_REF_TERMS bit3): evaluate local-light NEE only at the primary vertex, so the
		// reference can be split into the same primary/secondary lanes the real-time pipeline reports.
		uint32_t localNeePrimaryOnly{0u};
		// Diagnostic (MGIP_REF_TERMS): bit0 sun NEE, bit1 local lights, bit2 specular in sun NEE.
		uint32_t disableTerms{0u};
		// Sun angular radius in radians; 0 = delta light. Must equal DDGIConfig.rtSunAngularRadius so the
		// reference and the real-time direct path shade the same sun.
		float sunAngularRadius{0.0f};
		// Emissive instances available for area-light NEE (bound to t9).
		uint32_t emissiveLightCount{0u};
	};

	// Fills the constant block. Returns false (and leaves the block zeroed) for inputs the kernel
	// cannot use - zero extent, zero aspect, or a non-finite camera position - rather than dispatching
	// a pass that would trace garbage rays.
	[[nodiscard]] bool introFillReferenceConstants(const IntroReferenceInputs& in,
	                                               const ReferenceAccumulatorState& state,
	                                               IntroReferenceConstants& out);
} // namespace demo
