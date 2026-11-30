#pragma once

// Explicit per-frame schedule (feature 001-hybrid-rt-gi, tasks T021/T022).
//
// Contract: specs/001-hybrid-rt-gi/contracts/rt-feature-contract.md (Scheduling contract)
// Entities: data-model.md FeatureSchedule.
//
// This is the only place that decides which ray-traced features run. Passes stop asking the renderer
// and start asking the schedule.

#include "HybridRTSettings.h"
#include "RTFeature.h"

#include <cstdint>
#include <span>

namespace demo
{
	enum class RTSubstitute : uint8_t
	{
		ShadowMap = 1u << 0,
		ScreenSpaceReflection = 1u << 1,
		GroundTruthAO = 1u << 2,
	};

	enum class RTFurnaceMode : uint8_t
	{
		Off = 0,
		Miss,
		HitWhite,
		HitAlbedo,
		HitTinted,
		Normal,
	};

	struct RTFeatureScheduleEntry
	{
		RTFeatureId id{RTFeatureId::GlobalIllumination};
		bool enabled{false};
	};

	struct FeatureSchedule
	{
		static constexpr uint32_t kMaxEntries = 8u;

		RTFeatureScheduleEntry entries[kMaxEntries]{};
		uint32_t entryCount{0u};
		uint32_t suppressedSubstitutes{0u};
		RTFurnaceMode furnaceMode{RTFurnaceMode::Off};

		[[nodiscard]] bool contains(RTFeatureId id) const
		{
			for (uint32_t i = 0u; i < entryCount; ++i)
			{
				if (entries[i].enabled && entries[i].id == id)
				{
					return true;
				}
			}
			return false;
		}

		[[nodiscard]] bool suppresses(RTSubstitute substitute) const
		{
			return (suppressedSubstitutes & static_cast<uint32_t>(substitute)) != 0u;
		}
	};

	// Pure and allocation-free (contract C-F-1, C-F-4).
	[[nodiscard]] FeatureSchedule rtBuildSchedule(const HybridRTSettings& settings,
	                                              RTFurnaceMode furnaceMode,
	                                              bool rayTracingAvailable);

	[[nodiscard]] const char* rtFurnaceModeName(RTFurnaceMode mode);
} // namespace demo
