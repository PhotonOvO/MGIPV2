#pragma once

// Per-substitute execution accounting for the hybrid RT schedules
// (feature 002, tasks T022/T037: SC-007 / SC-009 "zero substitute work").
//
// The pass-level GPU timings cannot answer "did the raster shadow pass run?": a pass that returns
// immediately still gets a profiler window, and that window can absorb the pending barrier's queue
// drain (measured: a no-op SHaRC pass reported 3.3 ms). These counters answer the question directly,
// at the only place that can: the pass's own schedule check.

#include <cstdint>

namespace demo
{
	enum class RTSubstituteWork : uint8_t
	{
		csmShadow = 0u,
		shadowAtlas,
		screenSpaceReflection,
		groundTruthAO,
		flaxDDGI,
		Count,
	};

	struct RTSubstituteCounters
	{
		// Reached its recording section without the schedule suppressing it.
		uint64_t executed[static_cast<uint32_t>(RTSubstituteWork::Count)]{};
		// Skipped because the frame schedule suppressed this substitute.
		uint64_t suppressed[static_cast<uint32_t>(RTSubstituteWork::Count)]{};

		[[nodiscard]] const uint64_t& executedCount(RTSubstituteWork substitute) const
		{
			return executed[static_cast<uint32_t>(substitute)];
		}
		[[nodiscard]] const uint64_t& suppressedCount(RTSubstituteWork substitute) const
		{
			return suppressed[static_cast<uint32_t>(substitute)];
		}
	};

	[[nodiscard]] inline const char* rtSubstituteName(RTSubstituteWork substitute)
	{
		switch (substitute)
		{
		case RTSubstituteWork::csmShadow: return "csm_shadow";
		case RTSubstituteWork::shadowAtlas: return "shadow_atlas";
		case RTSubstituteWork::screenSpaceReflection: return "ssr";
		case RTSubstituteWork::groundTruthAO: return "gtao";
		case RTSubstituteWork::flaxDDGI: return "flax_ddgi";
		case RTSubstituteWork::Count: break;
		}
		return "unknown";
	}
} // namespace demo
