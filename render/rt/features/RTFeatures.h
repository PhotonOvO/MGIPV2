// Umbrella header for the hybrid RT feature implementations (feature 001-hybrid-rt-gi).
//
// Each feature is one file pair under this directory and implements render::rt::RTFeature
// (see ../RTFeature.h and specs/001-hybrid-rt-gi/contracts/rt-feature-contract.md):
//
//   RTGlobalIllumination.{h,cpp}   task T030 — indirect diffuse, path vertices, propagation lookup
//   RTDirectLightFeature.{h,cpp}   task T052 — sun disc + local-light RIS with visibility rays
//   RTAOFeature.{h,cpp}            task T056 — hemisphere occlusion
//   RTReflectionFeature.{h,cpp}    task T054 — classify/compact then trace
//
// Nothing in this header is implemented yet; it exists so the directory and its build wiring are
// established before the feature extraction tasks start (task T007).
#pragma once

namespace demo
{
	// Feature identifiers, in schedule order. Adding an entry here requires a corresponding
	// RTFeature implementation and a row in the diagnostics contract.
	enum class HybridFeatureId : unsigned char
	{
		GlobalIllumination = 0,
		DirectLight,
		AmbientOcclusion,
		Reflection,
		Count,
	};
} // namespace demo
