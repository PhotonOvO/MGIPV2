#pragma once

// IntroSample-style hybrid RT control panel (feature 002, task T036).
//
// Contract: specs/002-rtxpt-hybrid-pipeline/contracts/intro-diagnostics-ui.md (FR-002, FR-015)
//
// Keeps the Mode (Realtime / Reference), Step 0..8 + Custom preset switcher, individual feature
// toggles, SHaRC & ReSTIR DI sliders, live GPU telemetry readout, and 13-entry debug-view
// controls decoupled from MinimalLatestApp.h with zero backend dependencies.

#include "../../DDGIConfig.h"
#include "../../RenderTypes.h"
#include "../RTHybridTelemetry.h"
#include "../intro/IntroHybridPipeline.h"
#include "../intro/IntroStepPresets.h"
#include "../intro/ReferencePathTracer.h"

#include <cstdint>
#include <functional>

namespace demo
{
	// Single source of truth translating an IntroStepPreset (0..8) into DDGIConfig flags.
	// Used by both startup CLI flags (MinimalLatestApp.h) and interactive UI step changes.
	void introApplyStepPresetToConfig(const IntroStepPreset& preset, DDGIConfig& cfg) noexcept;

	struct IntroHybridUIContext
	{
		bool rayTracingAvailable{false};
		bool referenceAvailable{false};
		IntroFrameSchedule currentSchedule{};
		ReferenceAccumulatorState referenceState{};
		HybridTelemetrySnapshot telemetry{};
		// Optional callback for legacy fine-grained RTGI tuning controls in RTGI mode.
		std::function<void(DDGIConfig&, bool&)> drawAdvancedRTGIControls{};
	};

	struct IntroHybridUIActions
	{
		bool ddgiConfigChanged{false};
		bool scheduleChanged{false};
		IntroMode requestedMode{IntroMode::Realtime};
		uint8_t requestedStep{kIntroFallbackStep};

		bool referenceTargetSamplesChanged{false};
		uint32_t newReferenceTargetSamples{256u};
		bool referenceMaxBouncesChanged{false};
		uint32_t newReferenceMaxBounces{6u};
		bool restartReferenceAccumulation{false};
	};

	// Renders the IntroSample-style Global Illumination / Hybrid Step / Reference PT / Telemetry /
	// 13-mode Debug View controls inside the active ImGui window.
	void drawIntroHybridUI(const IntroHybridUIContext& ctx,
	                       DDGIConfig& ioConfig,
	                       PTDebugQuadConfig& ioDebugQuad,
	                       bool& ioShowDebugSplit,
	                       float& ioDebugCenterScale,
	                       IntroHybridUIActions& outActions);
} // namespace demo
