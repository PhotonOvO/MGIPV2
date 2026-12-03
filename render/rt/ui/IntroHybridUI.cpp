#include "IntroHybridUI.h"

#include <glm/trigonometric.hpp>
#include <imgui.h>

#include <algorithm>
#include <array>
#include <string>

namespace demo
{
	namespace
	{
		constexpr std::array<const char*, 13u> kPtDebugModeNames = {
			"0: Depth",
			"1: World Normal",
			"2: Albedo",
			"3: Roughness / Metallic",
			"4: RTGI Irradiance",
			"5: RT Reflections",
			"6: RT Direct Diffuse",
			"7: Motion Vectors",
			"8: Material AO",
			"9: History Length",
			"10: RT Direct Specular",
			"11: Scene HDR",
			"12: SHaRC Cache",
		};
	} // namespace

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
					                           : 4u;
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

		// --- 4. 13-entry registry-driven debug view controls ---
		ImGui::Checkbox("PT Debug 5-Viewport Split", &ioShowDebugSplit);
		if (ioShowDebugSplit)
		{
			constexpr int kModeCount = static_cast<int>(kPtDebugModeNames.size());
			ImGui::Indent();
			if (ImGui::Button("G-Buffer 4-Up"))
			{
				ioDebugQuad.quadrantModes = {0u, 1u, 2u, 3u};
			}
			ImGui::SameLine();
			if (ImGui::Button("RT Signals 4-Up"))
			{
				ioDebugQuad.quadrantModes = {6u, 4u, 5u, 12u};
			}
			const char* cornerLabels[4] = {"Top-Left", "Top-Right", "Bottom-Left", "Bottom-Right"};
			for (int i = 0; i < 4; ++i)
			{
				int mode = static_cast<int>(std::min<uint32_t>(ioDebugQuad.quadrantModes[i],
				                                               static_cast<uint32_t>(kModeCount - 1)));
				const std::string comboLabel = std::string(cornerLabels[i]) + "##PTDebugQ" + std::to_string(i);
				if (ImGui::Combo(comboLabel.c_str(), &mode, kPtDebugModeNames.data(), kModeCount))
				{
					ioDebugQuad.quadrantModes[i] =
						static_cast<uint32_t>(std::clamp(mode, 0, kModeCount - 1));
				}
			}
			ImGui::SliderFloat("Center PT Size", &ioDebugCenterScale, 0.25f, 0.65f, "%.2f");
			ImGui::SliderFloat("Debug Exposure", &ioDebugQuad.exposure, 0.2f, 4.0f, "%.2f");
			ImGui::Unindent();
		}
	}
} // namespace demo
