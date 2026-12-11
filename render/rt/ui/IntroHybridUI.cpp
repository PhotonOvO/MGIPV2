#include "IntroHybridUI.h"
#include "../../../shaders/sharc_pair_layout.h"

#include <glm/trigonometric.hpp>
#include <imgui.h>

#include <algorithm>
#include <array>
#include <string>

namespace demo
{
	namespace
	{
		constexpr std::array<const char*, kIntroDebugModeCount> kPtDebugModeNames = {
			"0: Depth (Linear ViewZ)",
			"1: World Normal",
			"2: Albedo (BaseColor)",
			"3: Roughness / Metallic",
			"4: RTGI Irradiance (Denoised)",
			"5: RT Reflections (Denoised)",
			"6: RT Direct Diffuse",
			"7: Motion Vectors",
			"8: Material AO",
			"9: RTGI History Length",
			"10: RT Direct Specular",
			"11: Scene HDR (Composite)",
			"12: SHaRC Cache Radiance",
			"13: SHaRC Voxel Grid & LOD",
			"14: RTGI Raw (Pre-Denoise)",
			"15: RT Reflections Raw",
			"16: RTAO (Ambient Occlusion)",
			"17: Reference PT (Cached)",
			"18: Reference Diff Heatmap",
			"19: CSM Cascades & World Grid",
			"20: Entity / Occurrence ID",
			"21: Local Lights (Irradiance)",
			"22: Local Light Coverage",
			"23: Local Light Distance",
			"24: Diffuse / Specular Split",
			"25: Paired vertex / cache Lo",
			"26: Paired vertex / traced Lo",
			"27: Cache error / blue low, red high",
			"28: Path / green paired, amber missed",
			"29: Paired vertex / traced local light",
			"30: Paired vertex / traced continuation",
			"31: Support / R refresh, G age, B LOD",
			"32: Emitter visibility / red falsely blocked",
			"33: Paired vertex / 12-vertex traced Lo",
			"34: Cache vs deep trace / blue low, red high",
			"35: Resolve weight / R history, G current",
			"36: Resolve deposits / log2(1+N)",
			"37: Resolve luminance / R history, G frame, B blended",
		};

		constexpr std::array<const char*, 6u> kDebugLayoutNames = {
			"Off (Normal Viewport)",
			"Single Full View",
			"2-Up Split (Left | Right)",
			"2x2 Quad Split",
			"5-Way Split (Center Inset)",
			"Wipe Compare (Left / Right)",
		};
	} // namespace

	const char* introDebugModeName(uint32_t mode) noexcept
	{
		if (mode < kPtDebugModeNames.size())
		{
			return kPtDebugModeNames[mode];
		}
		return "Debug";
	}

	bool introDebugModeInactive(uint32_t mode, uint32_t activeSignals) noexcept
	{
		if ((mode == 4u || mode == 9u || mode == 14u) && (activeSignals & 1u) == 0u) return true;
		if ((mode == 5u || mode == 15u) && (activeSignals & 2u) == 0u) return true;
		if ((mode == 6u || mode == 10u) && (activeSignals & 4u) == 0u) return true;
		if ((mode == 12u || mode == 13u) && (activeSignals & 8u) == 0u) return true;
		if (mode == 16u && (activeSignals & 16u) == 0u) return true;
		if ((mode == 17u || mode == 18u) && (activeSignals & 32u) == 0u) return true;
		if (mode == 20u && (activeSignals & 64u) == 0u) return true;
		// Modes 21..23 need at least one analytic local light to visualise; a sun-only scene has
		// nothing to show, so the UI reports them inactive instead of drawing an empty pane.
		if (mode >= 21u && mode <= 23u && (activeSignals & 128u) == 0u) return true;
		// Mode 24 needs both the diffuse and the specular indirect signal.
		if (mode >= SHARC_PAIR_MODE_FIRST && mode <= SHARC_PAIR_MODE_LAST && (activeSignals & 256u) == 0u) return true;
		if (mode == 24u && (activeSignals & 3u) != 3u) return true;
		return false;
	}

	void introApplyStepPresetToConfig(const IntroStepPreset& preset, DDGIConfig& cfg) noexcept
	{
		const bool useGi = preset.useRTGI || preset.useUnifiedIndirect;
		const bool useRefl = preset.useRTReflections || preset.useUnifiedIndirect;
		const bool useDirect = preset.directLighting != IntroDirectLightingMode::RasterUnshadowed;
		cfg.rtaoEnabled = preset.useRTAO && !useGi;
		cfg.rtgiEnabled = useGi;
		cfg.rtgiReflectionsEnabled = useRefl;
		if (useGi)
		{
			// 4 diffuse + 4 specular = 8 indirect rays/half-res px (~23% faster RTGITracePass
			// than 8+4 while preserving SC-001 +-15% median parity against 256 spp Reference PT).
			cfg.rtgiRaysPerPixel = 4u;
		}
		if (useRefl)
		{
			// Step 3+ traces GGX VNDF reflections across all roughnesses (no artificial 0.6 cutoff).
			cfg.rtgiReflectionRaysPerPixel = 4u;
			cfg.rtgiReflectionRoughnessCutoff = 1.0f;
		}
		cfg.hybridRTDirectLightingEnabled = useDirect;
		// Step 4: single-sample MC NEE (M=1). Step 7: Streaming RIS (M=8).
		// Step 8: ReSTIR DI temporal + pairwise-MIS spatial reuse.
		cfg.rtDirectRisCandidates =
			preset.directLighting == IntroDirectLightingMode::StochasticMC ? 1u : 8u;
		cfg.rtDirectRestirEnabled =
			preset.directLighting == IntroDirectLightingMode::ReSTIRDI;
		cfg.radianceCacheEnabled = preset.useSHaRC;
	}

	void drawIntroHybridUI(const IntroHybridUIContext& ctx,
	                       DDGIConfig& ioConfig,
	                       PTDebugQuadConfig& ioDebugQuad,
	                       bool& ioShowDebugSplit,
	                       float& ioDebugCenterScale,
	                       IntroHybridUIActions& outActions)
	{
		outActions = {};
		const bool rtAvailable = ctx.rayTracingAvailable;
		const bool refAvailable = ctx.referenceAvailable;
		const IntroFrameSchedule& currentIntro = ctx.currentSchedule;
		const bool refActive = currentIntro.mode == IntroMode::Reference;

		bool giChanged = false;
		bool stepPresetApplied = false;

		const auto requestSchedule = [&](IntroMode mode, uint8_t step)
		{
			outActions.scheduleChanged = true;
			outActions.requestedMode = mode;
			outActions.requestedStep = std::min(step, kIntroCustomStep);
		};

		const auto selectRealtimeStep = [&](uint8_t step)
		{
			const uint8_t clamped = std::min(step, static_cast<uint8_t>(kIntroStepCount - 1u));
			const IntroStepPreset& preset = introPreset(clamped);
			introApplyStepPresetToConfig(preset, ioConfig);
			giChanged = true;
			stepPresetApplied = true;
			requestSchedule(IntroMode::Realtime, clamped);
		};

		// --- 1. Mode selector: DDGI / RTGI / Reference PT ---
		const int giMode = refActive ? 2 : (ioConfig.rtgiEnabled ? 1 : 0);
		if (ImGui::RadioButton("DDGI (probe GI)", giMode == 0))
		{
			if (ioConfig.rtgiEnabled || refActive || currentIntro.activeStep != kIntroFallbackStep)
			{
				selectRealtimeStep(kIntroFallbackStep);
			}
		}
		ImGui::SameLine();
		if (!rtAvailable) ImGui::BeginDisabled();
		if (ImGui::RadioButton("RTGI (hardware RT)", giMode == 1))
		{
			if (!ioConfig.rtgiEnabled)
			{
				ioConfig.rtgiEnabled = true;
				giChanged = true;
			}
			if (refActive || currentIntro.activeStep < 2u)
			{
				const uint8_t targetStep = (currentIntro.activeStep >= 2u
				                            && currentIntro.activeStep < kIntroStepCount)
					                           ? currentIntro.activeStep
					                           : kIntroDefaultStep;
				selectRealtimeStep(targetStep);
			}
		}
		if (!rtAvailable) ImGui::EndDisabled();
		ImGui::SameLine();
		if (!refAvailable) ImGui::BeginDisabled();
		if (ImGui::RadioButton("Reference PT", giMode == 2))
		{
			if (ioConfig.rtgiEnabled || ioConfig.rtaoEnabled
			    || ioConfig.rtgiReflectionsEnabled || ioConfig.hybridRTDirectLightingEnabled)
			{
				ioConfig.rtgiEnabled = false;
				ioConfig.rtaoEnabled = false;
				ioConfig.rtgiReflectionsEnabled = false;
				ioConfig.hybridRTDirectLightingEnabled = false;
				giChanged = true;
			}
			if (!refActive)
			{
				stepPresetApplied = true;
				requestSchedule(IntroMode::Reference, kIntroCustomStep);
			}
		}
		if (!refAvailable) ImGui::EndDisabled();
		if (!rtAvailable && !refAvailable)
		{
			ImGui::TextDisabled("(RT kernels unavailable)");
		}

		// --- 2. IntroSample Step 0..8 + Custom preset switcher & live telemetry ---
		if (giMode != 2)
		{
			const uint8_t activeStep = std::min(currentIntro.activeStep, kIntroCustomStep);
			const IntroStepPreset& activePreset = introPreset(activeStep);
			const std::string previewLabel(activePreset.label);
			const float buttonWidth = ImGui::GetFrameHeight();
			const float spacing = ImGui::GetStyle().ItemInnerSpacing.x;
			ImGui::SetNextItemWidth(std::max(140.0f, ImGui::CalcItemWidth() - 2.0f * (buttonWidth + spacing)));
			if (ImGui::BeginCombo("##IntroStepCombo", previewLabel.c_str()))
			{
				for (uint8_t step = 0u; step <= kIntroCustomStep; ++step)
				{
					const bool isCustom = (step == kIntroCustomStep);
					const bool stepNeedsRt = !isCustom && step > 0u;
					const bool disabled = isCustom || (stepNeedsRt && !rtAvailable);
					if (disabled) ImGui::BeginDisabled();
					const std::string label(introPreset(step).label);
					const bool selected = (step == activeStep);
					if (ImGui::Selectable(label.c_str(), selected) && !isCustom)
					{
						selectRealtimeStep(step);
					}
					if (selected) ImGui::SetItemDefaultFocus();
					if (disabled) ImGui::EndDisabled();
				}
				ImGui::EndCombo();
			}
			ImGui::SameLine(0.0f, spacing);
			const uint8_t maxNamedStep = rtAvailable ? static_cast<uint8_t>(kIntroStepCount - 1u) : 0u;
			const bool canPrev = activeStep > 0u && activeStep < kIntroStepCount;
			const bool canNext = activeStep < maxNamedStep;
			if (!canPrev) ImGui::BeginDisabled();
			if (ImGui::Button("<##IntroStepPrev", ImVec2(buttonWidth, 0.0f)))
			{
				selectRealtimeStep(static_cast<uint8_t>(activeStep - 1u));
			}
			if (!canPrev) ImGui::EndDisabled();
			ImGui::SameLine(0.0f, spacing);
			if (!canNext) ImGui::BeginDisabled();
			if (ImGui::Button(">##IntroStepNext", ImVec2(buttonWidth, 0.0f)))
			{
				selectRealtimeStep(static_cast<uint8_t>(activeStep + 1u));
			}
			if (!canNext) ImGui::EndDisabled();
			ImGui::SameLine(0.0f, spacing);
			ImGui::TextUnformatted("Hybrid Step");

			std::string suppressed;
			const auto appendSup = [&](IntroSubstitute sub, const char* name)
			{
				if (currentIntro.suppresses(sub))
				{
					if (!suppressed.empty()) suppressed += ',';
					suppressed += name;
				}
			};
			appendSup(IntroSubstitute::CSMShadow, "CSM");
			appendSup(IntroSubstitute::ShadowAtlas, "Atlas");
			appendSup(IntroSubstitute::SSR, "SSR");
			appendSup(IntroSubstitute::GTAO, "GTAO");
			appendSup(IntroSubstitute::FlaxDDGI, "DDGI");
			if (suppressed.empty()) suppressed = "none";
			ImGui::TextDisabled("Schedule: passes=%u | suppressed=%s%s",
			                    currentIntro.passCount(),
			                    suppressed.c_str(),
			                    currentIntro.clampedToFallback ? " (clamped)" : "");
			if (activeStep == 5u)
			{
				ImGui::TextDisabled("Backend: SHaRC cache + split RTGI/Refl + MC Direct");
			}
			else if (activeStep == 6u)
			{
				ImGui::TextDisabled("Backend: SHaRC + Unified Indirect (split-lobe) + MC Direct");
			}
			else if (activeStep == 7u)
			{
				ImGui::TextDisabled("Backend: SHaRC + Unified Indirect + Streaming RIS (M=8)");
			}
			else if (activeStep == 8u)
			{
				ImGui::TextDisabled("Backend: SHaRC + Unified Indirect + ReSTIR DI (temporal+spatial)");
			}
			if (ctx.telemetry.valid)
			{
				ImGui::TextDisabled("Telemetry: diff=%llu spec=%llu | SHaRC=%.1f%% (%llu/%llu ev=%llu)",
				                    static_cast<unsigned long long>(ctx.telemetry.tracedDiffusePixels),
				                    static_cast<unsigned long long>(ctx.telemetry.tracedSpecularPixels),
				                    static_cast<double>(ctx.telemetry.sharcHitRate() * 100.0f),
				                    static_cast<unsigned long long>(ctx.telemetry.sharcHits),
				                    static_cast<unsigned long long>(ctx.telemetry.sharcQueries),
				                    static_cast<unsigned long long>(ctx.telemetry.sharcEvictions));
			}
		}

		// --- 3. Mode-specific controls (manual edits flip named preset -> Custom) ---
		const bool giChangedBeforeManualControls = giChanged;
		if (giMode == 2)
		{
			const ReferenceAccumulatorState& refState = ctx.referenceState;
			if (refState.targetSamples == 0u)
			{
				ImGui::Text("Samples: %u (unbounded)", refState.accumulatedSamples);
			}
			else
			{
				ImGui::Text("Samples: %u / %u%s",
				            refState.accumulatedSamples,
				            refState.targetSamples,
				            refState.converged() ? " (converged)" : "");
			}
			int targetSamples = static_cast<int>(refState.targetSamples);
			if (ImGui::SliderInt("Target Samples (0=inf)", &targetSamples, 0, 1024))
			{
				outActions.referenceTargetSamplesChanged = true;
				outActions.newReferenceTargetSamples = static_cast<uint32_t>(std::max(targetSamples, 0));
			}
			int maxBounces = static_cast<int>(refState.maxBounces);
			if (ImGui::SliderInt("Max Bounces", &maxBounces, 1, 16))
			{
				outActions.referenceMaxBouncesChanged = true;
				outActions.newReferenceMaxBounces = static_cast<uint32_t>(std::clamp(maxBounces, 1, 16));
			}
			if (ImGui::Button("Restart Accumulation"))
			{
				outActions.restartReferenceAccumulation = true;
			}
		}
		else if (giMode == 1)
		{
			if (ImGui::TreeNode("SHaRC & ReSTIR DI Controls"))
			{
				giChanged |= ImGui::Checkbox("Use SHaRC Radiance Cache", &ioConfig.radianceCacheEnabled);
				static constexpr const char* kDirectModes[] = {
					"Raster (CSM)",
					"Stochastic MC (M=1)",
					"Streaming RIS (M=8)",
					"ReSTIR DI (Temporal+Spatial)",
				};
				int directMode = 0;
				if (ioConfig.hybridRTDirectLightingEnabled)
				{
					if (ioConfig.rtDirectRestirEnabled) directMode = 3;
					else if (ioConfig.rtDirectRisCandidates > 1u) directMode = 2;
					else directMode = 1;
				}
				if (ImGui::Combo("Direct Lighting Mode", &directMode, kDirectModes, 4))
				{
					ioConfig.hybridRTDirectLightingEnabled = (directMode > 0);
					ioConfig.rtDirectRestirEnabled = (directMode == 3);
					ioConfig.rtDirectRisCandidates = (directMode == 1) ? 1u : 8u;
					giChanged = true;
				}
				if (ioConfig.hybridRTDirectLightingEnabled)
				{
					int risM = static_cast<int>(std::clamp(ioConfig.rtDirectRisCandidates, 1u, 8u));
					if (ImGui::SliderInt("RIS Candidates (M)", &risM, 1, 8))
					{
						ioConfig.rtDirectRisCandidates = static_cast<uint32_t>(std::clamp(risM, 1, 8));
						giChanged = true;
					}
					if (ioConfig.rtDirectRestirEnabled)
					{
						int maxM = static_cast<int>(std::clamp(ioConfig.rtDirectRestirMaxTemporalM, 1u, 32u));
						if (ImGui::SliderInt("ReSTIR Temporal M", &maxM, 1, 32))
						{
							ioConfig.rtDirectRestirMaxTemporalM = static_cast<uint32_t>(std::clamp(maxM, 1, 32));
							giChanged = true;
						}
						int spatialK = static_cast<int>(std::clamp(ioConfig.rtDirectRestirSpatialNeighbors, 0u, 8u));
						if (ImGui::SliderInt("ReSTIR Spatial Neighbors", &spatialK, 0, 8))
						{
							ioConfig.rtDirectRestirSpatialNeighbors = static_cast<uint32_t>(std::clamp(spatialK, 0, 8));
							giChanged = true;
						}
						if (ioConfig.rtDirectRestirSpatialNeighbors > 0u)
						{
							giChanged |= ImGui::SliderFloat("ReSTIR Spatial Radius (px)",
							                                &ioConfig.rtDirectRestirSpatialRadiusPx,
							                                2.0f, 48.0f, "%.1f");
						}
					}
				}
				ImGui::TreePop();
			}
			if (ctx.drawAdvancedRTGIControls)
			{
				ctx.drawAdvancedRTGIControls(ioConfig, giChanged);
			}
		}
		else
		{
			giChanged |= ImGui::Checkbox("Enable GI", &ioConfig.enabled);
			if (rtAvailable)
			{
				ImGui::SeparatorText("Hybrid RT Direct & AO (non-RTGI mode)");
				giChanged |= ImGui::Checkbox("Stochastic RT Direct Lighting", &ioConfig.hybridRTDirectLightingEnabled);
				if (ioConfig.hybridRTDirectLightingEnabled)
				{
					float sunDeg = glm::degrees(ioConfig.rtSunAngularRadius);
					if (ImGui::SliderFloat("Sun Angular Radius (deg)", &sunDeg, 0.0f, 3.0f, "%.2f"))
					{
						ioConfig.rtSunAngularRadius = glm::radians(sunDeg);
						giChanged = true;
					}
				}
				giChanged |= ImGui::Checkbox("Enable RTAO (replaces GTAO)", &ioConfig.rtaoEnabled);
				if (ioConfig.rtaoEnabled)
				{
					giChanged |= ImGui::SliderFloat("RTAO Radius (m)", &ioConfig.rtaoRadius, 0.5f, 10.0f, "%.1f");
					int rtaoRays = static_cast<int>(ioConfig.rtaoRaysPerPixel);
					if (ImGui::SliderInt("RTAO Rays / Pixel", &rtaoRays, 1, 4))
					{
						ioConfig.rtaoRaysPerPixel = static_cast<uint32_t>(std::max(rtaoRays, 1));
						giChanged = true;
					}
				}
			}
		}

		// Manual toggle edits auto-flip the named step preset to Custom (contracts/intro-diagnostics-ui.md).
		if (!stepPresetApplied && giChanged && !giChangedBeforeManualControls && giMode != 2
		    && currentIntro.activeStep != kIntroCustomStep)
		{
			requestSchedule(IntroMode::Realtime, kIntroCustomStep);
		}
		outActions.ddgiConfigChanged = giChanged;

		// --- 4. In-viewport multi-view DebugView controls (RTXPT + Timberdoodle, no popup windows) ---
		ImGui::SeparatorText("Viewport Debug Views");
		int layoutIdx = ioShowDebugSplit
			? static_cast<int>(ioDebugQuad.layout == DebugViewportLayout::Off
				                   ? DebugViewportLayout::FiveWayInset
				                   : ioDebugQuad.layout)
			: 0;
		if (ImGui::Combo("Viewport Split##PTDebugLayout", &layoutIdx,
		                 kDebugLayoutNames.data(), static_cast<int>(kDebugLayoutNames.size())))
		{
			if (layoutIdx <= 0)
			{
				ioShowDebugSplit = false;
				ioDebugQuad.layout = DebugViewportLayout::Off;
			}
			else
			{
				ioShowDebugSplit = true;
				ioDebugQuad.layout = static_cast<DebugViewportLayout>(layoutIdx);
			}
		}

		// Quick diagnostic presets directly splitting the main viewport.
		const auto applyPreset = [&](DebugViewportLayout layout, std::array<uint32_t, 4> modes)
		{
			ioShowDebugSplit = true;
			ioDebugQuad.layout = layout;
			ioDebugQuad.quadrantModes = modes;
		};
		if (ImGui::Button("G-Buffer 4-Up"))
			applyPreset(DebugViewportLayout::Quad2x2, {0u, 1u, 2u, 3u});
		ImGui::SameLine();
		if (ImGui::Button("RT Signals"))
			applyPreset(DebugViewportLayout::FiveWayInset, {6u, 4u, 5u, 12u});
		ImGui::SameLine();
		if (ImGui::Button("Raw/Denoised"))
			applyPreset(DebugViewportLayout::WipeCompare, {14u, 4u, 15u, 5u});

		if (ImGui::Button("Ref Diff"))
			applyPreset(DebugViewportLayout::Quad2x2, {11u, 17u, 18u, 12u});
		ImGui::SameLine();
		if (ImGui::Button("SHaRC Grid"))
			applyPreset(DebugViewportLayout::Split2Up, {12u, 13u, 4u, 9u});
		ImGui::SameLine();
		if (ImGui::Button("SHaRC Pairs"))
			applyPreset(DebugViewportLayout::Quad2x2, kSharcPairQuadrants);
		ImGui::SameLine();
		if (ImGui::Button("Geo/CSM"))
			applyPreset(DebugViewportLayout::Quad2x2, {20u, 19u, 0u, 7u});

		if (ioShowDebugSplit)
		{
			constexpr int kModeCount = static_cast<int>(kPtDebugModeNames.size());
			ImGui::Indent();
			const DebugViewportLayout activeLayout =
				ioDebugQuad.layout == DebugViewportLayout::Off
					? DebugViewportLayout::FiveWayInset
					: ioDebugQuad.layout;
			const int paneCount = (activeLayout == DebugViewportLayout::Single) ? 1
				: ((activeLayout == DebugViewportLayout::Split2Up
				    || activeLayout == DebugViewportLayout::WipeCompare) ? 2 : 4);
			const char* paneLabels[4] = {
				paneCount == 1 ? "View" : (paneCount == 2 ? "Left" : "Top-Left"),
				paneCount == 2 ? "Right" : "Top-Right",
				"Bottom-Left",
				"Bottom-Right",
			};
			bool usesDiff = false;
			for (int i = 0; i < paneCount; ++i)
			{
				int mode = static_cast<int>(std::min<uint32_t>(ioDebugQuad.quadrantModes[i],
				                                               static_cast<uint32_t>(kModeCount - 1)));
				const std::string comboLabel = std::string(paneLabels[i]) + "##PTDebugQ" + std::to_string(i);
				if (ImGui::Combo(comboLabel.c_str(), &mode, kPtDebugModeNames.data(), kModeCount))
				{
					ioDebugQuad.quadrantModes[i] =
						static_cast<uint32_t>(std::clamp(mode, 0, kModeCount - 1));
				}
				if (mode == 18 || mode == 27 || mode == 34)
				{
					usesDiff = true;
				}
			}
			if (activeLayout == DebugViewportLayout::WipeCompare)
			{
				ImGui::SliderFloat("Wipe Split", &ioDebugQuad.wipePosition, 0.02f, 0.98f, "%.2f");
			}
			else if (activeLayout == DebugViewportLayout::FiveWayInset)
			{
				ImGui::SliderFloat("Center Inset Size", &ioDebugCenterScale, 0.25f, 0.65f, "%.2f");
			}
			ImGui::SliderFloat("Debug Exposure", &ioDebugQuad.exposure, 0.2f, 4.0f, "%.2f");
			if (usesDiff)
			{
				ImGui::SliderFloat("Difference Gain", &ioDebugQuad.diffGain, 1.0f, 16.0f, "%.1fx");
			}
			ImGui::Unindent();
		}

		// --- 5. Timberdoodle Observer Camera (freeze main frustum/culling/CSM, fly detached) ---
		ImGui::SeparatorText("Observer Camera (Timberdoodle)");
		bool observerOn = ctx.observerCameraActive;
		if (ImGui::Checkbox("Detach Observer Camera (F9)", &observerOn))
		{
			outActions.toggleObserverCamera = true;
		}
		if (ctx.observerCameraActive)
		{
			ImGui::SameLine();
			if (ImGui::Button("Snap Main Here"))
			{
				outActions.snapMainCameraToObserver = true;
			}
			ImGui::TextDisabled("Main camera frustum/culling/CSM frozen; WASD flies observer.");
		}
	}
} // namespace demo
