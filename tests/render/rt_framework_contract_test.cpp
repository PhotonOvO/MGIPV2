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
#include "../../render/rt/intro/IntroHybridPipeline.h"
#include "../../render/rt/intro/IntroLightPreparer.h"
#include "../../render/rt/intro/IntroGuideBuffers.h"
#include "../../render/rt/intro/ReferencePathTracer.h"
#include "../../render/rt/intro/ReferenceConstants.h"
#include "../../render/rt/RTHybridTelemetry.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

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

	void testIntroSchedule()
	{
		using demo::IntroMode;
		using demo::IntroPass;
		using demo::IntroSubstitute;

		demo::IntroScheduleInputs in{};
		in.mode = IntroMode::Realtime;

		// Step 0 on a capable machine: no ray-traced pass at all, nothing suppressed.
		in.step = 0u;
		demo::IntroFrameSchedule s0 = demo::introBuildSchedule(in);
		check(!s0.runs(IntroPass::RTGI) && !s0.runs(IntroPass::RTReflections)
		          && !s0.runs(IntroPass::UnifiedIndirect) && !s0.runs(IntroPass::DirectLighting),
		      "step 0 runs no ray-traced pass");
		check(s0.suppressedSubstitutes == 0u, "step 0 suppresses no substitute");

		// Step 2: RTGI on, reflections off, probe fallback and GTAO suppressed.
		in.step = 2u;
		demo::IntroFrameSchedule s2 = demo::introBuildSchedule(in);
		check(s2.runs(IntroPass::RTGI), "step 2 runs RTGI");
		check(!s2.runs(IntroPass::RTReflections), "step 2 does not run reflections");
		check(s2.suppresses(IntroSubstitute::FlaxDDGI), "step 2 suppresses the probe fallback");
		check(s2.suppresses(IntroSubstitute::GTAO), "step 2 suppresses raster AO");

		// Step 3: reflections join and SSR is suppressed.
		in.step = 3u;
		demo::IntroFrameSchedule s3 = demo::introBuildSchedule(in);
		check(s3.runs(IntroPass::RTReflections), "step 3 runs reflections");
		check(s3.suppresses(IntroSubstitute::SSR), "step 3 suppresses screen-space reflections");

		// Step 5: SHaRC train + resolve appear.
		in.step = 5u;
		demo::IntroFrameSchedule s5 = demo::introBuildSchedule(in);
		check(s5.runs(IntroPass::SharcUpdate) && s5.runs(IntroPass::SharcResolve),
		      "step 5 runs SHaRC update and resolve");

		// Step 6: unified indirect replaces both RTGI and reflection passes.
		in.step = 6u;
		demo::IntroFrameSchedule s6 = demo::introBuildSchedule(in);
		check(s6.runs(IntroPass::UnifiedIndirect), "step 6 runs the unified indirect pass");
		check(!s6.runs(IntroPass::RTGI) && !s6.runs(IntroPass::RTReflections),
		      "step 6 does not also run RTGI or reflections");

		// Step 8: ray-traced direct lighting suppresses both raster shadow producers.
		in.step = 8u;
		demo::IntroFrameSchedule s8 = demo::introBuildSchedule(in);
		check(s8.runs(IntroPass::DirectLighting), "step 8 runs ray-traced direct lighting");
		check(s8.suppresses(IntroSubstitute::CSMShadow), "step 8 suppresses CSM");
		check(s8.suppresses(IntroSubstitute::ShadowAtlas), "step 8 suppresses the shadow atlas");

		// Reference mode: only the reference path tracer, every substitute suppressed.
		in.mode = IntroMode::Reference;
		demo::IntroFrameSchedule ref = demo::introBuildSchedule(in);
		check(ref.runs(IntroPass::ReferencePathTrace), "reference mode runs the reference tracer");
		check(!ref.runs(IntroPass::DirectLighting) && !ref.runs(IntroPass::RTGI),
		      "reference mode skips the real-time passes");
		check(ref.suppresses(IntroSubstitute::FlaxDDGI), "reference mode suppresses the probe fallback");

		// Without an acceleration structure the schedule clamps to step 0 rather than tracing nothing.
		in.mode = IntroMode::Realtime;
		in.step = 8u;
		in.rayTracingAvailable = false;
		demo::IntroFrameSchedule clamped = demo::introBuildSchedule(in);
		check(clamped.activeStep == demo::kIntroFallbackStep, "no AS -> clamp to step 0");
		check(!clamped.runs(IntroPass::UnifiedIndirect), "clamped schedule runs no RT pass");

		// Non-desktop target reports the clamp instead of silently falling back.
		in.rayTracingAvailable = true;
		in.desktopTarget = false;
		demo::IntroFrameSchedule mobile = demo::introBuildSchedule(in);
		check(mobile.activeStep == demo::kIntroFallbackStep, "non-desktop clamps to step 0");
		check(mobile.clampedToFallback, "non-desktop reports clampedToFallback");

		// Pass count is consistent with the mask.
		in.desktopTarget = true;
		in.step = 8u;
		demo::IntroFrameSchedule s8b = demo::introBuildSchedule(in);
		check(s8b.passCount() >= 6u, "step 8 schedules its full pass set");
	}

	void testIntroLightPacking()
	{
		demo::IntroLightDesc sun{};
		sun.type = demo::IntroLightType::Directional;
		sun.direction[1] = -1.0f;
		sun.intensity = 3.0f;

		demo::IntroLightDesc pointA{};
		pointA.type = demo::IntroLightType::Point;
		pointA.position[0] = 2.0f;
		pointA.intensity = 5.0f;

		demo::IntroLightDesc pointB{};
		pointB.type = demo::IntroLightType::Point;
		pointB.position[0] = -2.0f;
		pointB.intensity = 1.0f;

		std::vector<demo::IntroLightDesc> lights{pointA, sun, pointB}; // deliberately unsorted
		std::vector<demo::IntroLightDesc> span(lights.begin(), lights.end());
		demo::IntroLightBuffers packed = demo::introPackLights(span, 17u, 0u);

		// Groups must be contiguous and ordered: directional first, then local analytic.
		check(packed.directional.count == 1u, "one directional light packed");
		check(packed.localAnalytic.count == 2u, "two local analytic lights packed");
		check(packed.base.size() == 3u, "all lights packed");
		check(packed.base[packed.directional.offset].type
		          == static_cast<uint32_t>(demo::IntroLightType::Directional),
		      "directional group starts with the directional light");
		for (uint32_t i = 0; i < packed.localAnalytic.count; ++i)
		{
			check(packed.base[packed.localAnalytic.offset + i].type
			          != static_cast<uint32_t>(demo::IntroLightType::Directional),
			      "local analytic group contains no directional light");
		}
		check(packed.emissiveTriangles.offset == packed.base.size(),
		      "emissive range starts after the analytic lights");
		check(packed.emissiveTriangles.count == 17u, "emissive triangle count preserved");
		check(packed.layoutRevision != 0u, "first pack assigns a revision");

		// Identical input -> identical layout, so ReSTIR DI may keep its history.
		demo::IntroLightBuffers again = demo::introPackLights(span, 17u, packed.layoutRevision);
		check(demo::introLightLayoutMatches(packed, again), "identical lights keep the layout");

		// Removing a light changes the layout and must be detected.
		std::vector<demo::IntroLightDesc> fewer{pointA, sun};
		demo::IntroLightBuffers shrunk = demo::introPackLights(fewer, 17u, packed.layoutRevision);
		check(!demo::introLightLayoutMatches(packed, shrunk),
		      "dropping a light invalidates the layout (ReSTIR must reset)");
	}

	void testIntroGuides()
	{
		demo::IntroGuideBuffers guides{};
		check(!guides.complete(), "default guide set is incomplete");
		check(guides.count() == 0u, "default guide set has no textures");
	}

	void testReferenceAccumulator()
	{
		// One dispatch merges a *block* of samples: the rgba16F accumulator cannot take a per-sample
		// running mean past a few thousand samples (see ReferencePathTracer.h), so the merge weight is
		// N/(n+N) instead of 1/(n+1).
		const float kBlock = static_cast<float>(demo::kReferenceSamplesPerDispatch);
		demo::ReferenceAccumulatorState st{};
		st.targetSamples = 3u * demo::kReferenceSamplesPerDispatch;

		// First frame always dispatches and overwrites.
		check(demo::introAdvanceReference(st, 0xABCDu, false), "first reference frame dispatches");
		check(st.accumulatedSamples == demo::kReferenceSamplesPerDispatch, "one block accumulated");
		check(st.lastRevisionHash == 0xABCDu, "revision hash stored");

		// Second frame blends with N/(n+N).
		check(demo::introAdvanceReference(st, 0xABCDu, false), "second frame dispatches");
		check(st.accumulatedSamples == 2u * demo::kReferenceSamplesPerDispatch, "two blocks accumulated");
		check(st.blendWeight() > 0.45f && st.blendWeight() < 0.55f, "blend weight is N/(n+N)");

		// A camera / scene / light change must restart, not blend.
		check(demo::introAdvanceReference(st, 0x1234u, false), "revision change still dispatches");
		check(st.accumulatedSamples == demo::kReferenceSamplesPerDispatch,
		      "revision change restarts accumulation");
		check(st.lastRevisionHash == 0x1234u, "revision hash updated on restart");
		check(st.restartedThisFrame == false, "restart flag consumed after the advance");
		check(st.blendWeight() == 1.0f, "first block of a new run overwrites");

		// The furnace dispatches one sample at a time: its analytic identity is a per-sample property.
		demo::ReferenceAccumulatorState furnace{};
		furnace.samplesPerDispatch = 1u;
		check(demo::introAdvanceReference(furnace, 1u, false), "furnace frame dispatches");
		check(furnace.accumulatedSamples == 1u, "furnace accumulates one sample per dispatch");
		(void)demo::introAdvanceReference(furnace, 1u, false);
		check(furnace.blendWeight() > 0.4f && furnace.blendWeight() < 0.6f,
		      "furnace blend weight is 1/(n+1)");

		// Furnace forces the clamp off so the analytic identity is not biased.
		st.fireflyClampThreshold = 5.0f;
		(void)demo::introAdvanceReference(st, 0x1234u, true);
		check(st.fireflyClampThreshold == 0.0f, "furnace disables the firefly clamp");

		// Convergence stops dispatching.
		demo::ReferenceAccumulatorState c{};
		c.targetSamples = 2u * demo::kReferenceSamplesPerDispatch;
		check(demo::introAdvanceReference(c, 1u, false), "block 1 dispatches");
		check(demo::introAdvanceReference(c, 1u, false), "block 2 dispatches");
		check(c.converged(), "accumulator reports convergence");
		check(!demo::introAdvanceReference(c, 1u, false), "converged accumulator stops dispatching");

		// targetSamples = 0 means "accumulate for as long as the camera is still".
		demo::ReferenceAccumulatorState forever{};
		forever.targetSamples = 0u;
		for (int i = 0; i < 5; ++i)
		{
			check(demo::introAdvanceReference(forever, 7u, false), "unbounded accumulation keeps going");
		}
		check(!forever.converged(), "unbounded accumulation never converges");
	}

	void testReferenceConstants()
	{
		// The constant block must stay in lockstep with IntroReferenceConstants in
		// shaders/intro/intro_reference_pt.slang (9 x float4).
		check(sizeof(demo::IntroReferenceConstants) == 160u, "reference constants are 10 float4 (160 B)");

		demo::IntroReferenceInputs in{};
		in.cameraPosition[0] = 8.0f; in.cameraPosition[1] = 6.2f; in.cameraPosition[2] = -5.2f;
		in.cameraForward[2] = -1.0f;
		in.cameraRight[0] = 1.0f;
		in.verticalFovRadians = static_cast<float>(3.14159265358979 / 4.0); // 45 deg
		in.aspect = 16.0f / 9.0f;
		in.sunToLight[1] = 1.0f;
		in.sunIntensity = 50.0f;
		in.sunColor[0] = 1.0f; in.sunColor[1] = 1.0f; in.sunColor[2] = 1.0f;
		in.environmentIntensity = 1.0f;
		in.lightCount = 3u;
		in.pointLightCount = 5u;
		in.spotLightCount = 2u;
		in.width = 1920u; in.height = 1080u;

		demo::ReferenceAccumulatorState st{};
		st.accumulatedSamples = 7u;
		st.maxBounces = 8u;
		st.maxDiffuseBounces = 8u;
		st.restartedThisFrame = true;

		demo::IntroReferenceConstants c{};
		check(demo::introFillReferenceConstants(in, st, c), "valid inputs produce a constant block");
		check(c.extentAndInv[0] == 1920.0f && c.extentAndInv[1] == 1080.0f, "extent packed");
		check(c.extentAndInv[2] > 0.00052f && c.extentAndInv[2] < 0.00053f, "1/width packed");
		check(c.params0[0] == 7.0f && c.params0[1] == 8.0f && c.params0[2] == 8.0f,
		      "accumulator state packed");
		check(c.params0[3] == 1.0f, "restart flag packed");
		check(c.cameraForward[3] > 0.41f && c.cameraForward[3] < 0.42f, "tanHalfFovY for 45 deg");
		check(c.cameraRight[3] > 1.77f && c.cameraRight[3] < 1.78f, "aspect packed");
		check(c.sunDirection[3] == 50.0f, "sun intensity packed");
		check(c.params1[2] == 3.0f, "light count packed");
		// FR-003: the reference tracer and the SHaRC training pass sample the same local light list.
		check(c.params2[0] == 5.0f && c.params2[1] == 2.0f, "point/spot light counts packed");

		// Unusable inputs must be rejected rather than dispatching a garbage-ray pass.
		demo::IntroReferenceInputs bad = in;
		bad.width = 0u;
		check(!demo::introFillReferenceConstants(bad, st, c), "zero extent rejected");
		bad = in;
		bad.aspect = 0.0f;
		check(!demo::introFillReferenceConstants(bad, st, c), "zero aspect rejected");
		bad = in;
		bad.cameraPosition[0] = std::nanf("");
		check(!demo::introFillReferenceConstants(bad, st, c), "non-finite camera rejected");
	}

	void testHybridTelemetryContract()
	{
		// T035: the GPU counter block and the shader word indices must agree, because a mismatch
		// silently reports the wrong number (both sides are plain uint offsets).
		using demo::HybridTelemetryCounter;
		check(demo::kHybridTelemetryWordCount == 16u, "telemetry block is 16 words");
		check(static_cast<uint32_t>(HybridTelemetryCounter::tracedDiffusePixels) == 0u,
		      "telemetry word 0 = traced diffuse pixels");
		check(static_cast<uint32_t>(HybridTelemetryCounter::tracedSpecularPixels) == 1u,
		      "telemetry word 1 = traced specular pixels");
		check(static_cast<uint32_t>(HybridTelemetryCounter::sharcQueries) == 2u,
		      "telemetry word 2 = SHaRC queries");
		check(static_cast<uint32_t>(HybridTelemetryCounter::sharcHits) == 3u,
		      "telemetry word 3 = SHaRC hits");
		check(static_cast<uint32_t>(HybridTelemetryCounter::stageRecorded) == 4u,
		      "telemetry word 4 = recorded stages");
		check(static_cast<uint32_t>(HybridTelemetryCounter::stageEarlyOut) == 5u,
		      "telemetry word 5 = early-out stages");
		check(static_cast<uint32_t>(HybridTelemetryCounter::sharcEvictions) == 6u,
		      "telemetry word 6 = cache evictions");
		demo::HybridTelemetrySnapshot empty;
		check(empty.sharcHitRate() == 0.0f, "hit rate of an unread snapshot is 0, not NaN");
		demo::HybridTelemetrySnapshot half;
		half.sharcQueries = 200u;
		half.sharcHits = 150u;
		check(std::abs(half.sharcHitRate() - 0.75f) < 1e-6f, "hit rate = hits / queries");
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
	testIntroSchedule();
	testIntroLightPacking();
	testIntroGuides();
	testReferenceAccumulator();
	testReferenceConstants();
	testNames();

	if (g_failures == 0)
	{
		std::printf("PASS  rt_framework_contract (%d checks, 0 failures)\n", g_checks);
		return 0;
	}
	std::printf("FAIL  rt_framework_contract (%d of %d checks failed)\n", g_failures, g_checks);
	return 1;
}
