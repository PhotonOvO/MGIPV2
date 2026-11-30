#pragma once

// Per-frame immutable schedule for the IntroSample-style hybrid pipeline
// (feature 002-rtxpt-hybrid-pipeline, task T012).
//
// Contract: specs/002-rtxpt-hybrid-pipeline/contracts/intro-frame-schedule.md
// Entities: data-model.md HybridFrameSchedule.
//
// This mirrors IntroSample's single `SampleRenderCode` shape: every step runs the same frame graph
// and only changes *which* pass fills each buffer. Nothing outside this file decides which steps
// run, which is what stops the old pattern of passes consulting scattered renderer predicates.

#include "IntroStepPresets.h"

#include <cstdint>
#include <span>

namespace demo
{
	enum class IntroPass : uint8_t
	{
		PrepareLights = 0,
		PrepareGuides,
		SharcUpdate,
		SharcResolve,
		RTAO,
		DirectLighting,
		RTGI,
		RTReflections,
		UnifiedIndirect,
		ReferencePathTrace,
		SignalReconstruct,
		DeferredCombine,
		Count,
	};

	enum class IntroFurnaceMode : uint8_t
	{
		Off = 0,
		White,
		Tinted,
	};

	struct IntroFrameSchedule
	{
		IntroMode mode{IntroMode::Realtime};
		uint8_t activeStep{kIntroDefaultStep};
		// Set when the step had to be clamped to 0 (mobile target, or no usable acceleration
		// structure). Reported in telemetry instead of silently producing a dark frame.
		bool clampedToFallback{false};
		IntroFurnaceMode furnaceMode{IntroFurnaceMode::Off};
		uint32_t suppressedSubstitutes{0u};
		uint32_t activePassMask{0u};

		[[nodiscard]] bool runs(IntroPass pass) const
		{
			return (activePassMask & (1u << static_cast<uint32_t>(pass))) != 0u;
		}

		[[nodiscard]] bool suppresses(IntroSubstitute substitute) const
		{
			return (suppressedSubstitutes & static_cast<uint32_t>(substitute)) != 0u;
		}

		[[nodiscard]] uint32_t passCount() const;
	};

	struct IntroScheduleInputs
	{
		IntroMode mode{IntroMode::Realtime};
		uint8_t step{kIntroDefaultStep};
		bool rayTracingAvailable{true};
		bool desktopTarget{true};
		IntroFurnaceMode furnaceMode{IntroFurnaceMode::Off};
	};

	// Pure, allocation-free, deterministic for a given input.
	[[nodiscard]] IntroFrameSchedule introBuildSchedule(const IntroScheduleInputs& inputs);

	[[nodiscard]] const char* introPassName(IntroPass pass);
} // namespace demo
