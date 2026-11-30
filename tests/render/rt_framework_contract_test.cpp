// Framework contract test for the hybrid RT refactor (feature 001-hybrid-rt-gi).
//
// Covers the device-free part of tasks T024 (binding/ABI budget) and T021 (schedule shape), which is
// the part that can be asserted without a GPU. The device-backed signal tests (T015/T016) are not
// covered here on purpose: RTSignalRegistry::create needs a real rhi::Device, and inventing a fake
// device just to make a test green would not prove anything about the contract that matters
// (clear-on-create and recycle-after-token). They stay open until the T022 wiring provides a seam.
//
// Build: enabled only with -DBUILD_TESTING=ON; see CMakeLists.txt.

#include "../../render/rt/HybridRTSettings.h"
#include "../../render/rt/RTFeature.h"
#include "../../render/rt/RTPipeline.h"
#include "../../render/rt/RTTransport.h"
#include "../../render/rt/intro/IntroStepPresets.h"

#include <cstdio>
#include <cstring>

namespace
{
	int g_failures = 0;
	int g_checks = 0;

	void check(bool condition, const char* what)
	{
		g_checks += 1;
		if (!condition)
		{
			std::printf("FAIL  %s\n", what);
			g_failures += 1;
		}
	}

	void testTransportLawBudget()
	{
		// rhi::kMaxRootBindingSizeBytes is 128; the law must stay inside it (contract C-A-1).
		static_assert(sizeof(demo::TransportLaw) <= 128u, "TransportLaw exceeds the 128-byte budget");
		check(sizeof(demo::TransportLaw) <= 128u, "TransportLaw fits 128 B");
		std::printf("info  sizeof(TransportLaw) = %zu B\n", sizeof(demo::TransportLaw));
	}

	void testScheduleShapes()
	{
		demo::HybridRTSettings settings{};
		settings.mode = demo::RTMode::Off;

		// Case 1: software GI -> nothing runs, nothing suppressed.
		const demo::FeatureSchedule off = demo::rtBuildSchedule(settings, demo::RTFurnaceMode::Off, true);
		check(off.entryCount == 0u, "off mode schedules no feature");
		check(off.suppressedSubstitutes == 0u, "off mode suppresses no substitute");

		// Hybrid but no acceleration structure -> Unsupported, still nothing scheduled.
		settings.mode = demo::RTMode::HybridRT;
		const demo::FeatureSchedule noAs =
			demo::rtBuildSchedule(settings, demo::RTFurnaceMode::Off, false);
		check(noAs.entryCount == 0u, "no acceleration structure schedules nothing");

		// Case 2: full hybrid.
		const demo::FeatureSchedule hybrid =
			demo::rtBuildSchedule(settings, demo::RTFurnaceMode::Off, true);
		check(hybrid.entryCount == 4u, "hybrid schedules four features");
		check(hybrid.contains(demo::RTFeatureId::GlobalIllumination), "hybrid schedules GI");
		check(hybrid.contains(demo::RTFeatureId::Reflection), "hybrid schedules reflection");
		check(hybrid.suppresses(demo::RTSubstitute::ShadowMap), "hybrid suppresses shadow maps");
		check(hybrid.suppresses(demo::RTSubstitute::ScreenSpaceReflection),
		      "hybrid suppresses screen-space reflection");
		check(hybrid.suppresses(demo::RTSubstitute::GroundTruthAO), "hybrid suppresses raster AO");

		// Case 3: furnace only needs GI.
		const demo::FeatureSchedule furnace =
			demo::rtBuildSchedule(settings, demo::RTFurnaceMode::HitWhite, true);
		check(furnace.entryCount == 1u, "furnace schedules exactly one feature");
		check(furnace.contains(demo::RTFeatureId::GlobalIllumination), "furnace schedules GI");
		check(furnace.suppressedSubstitutes == 0u, "furnace suppresses no substitute");
	}

	void testIntroStepPresets()
	{
		// The preset table mirrors Rtxpt/IntroSample/IntroSampleUI.cpp; these invariants are what the
		// UI relies on and what the schedule derives from them (contract intro-frame-schedule.md).
		for (uint8_t i = 0u; i < demo::kIntroStepCount; ++i)
		{
			const demo::IntroStepPreset& p = demo::kIntroStepPresets[i];
			check(p.stepIndex == i, "preset index matches its table position");
			check(!p.label.empty(), "preset has a label");
		}

		// Step 0 is the only step with no ray tracing at all: it must stay the software fallback.
		check(!demo::introStepNeedsRayTracing(demo::introPreset(0u)), "step 0 needs no ray tracing");
		for (uint8_t i = 1u; i < demo::kIntroStepCount; ++i)
		{
			check(demo::introStepNeedsRayTracing(demo::introPreset(i)), "steps 1..8 need ray tracing");
		}

		// Cumulative progression: RTGI appears at step 2 and survives until Unified Indirect takes over.
		check(!demo::introPreset(1u).useRTGI && demo::introPreset(2u).useRTGI, "RTGI starts at step 2");
		check(demo::introPreset(3u).useRTReflections, "reflections start at step 3");
		check(demo::introPreset(4u).directLighting == demo::IntroDirectLightingMode::StochasticMC,
		      "stochastic direct starts at step 4");
		check(demo::introPreset(5u).useSHaRC, "SHaRC starts at step 5");
		check(demo::introPreset(6u).useUnifiedIndirect && !demo::introPreset(6u).useRTGI
		          && !demo::introPreset(6u).useRTReflections,
		      "step 6 replaces RTGI + reflections with the unified indirect pass");
		check(demo::introPreset(7u).directLighting == demo::IntroDirectLightingMode::StreamingRIS,
		      "streaming RIS at step 7");
		check(demo::introPreset(8u).directLighting == demo::IntroDirectLightingMode::ReSTIRDI,
		      "ReSTIR DI at step 8");

		// Unknown step indices resolve to Custom, never out of bounds.
		check(demo::introPreset(200u).stepIndex == demo::kIntroCustomStep, "unknown step -> Custom");
	}

	void testNames()
	{
		check(std::strcmp(demo::rtFeatureName(demo::RTFeatureId::GlobalIllumination),
		                  "global-illumination") == 0,
		      "GI feature name is stable for telemetry");
		check(std::strcmp(demo::rtEarlyOutName(demo::RTEarlyOut::NoTraceableSurfaces),
		                  "no-traceable-surfaces") == 0,
		      "early-out name is stable for telemetry");
		check(std::strcmp(demo::rtModeName(demo::RTMode::HybridRT), "hybrid-rt") == 0,
		      "mode name is stable");
		check(std::strcmp(demo::rtFurnaceModeName(demo::RTFurnaceMode::HitAlbedo), "hitgray") == 0,
		      "furnace name matches the script contract");
	}
} // namespace

int main()
{
	testTransportLawBudget();
	testScheduleShapes();
	testIntroStepPresets();
	testNames();

	if (g_failures == 0)
	{
		std::printf("PASS  rt_framework_contract (%d checks, 0 failures)\n", g_checks);
		return 0;
	}
	std::printf("FAIL  rt_framework_contract (%d of %d checks failed)\n", g_failures, g_checks);
	return 1;
}
