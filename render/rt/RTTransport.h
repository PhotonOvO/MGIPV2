#pragma once

// CPU mirror of the single light-transport law (feature 001-hybrid-rt-gi, task T019).
//
// Entities: data-model.md TransportLaw. ABI: contracts/rt-slang-abi.md.
//
// One block, shared by every RT kernel, inside the 128-byte root-binding budget
// (rhi::kMaxRootBindingSizeBytes). Adding a field here requires the shader, the reflection data and
// tests/contract/rt_binding_layout_test.cpp to change in the same commit (principle IV, C-A-1).

#include <cstdint>

namespace demo
{
	struct TransportLaw
	{
		// Effective path depth. Must move dark-region brightness measurably (SC-005): if this value
		// cannot change the image, the transport is terminating before it consumes the budget.
		float bounceCount{2.0f};
		float indirectStrength{1.0f};
		float rayReach{100.0f};
		float sunAngularRadius{0.0f};   // radians; 0 = delta light
		float normalBias{0.015f};       // metres; used as bias/max(N.L, 0.15) and as TMin advance
		float resolutionScale{1.0f};

		uint32_t flags{0u};
		uint32_t environmentVisibility{1u}; // 0 disables the sky NEE ray (A/B only; never a hard zero)
		float energyCompensation{1.0f};
		float propagationCellSize{0.0f};    // 0 disables the propagation volume
		uint32_t frameIndex{0u};
		uint32_t maxLocalLights{0u};

		float sunDirection[4]{};        // xyz travel direction, w intensity
		float sunColor[4]{};            // rgb radiance
		float environment[4]{};         // env intensity, camera near, camera far, unused
	};

	static_assert(sizeof(TransportLaw) <= 128u,
	              "TransportLaw must fit the 128-byte root binding budget (contract C-A-1)");
} // namespace demo
