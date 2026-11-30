#include "RTPipeline.h"

namespace demo
{
	namespace
	{
		void push(FeatureSchedule& schedule, RTFeatureId id)
		{
			if (schedule.entryCount >= FeatureSchedule::kMaxEntries)
			{
				return;
			}
			schedule.entries[schedule.entryCount++] = {id, true};
		}
	} // namespace

	FeatureSchedule rtBuildSchedule(const HybridRTSettings& settings, RTFurnaceMode furnaceMode,
	                                bool rayTracingAvailable)
	{
		FeatureSchedule schedule{};
		schedule.furnaceMode = furnaceMode;

		// Case 1: software GI. No ray-traced feature runs and no substitute is suppressed.
		if (settings.mode != RTMode::HybridRT && furnaceMode == RTFurnaceMode::Off)
		{
			return schedule;
		}

		// No acceleration structure means no ray-traced work; report Unsupported rather than running
		// features that would trace nothing (contract C-F-3).
		if (!rayTracingAvailable)
		{
			return schedule;
		}

		// Case 3: furnace inspection only ever needs the GI path.
		if (furnaceMode != RTFurnaceMode::Off)
		{
			push(schedule, RTFeatureId::GlobalIllumination);
			return schedule;
		}

		// Case 2: full hybrid order. Dependency ordered: history capture feeds every consumer,
		// direct light and AO feed the lighting resolve, reflection runs last.
		push(schedule, RTFeatureId::GlobalIllumination);
		push(schedule, RTFeatureId::DirectLight);
		push(schedule, RTFeatureId::AmbientOcclusion);
		push(schedule, RTFeatureId::Reflection);

		schedule.suppressedSubstitutes = static_cast<uint32_t>(RTSubstitute::ShadowMap)
			| static_cast<uint32_t>(RTSubstitute::ScreenSpaceReflection)
			| static_cast<uint32_t>(RTSubstitute::GroundTruthAO);
		return schedule;
	}

	const char* rtFurnaceModeName(RTFurnaceMode mode)
	{
		switch (mode)
		{
		case RTFurnaceMode::Off: return "off";
		case RTFurnaceMode::Miss: return "miss";
		case RTFurnaceMode::HitWhite: return "hit";
		case RTFurnaceMode::HitAlbedo: return "hitgray";
		case RTFurnaceMode::HitTinted: return "hitcolor";
		case RTFurnaceMode::Normal: return "normal";
		}
		return "unknown";
	}
} // namespace demo
