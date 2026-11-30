#pragma once

// User-facing hybrid RT configuration (feature 001-hybrid-rt-gi, task T023).
//
// Entities: data-model.md HybridRTSettings. Surface rules: contracts/rt-cli-ui.md.
//
// Extracted from the combined DDGI config so that "which mode is active" and "how deep does the
// transport go" are one explicit object instead of implicit renderer state.

#include <cstdint>

namespace demo
{
	enum class RTMode : uint8_t
	{
		Off = 0,      // software probe-based GI (FlaxDDGI) is the only fallback
		HybridRT = 1,
	};

	struct HybridRTSettings
	{
		RTMode mode{RTMode::Off};

		// Chosen by measurement on the reference view, not by taste (spec Assumptions).
		uint32_t bounceCount{2u};
		float indirectStrength{1.0f};
		float propagationCellSize{2.0f};
		float resolutionScale{0.5f};

		float reflectionRoughnessCutoff{0.6f};

		bool diagnostics{false};
	};

	[[nodiscard]] inline const char* rtModeName(RTMode mode)
	{
		return mode == RTMode::HybridRT ? "hybrid-rt" : "software-gi";
	}
} // namespace demo
