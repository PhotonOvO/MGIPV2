#pragma once

// RTXPT-IntroSample-style step presets (feature 002-rtxpt-hybrid-pipeline, task T003).
//
// Mirrors `kIntroStepPresets` in Rtxpt/IntroSample/IntroSampleUI.cpp: index == step number, and the
// presets are cumulative - Step N keeps everything the earlier steps switched on unless it replaces
// that component. Toggling any individual switch at runtime moves the preset to `Custom`.
//
// Contract: specs/002-rtxpt-hybrid-pipeline/contracts/intro-frame-schedule.md

#include <cstdint>
#include <string_view>

namespace demo
{
	enum class IntroDirectLightingMode : uint8_t
	{
		RasterUnshadowed = 0,   // Step 0-3: deferred direct light, no visibility
		StochasticMC = 1,       // Step 4-6: one uniform light sample + one shadow ray
		StreamingRIS = 2,       // Step 7: M candidates, one shadow ray
		ReSTIRDI = 3,           // Step 8: temporal + spatial reservoir reuse
	};

	enum class IntroMode : uint8_t
	{
		Realtime = 0,
		Reference = 1,
	};

	struct IntroStepPreset
	{
		uint8_t stepIndex{0u};                 // 0..8 for named presets, kIntroCustomStep for Custom
		std::string_view label{};
		bool useRTAO{false};
		bool useRTGI{false};
		bool useRTReflections{false};
		IntroDirectLightingMode directLighting{IntroDirectLightingMode::RasterUnshadowed};
		bool useSHaRC{false};
		bool useUnifiedIndirect{false};
	};

	static constexpr uint8_t kIntroCustomStep = 9u;
	static constexpr uint8_t kIntroDefaultStep = 8u;
	static constexpr uint8_t kIntroFallbackStep = 0u;
	static constexpr uint8_t kIntroStepCount = 9u;

	// Index == step number; the Custom entry is appended after the named steps.
	inline constexpr IntroStepPreset kIntroStepPresets[kIntroStepCount + 1u] = {
		{0u, "0: Baseline (IBL + FlaxDDGI)", false, false, false,
		 IntroDirectLightingMode::RasterUnshadowed, false, false},
		{1u, "1: + RTAO", true, false, false,
		 IntroDirectLightingMode::RasterUnshadowed, false, false},
		{2u, "2: + RTGI", true, true, false,
		 IntroDirectLightingMode::RasterUnshadowed, false, false},
		{3u, "3: + RT Reflections", false, true, true,
		 IntroDirectLightingMode::RasterUnshadowed, false, false},
		{4u, "4: + Stochastic Direct", false, true, true,
		 IntroDirectLightingMode::StochasticMC, false, false},
		{5u, "5: + SHaRC Radiance Cache", false, true, true,
		 IntroDirectLightingMode::StochasticMC, true, false},
		{6u, "6: + Unified Indirect PT", false, false, false,
		 IntroDirectLightingMode::StochasticMC, true, true},
		{7u, "7: + Streaming RIS Direct", false, false, false,
		 IntroDirectLightingMode::StreamingRIS, true, true},
		{8u, "8: + ReSTIR DI (Default)", false, false, false,
		 IntroDirectLightingMode::ReSTIRDI, true, true},
		{kIntroCustomStep, "Custom", false, false, false,
		 IntroDirectLightingMode::RasterUnshadowed, false, false},
	};

	[[nodiscard]] const IntroStepPreset& introPreset(uint8_t step);
	[[nodiscard]] const char* introDirectLightingModeName(IntroDirectLightingMode mode);
	[[nodiscard]] const char* introModeName(IntroMode mode);

	// True when the step needs ray tracing at all (Step 1 onwards).
	[[nodiscard]] inline bool introStepNeedsRayTracing(const IntroStepPreset& p)
	{
		return p.useRTAO || p.useRTGI || p.useRTReflections || p.useSHaRC || p.useUnifiedIndirect
			|| p.directLighting != IntroDirectLightingMode::RasterUnshadowed;
	}

	// Substitutes each step makes redundant, as a bitmask matching HybridFrameSchedule.
	enum class IntroSubstitute : uint32_t
	{
		CSMShadow = 1u << 0,
		ShadowAtlas = 1u << 1,
		SSR = 1u << 2,
		GTAO = 1u << 3,
		FlaxDDGI = 1u << 4,
	};
} // namespace demo
