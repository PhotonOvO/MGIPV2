// Configuration UI for the hybrid RT pipeline (feature 001-hybrid-rt-gi).
//
// Goal (task T007 establishes the location, P4 implements it): each feature owns one section,
// populated from render::rt::HybridRTSettings and the diagnostics counters, so the renderer stops
// hand-building per-feature UI. Rules live in specs/001-hybrid-rt-gi/contracts/rt-cli-ui.md:
//
//   C-U-1  one section per feature, driven by HybridRTSettings + RTDiagnostics
//   C-U-2  every control MUST affect the rendered image measurably
//   C-U-3  changing a setting invalidates signals through the generation mechanism
//   C-U-4  the debug-view combo is driven by the registry names
//   C-U-5  enabling hybrid mode visibly marks the raster substitutes as suppressed
#pragma once

namespace demo
{
	struct HybridRTSettings;
	class RTPipeline;

	// Draws the whole hybrid RT panel. Defined in a translation unit added by task T056/T061 work;
	// declared here so the app layer can call it once the implementation lands.
	void drawHybridRTPanel(HybridRTSettings& settings, class RTPipeline* pipeline);
} // namespace demo
