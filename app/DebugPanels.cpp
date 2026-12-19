#include "MinimalLatestApp.h"

void MinimalLatestApp::drawFlaxDebugViewportOverlay(const ImVec2& viewportMin,
                                                            const ImVec2& viewportMax)
{
  if(!m_debugOptions.flaxGIDebugOverlayEnabled
     || m_rendering.referenceControl->getIntroSchedule().mode == demo::IntroMode::Reference
     || m_rendering.giDebug->getDDGIConfig().rtgiEnabled)
  {
    return;
  }
  const demo::FlaxGIDebugViewSet views = m_rendering.giDebug->getFlaxGIDebugViewSet();
  if(!views.isValid())
  {
    return;
  }

  ImDrawList* drawList = ImGui::GetForegroundDrawList(ImGui::GetMainViewport());
  drawList->PushClipRect(viewportMin, viewportMax, true);
  const float viewportWidth = viewportMax.x - viewportMin.x;
  const float tileSize = glm::clamp(viewportWidth * 0.14f, 72.0f, 144.0f);
  const float gap = 5.0f;
  const float atlasWidth = 4.0f * tileSize + 3.0f * gap;
  const ImVec2 origin(viewportMax.x - atlasWidth - 8.0f, viewportMin.y + 8.0f);
  const ImTextureID textureId = static_cast<ImTextureID>(views.textureId);

  for(uint32_t index = 0; index < static_cast<uint32_t>(demo::FlaxGIDebugView::count); ++index)
  {
    if((m_debugOptions.flaxGIDebugViewMask & (1u << index)) == 0u)
    {
      continue;
    }
    const uint32_t column = index % views.columns;
    const uint32_t row = index / views.columns;
    const ImVec2 minimum(origin.x + column * (tileSize + gap),
                         origin.y + row * (tileSize + gap));
    const ImVec2 maximum(minimum.x + tileSize, minimum.y + tileSize);
    const ImVec2 uv0(static_cast<float>(column) / static_cast<float>(views.columns),
                     static_cast<float>(row) / static_cast<float>(views.rows));
    const ImVec2 uv1(static_cast<float>(column + 1u) / static_cast<float>(views.columns),
                     static_cast<float>(row + 1u) / static_cast<float>(views.rows));
    drawList->AddRectFilled(ImVec2(minimum.x - 1.0f, minimum.y - 1.0f),
                            ImVec2(maximum.x + 1.0f, maximum.y + 1.0f), IM_COL32(0, 0, 0, 220));
    drawList->AddImage(textureId, minimum, maximum, uv0, uv1);
    const std::string_view label = demo::flaxGIDebugViewName(static_cast<demo::FlaxGIDebugView>(index));
    drawList->AddRectFilled(minimum, ImVec2(maximum.x, minimum.y + ImGui::GetFontSize() + 4.0f),
                            IM_COL32(0, 0, 0, 175));
    drawList->AddText(ImVec2(minimum.x + 3.0f, minimum.y + 2.0f), IM_COL32_WHITE,
                      std::string(label).c_str());
  }
  drawList->PopClipRect();
}

// Single shared RTGI parameter block (T6.1/T6.2/T6.3). Both the GI panel and any
// other surface call this so the RTGI controls are defined exactly once.
void MinimalLatestApp::drawRTGIConfigUI(demo::DDGIConfig& config, bool& changed)
{
  int scaleIdx = config.rtgiResolutionScale < 0.75f ? 1 : 0;
  const char* scales[] = {"Full (1.0)", "Half (0.5)"};
  if(ImGui::Combo("RTGI Resolution", &scaleIdx, scales, IM_ARRAYSIZE(scales)))
  {
    config.rtgiResolutionScale = scaleIdx == 1 ? 0.5f : 1.0f;
    changed = true;
  }
  int rtgiRays = static_cast<int>(config.rtgiRaysPerPixel);
  if(ImGui::SliderInt("RTGI Rays / Pixel", &rtgiRays, 1, 16))
  {
    config.rtgiRaysPerPixel = static_cast<uint32_t>(std::max(rtgiRays, 1));
    changed = true;
  }
  changed |= ImGui::SliderFloat("RTGI Intensity", &config.rtgiIntensity, 0.1f, 4.0f, "%.2f");
  changed |= ImGui::SliderFloat("RTGI Max Distance", &config.rtgiMaxDistance, 2.0f, 80.0f, "%.1f");
  changed |= ImGui::SliderFloat("RTGI Env Intensity", &config.rtgiEnvironmentIntensity, 0.0f, 3.0f, "%.2f");

  ImGui::SeparatorText("Hybrid RT Direct Lighting (2.B)");
  changed |= ImGui::Checkbox("Stochastic RT Direct (skips CSM/ShadowAtlas)", &config.hybridRTDirectLightingEnabled);
  if(config.hybridRTDirectLightingEnabled)
  {
    float sunDeg = glm::degrees(config.rtSunAngularRadius);
    if(ImGui::SliderFloat("Sun Angular Radius (deg)", &sunDeg, 0.0f, 3.0f, "%.2f"))
    {
      config.rtSunAngularRadius = glm::radians(sunDeg);
      changed = true;
    }
    int sunRays = static_cast<int>(config.rtDirectShadowRaysPerPixel);
    if(ImGui::SliderInt("Direct Sun Shadow Rays / Pixel", &sunRays, 1, 4))
    {
      config.rtDirectShadowRaysPerPixel = static_cast<uint32_t>(std::max(sunRays, 1));
      changed = true;
    }
  }

  ImGui::SeparatorText("Pure HWRT Reflections (1.B)");
  changed |= ImGui::Checkbox("Enable RT Reflections", &config.rtgiReflectionsEnabled);
  if(config.rtgiReflectionsEnabled)
  {
    int reflRays = static_cast<int>(config.rtgiReflectionRaysPerPixel);
    if(ImGui::SliderInt("Reflection Rays / Pixel", &reflRays, 1, 16))
    {
      config.rtgiReflectionRaysPerPixel = static_cast<uint32_t>(std::max(reflRays, 1));
      changed = true;
    }
    changed |= ImGui::SliderFloat("Reflection Roughness Cutoff", &config.rtgiReflectionRoughnessCutoff, 0.0f, 1.0f, "%.2f");
    const auto tileStats = m_rendering.telemetry->getReflectionTileStats();
    if(tileStats.totalTiles > 0u)
    {
      const float activePct = 100.0f * static_cast<float>(tileStats.activeTiles)
        / static_cast<float>(tileStats.totalTiles);
      ImGui::Text("Tile Compaction: %u / %u active (%.1f%% skipped)",
                  tileStats.activeTiles, tileStats.totalTiles, 100.0f - activePct);
    }
  }

  ImGui::SeparatorText("Hit Shading");
  {
    int bounces = static_cast<int>(config.rtgiBounceCount);
    if(ImGui::SliderInt("Bounces (path vertices)", &bounces, 1, 4))
    {
      config.rtgiBounceCount = static_cast<uint32_t>(std::clamp(bounces, 1, 4));
      changed = true;
    }
  }
  changed |= ImGui::Checkbox("Multi-bounce (prev-frame feedback)", &config.rtgiMultiBounce);
  if(config.rtgiMultiBounce)
    changed |= ImGui::SliderFloat("Multi-bounce Intensity", &config.rtgiMultiBounceIntensity, 0.0f, 1.0f, "%.2f");
  changed |= ImGui::Checkbox("Sun Shadow", &config.rtgiSunShadow);
  changed |= ImGui::Checkbox("Local Lights", &config.rtgiLocalLights);
  if(config.rtgiLocalLights)
  {
    int maxLights = static_cast<int>(config.rtgiMaxLocalLights);
    if(ImGui::SliderInt("Max Local Lights", &maxLights, 0, 16))
    {
      config.rtgiMaxLocalLights = static_cast<uint32_t>(std::max(maxLights, 0));
      changed = true;
    }
  }
  changed |= ImGui::Checkbox("Emissive", &config.rtgiEmissive);

  ImGui::SeparatorText("Denoise");
  changed |= ImGui::Checkbox("Temporal Accumulation", &config.rtgiTemporalEnabled);
  if(config.rtgiTemporalEnabled)
  {
    int maxFrames = static_cast<int>(config.rtgiHistoryMaxFrames);
    if(ImGui::SliderInt("History Max Frames", &maxFrames, 1, 64))
    {
      config.rtgiHistoryMaxFrames = static_cast<uint32_t>(std::max(maxFrames, 1));
      changed = true;
    }
  }
  changed |= ImGui::Checkbox("Spatial Filter", &config.rtgiSpatialEnabled);
  if(config.rtgiSpatialEnabled)
  {
    int iters = static_cast<int>(config.rtgiSpatialIterations);
    if(ImGui::SliderInt("Spatial Iterations", &iters, 0, 5))
    {
      config.rtgiSpatialIterations = static_cast<uint32_t>(std::max(iters, 0));
      changed = true;
    }
  }

  const char* debugViews[] = {"Off", "Diffuse raw", "Diffuse resolved", "Reflection raw",
                              "Reflection resolved", "History length", "Hit distance",
                              "Furnace white (E/PI)", "Furnace tinted (E/PI)",
                              "Direct + shadows only", "Indirect (GI) only"};
  int debugView = config.rtgiDebugView;
  if(ImGui::Combo("RTGI Debug View", &debugView, debugViews, IM_ARRAYSIZE(debugViews)))
  {
    config.rtgiDebugView = debugView;
    changed = true;
  }
}

void MinimalLatestApp::drawFlaxDebugUI()
{
  if(!ImGui::Begin("FlaxDebugUI"))
  {
    ImGui::End();
    return;
  }

  demo::DDGIConfig config = m_rendering.giDebug->getDDGIConfig();
  bool configChanged = false;
  bool enabled = config.enabled;
  if(ImGui::Checkbox("Enable GI", &enabled))
  {
    config.enabled = enabled;
    configChanged = true;
  }
  ImGui::SeparatorText("Ray-traced GI (RTGI)");
  configChanged |= ImGui::Checkbox("Enable RTGI (hardware RT)", &config.rtgiEnabled);
  if(config.rtgiEnabled)
  {
    // Shared RTGI parameter block (same implementation as the GI panel, T6.1).
    drawRTGIConfigUI(config, configChanged);
    if(configChanged)
    {
      m_pendingDDGIConfig.defer(config);
    }
    ImGui::End();
    return;
  }

  ImGui::SeparatorText("Software Fallback GI (FlaxGI)");

  ImGui::SeparatorText("Execution Control");
  configChanged |= ImGui::Checkbox("Freeze GI", &config.flaxGIFreeze);
  ImGui::SameLine();
  if(ImGui::Button(config.flaxGISingleStep ? "Full Frame Armed" : "Run Full Frame"))
  {
    config.flaxGISingleStep = true;
    config.flaxGIFreeze = false;
    configChanged = true;
  }
  if(ImGui::Button("Reset Probe History"))
  {
    ++m_debugOptions.flaxGIResetRequestId;
  }

  constexpr demo::FlaxGIDebugStage runnableStages[] = {
    demo::FlaxGIDebugStage::classify,
    demo::FlaxGIDebugStage::initArgs,
    demo::FlaxGIDebugStage::updateInactive,
    demo::FlaxGIDebugStage::traceRays,
    demo::FlaxGIDebugStage::updateDistance,
    demo::FlaxGIDebugStage::updateIrradiance,
  };
  int selectedStage = static_cast<int>(m_debugOptions.flaxGIRunToStage)
                    - static_cast<int>(demo::FlaxGIDebugStage::classify);
  selectedStage = glm::clamp(selectedStage, 0, static_cast<int>(std::size(runnableStages)) - 1);
  const std::string selectedName(demo::flaxGIDebugStageName(runnableStages[selectedStage]));
  if(ImGui::BeginCombo("Stop After Stage", selectedName.c_str()))
  {
    for(int index = 0; index < static_cast<int>(std::size(runnableStages)); ++index)
    {
      const bool selected = index == selectedStage;
      const std::string name(demo::flaxGIDebugStageName(runnableStages[index]));
      if(ImGui::Selectable(name.c_str(), selected))
      {
        m_debugOptions.flaxGIRunToStage = runnableStages[index];
      }
      if(selected) ImGui::SetItemDefaultFocus();
    }
    ImGui::EndCombo();
  }
  if(ImGui::Button("Run To Selected Stage"))
  {
    ++m_debugOptions.flaxGIRunToStageRequestId;
  }

  ImGui::SeparatorText("FlaxGI Parameters");
  configChanged |= ImGui::SliderFloat("Coverage Radius", &config.giDistance, 5.0f, 200.0f, "%.0f");
  configChanged |= ImGui::SliderFloat("Ray Max Distance", &config.maxDistance, 5.0f, 200.0f, "%.0f");
  configChanged |= ImGui::SliderFloat("History Weight", &config.probeHistoryWeight, 0.5f, 0.999f, "%.3f");
  configChanged |= ImGui::SliderFloat("Normal Bias", &config.normalBias, 0.0f, 2.0f, "%.3f");
  configChanged |= ImGui::SliderFloat("View Bias", &config.viewBias, 0.0f, 2.0f, "%.3f");
  configChanged |= ImGui::SliderFloat("Indirect Intensity", &config.indirectLightingIntensity, 0.0f, 5.0f, "%.2f");
  int maxProbes = static_cast<int>(config.maxUpdatedProbesPerFrame);
  if(ImGui::InputInt("Max Probes / Frame", &maxProbes, 64, 256))
  {
    config.maxUpdatedProbesPerFrame = static_cast<uint32_t>(std::max(maxProbes, 0));
    configChanged = true;
  }
  ImGui::TextDisabled("All allocated cascades execute; DDGI Cascade selects their debug draw.");

  configChanged |= ImGui::Checkbox("Request Surface Atlas", &config.enableGlobalSurfaceAtlas);
  ImGui::SameLine();
  ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.2f, 1.0f), "Not Implemented");
  bool disableIBL = config.flaxGIDisableIBL;
  if(ImGui::Checkbox("Disable IBL While Inspecting FlaxGI", &disableIBL))
  {
    config.flaxGIDisableIBL = disableIBL;
    m_debugOptions.flaxGIDisableIBL = disableIBL;
    configChanged = true;
  }

  ImGui::SeparatorText("Probe Visualization");
  ImGui::Checkbox("Visualize FlaxGI Probes", &m_debugOptions.ddgiDebugVisualize);
  ImGui::SliderFloat("Bounce Debug Chroma Boost", &m_debugOptions.flaxGIDebugChromaBoost,
                     1.0f, 2.0f, "%.2f");
  if(m_debugOptions.ddgiDebugVisualize)
  {
    ImGui::SliderFloat("Probe Visualize Scale", &m_debugOptions.flaxGIProbeVisualizationScale,
                       0.1f, 20.0f, "%.2f", ImGuiSliderFlags_Logarithmic);
  }
  const int maximumDebugCascade =
    std::max(static_cast<int>(config.maxCascades) - 1, 0);
  ImGui::SliderInt("DDGI Cascade (-1 = All)",
                   &m_debugOptions.ddgiDebugCascadeIndex, -1, maximumDebugCascade);
  ImGui::Checkbox("Only Active Probes", &m_debugOptions.ddgiDebugActiveProbes);
  ImGui::Checkbox("DDGI Probe State", &m_debugOptions.ddgiDebugProbeState);
  ImGui::Checkbox("Surface Atlas Coverage", &m_debugOptions.ddgiDebugSurfaceAtlasCoverage);

  ImGui::SeparatorText("Viewport Debug Tiles");
  ImGui::Checkbox("Overlay On Main Viewport", &m_debugOptions.flaxGIDebugOverlayEnabled);
  ImGui::SliderFloat("SDF Z Slice", &m_debugOptions.flaxGIDebugSDFSlice, 0.0f, 1.0f, "%.3f");
  ImGui::SliderFloat("Debug Exposure", &m_debugOptions.flaxGIDebugExposure, 0.05f, 8.0f, "%.2f",
                     ImGuiSliderFlags_Logarithmic);
  ImGui::InputInt("Probe Irradiance Page", &m_debugOptions.flaxGIProbeOverviewPage, 1, 4);
  m_debugOptions.flaxGIProbeOverviewPage =
    std::max(m_debugOptions.flaxGIProbeOverviewPage, 0);
  ImGui::TextDisabled(
    "Green Distance/State tiles are semantic state colors; bounce RGB is shown in "
    "Trace Radiance / Probe Irradiance.");
  for(uint32_t index = 0; index < static_cast<uint32_t>(demo::FlaxGIDebugView::count); ++index)
  {
    bool visible = (m_debugOptions.flaxGIDebugViewMask & (1u << index)) != 0u;
    const std::string label(demo::flaxGIDebugViewName(static_cast<demo::FlaxGIDebugView>(index)));
    if(ImGui::Checkbox(label.c_str(), &visible))
    {
      if(visible) m_debugOptions.flaxGIDebugViewMask |= (1u << index);
      else m_debugOptions.flaxGIDebugViewMask &= ~(1u << index);
    }
  }

  ImGui::SeparatorText("Stage Validation");
  const demo::FlaxGIDebugSnapshot snapshot = m_rendering.giDebug->getFlaxGIDebugSnapshot();
  ImGui::Text("Distance Moments: v%u, normalized E[d] / E[d^2]",
              snapshot.distanceMomentSchemaVersion);
  ImGui::Text("Spacing / Horizon: %.3f / %.3f", snapshot.probeSpacing,
              snapshot.distanceMomentHorizon);
  ImGui::Text("SDF Voxel / Ray Start / Self Hit: %.4f / %.4f / %.4f",
              snapshot.sdfVoxelSize, snapshot.traceRayStartOffset,
              snapshot.selfHitThreshold);
  ImGui::Text("Visibility Floor: %.3f", snapshot.minimumVisibility);
  ImGui::Separator();
  for(uint32_t index = 0; index < static_cast<uint32_t>(demo::FlaxGIDebugStage::count); ++index)
  {
    const demo::FlaxGIDebugStage stage = static_cast<demo::FlaxGIDebugStage>(index);
    const demo::FlaxGIDebugStageStatus& status = snapshot.stages[index];
    const ImVec4 color = status.state == demo::FlaxGIDebugStageState::valid
      ? ImVec4(0.35f, 0.95f, 0.45f, 1.0f)
      : status.state == demo::FlaxGIDebugStageState::invalid
        || status.state == demo::FlaxGIDebugStageState::blocked
        ? ImVec4(1.0f, 0.35f, 0.3f, 1.0f)
        : status.state == demo::FlaxGIDebugStageState::notImplemented
          ? ImVec4(1.0f, 0.55f, 0.2f, 1.0f)
          : ImVec4(0.75f, 0.8f, 0.9f, 1.0f);
    const std::string stageName(demo::flaxGIDebugStageName(stage));
    const std::string stateName(demo::flaxGIDebugStageStateName(status.state));
    ImGui::TextColored(color, "%02u %-24s %s", index + 1u, stageName.c_str(), stateName.c_str());
    if(!status.reason.empty())
    {
      ImGui::Indent();
      ImGui::TextWrapped("%.*s", static_cast<int>(status.reason.size()), status.reason.data());
      ImGui::Unindent();
    }
  }

  const demo::FlaxGIDebugTelemetry& telemetry = snapshot.telemetry;
  ImGui::SeparatorText("GPU Telemetry");
  if(telemetry.gpuReadbackValid)
  {
    ImGui::Text("Source Frame: %llu", static_cast<unsigned long long>(telemetry.sourceFrame));
    ImGui::TextColored(telemetry.activeProbeCountValid ? ImVec4(0.35f, 0.95f, 0.45f, 1.0f)
                                                       : ImVec4(1.0f, 0.35f, 0.3f, 1.0f),
                       "Active Probes: %u (%s)", telemetry.classifiedActiveProbeCount,
                       telemetry.activeProbeCountValid ? "Valid" : "Classify Failed");
    ImGui::Text("Trace Dispatch: %u,%u,%u", telemetry.actualDispatch.trace.x,
                telemetry.actualDispatch.trace.y, telemetry.actualDispatch.trace.z);
    ImGui::Text("Distance Dispatch: %u,%u,%u", telemetry.actualDispatch.distance.x,
                telemetry.actualDispatch.distance.y, telemetry.actualDispatch.distance.z);
    ImGui::Text("Irradiance Dispatch: %u,%u,%u", telemetry.actualDispatch.irradiance.x,
                telemetry.actualDispatch.irradiance.y, telemetry.actualDispatch.irradiance.z);
    ImGui::TextColored(telemetry.indirectArgsValid ? ImVec4(0.35f, 0.95f, 0.45f, 1.0f)
                                                    : ImVec4(1.0f, 0.35f, 0.3f, 1.0f),
                       "Indirect Args: %s", telemetry.indirectArgsValid ? "Valid" : "Mismatch");
  }
  else
  {
    ImGui::TextDisabled("GPU telemetry is pending the first completed readback frame.");
  }

  const char* lightingModes[] = {"Off", "Irradiance", "No Visibility", "Diffuse Term", "Gate State", "Atlas Direct"};
  ImGui::Combo("Lighting Debug", &m_debugOptions.flaxGIDebugMode,
               lightingModes, IM_ARRAYSIZE(lightingModes));
  ImGui::SliderFloat("Lighting Debug Scale", &m_debugOptions.flaxGIDebugScale, 0.01f, 10.0f, "%.2f");

  if(configChanged)
  {
    m_pendingDDGIConfig.defer(config);
  }
  ImGui::End();
}

void MinimalLatestApp::drawObserverCameraFrustumOverlay(ImDrawList* drawList,
                                                               const ImVec2& viewportMin,
                                                               const ImVec2& viewportMax) const
{
  if(drawList == nullptr || !m_observerCameraActive)
  {
    return;
  }
  const float vpW = viewportMax.x - viewportMin.x;
  const float vpH = viewportMax.y - viewportMin.y;
  if(vpW <= 16.0f || vpH <= 16.0f)
  {
    return;
  }
  // Project world points using the live observer camera's viewProjection into viewport pixel space.
  const glm::mat4 obsVP = m_cameraUniforms.unjitteredViewProjection;
  const auto projectPoint = [&](const glm::vec3& world, ImVec2& outScreen) -> bool
  {
    const glm::vec4 clip = obsVP * glm::vec4(world, 1.0f);
    if(clip.w <= 1e-4f)
    {
      return false;
    }
    const glm::vec3 ndc = glm::vec3(clip) / clip.w;
    if(ndc.z < -0.1f || ndc.z > 1.1f)
    {
      return false;
    }
    const float u = ndc.x * 0.5f + 0.5f;
    const float v = 0.5f - ndc.y * 0.5f;
    outScreen = ImVec2(viewportMin.x + u * vpW, viewportMin.y + v * vpH);
    return true;
  };

  // Reconstruct the frozen main camera's 8 frustum corners (reversed-Z: near=1, far=0; clamp far
  // to a readable inspection depth ~35m along each corner ray so the wireframe stays crisp).
  const glm::mat4 frozenInvVP = m_frozenMainCameraUniforms.unjitteredInverseViewProjection;
  const glm::vec3 frozenPos = m_frozenMainCameraUniforms.cameraPosition;
  std::array<glm::vec3, 8> corners{};
  static constexpr float kSignX[4] = {-1.0f, 1.0f, 1.0f, -1.0f};
  static constexpr float kSignY[4] = {-1.0f, -1.0f, 1.0f, 1.0f};
  for(int i = 0; i < 4; ++i)
  {
    glm::vec4 nearW = frozenInvVP * glm::vec4(kSignX[i], kSignY[i], 1.0f, 1.0f);
    glm::vec4 farW  = frozenInvVP * glm::vec4(kSignX[i], kSignY[i], 0.005f, 1.0f);
    nearW /= std::max(std::abs(nearW.w), 1e-6f);
    farW  /= std::max(std::abs(farW.w), 1e-6f);
    const glm::vec3 dir = glm::normalize(glm::vec3(farW) - frozenPos);
    corners[i]     = frozenPos + dir * 0.35f;
    corners[i + 4] = frozenPos + dir * std::min(glm::length(glm::vec3(farW) - frozenPos), 30.0f);
  }

  static constexpr int kEdges[12][2] = {
    {0,1},{1,2},{2,3},{3,0},
    {4,5},{5,6},{6,7},{7,4},
    {0,4},{1,5},{2,6},{3,7},
  };
  const ImU32 frustumCol = IM_COL32(45, 220, 255, 225);
  for(const auto& e : kEdges)
  {
    ImVec2 p0, p1;
    if(projectPoint(corners[e[0]], p0) && projectPoint(corners[e[1]], p1))
    {
      drawList->AddLine(p0, p1, frustumCol, 2.0f);
    }
  }
  ImVec2 originPx, fwdPx;
  const glm::mat4 frozenInvView = glm::inverse(m_frozenMainCameraUniforms.view);
  const glm::vec3 frozenFwd = glm::normalize(-glm::vec3(frozenInvView[2]));
  if(projectPoint(frozenPos, originPx))
  {
    drawList->AddCircleFilled(originPx, 6.0f, IM_COL32(255, 225, 45, 245));
    drawList->AddCircle(originPx, 8.0f, IM_COL32(0, 0, 0, 220), 0, 1.5f);
    if(projectPoint(frozenPos + frozenFwd * 2.5f, fwdPx))
    {
      drawList->AddLine(originPx, fwdPx, IM_COL32(255, 140, 30, 245), 2.5f);
    }
  }

  // Top-center banner inside viewport reminding user Observer Camera is active.
  const char* banner = "OBSERVER CAMERA (F9 to return) | Main Culling & CSM Frustum Frozen";
  const ImVec2 sz = ImGui::CalcTextSize(banner);
  const float bx = (viewportMin.x + viewportMax.x - sz.x) * 0.5f - 10.0f;
  const float by = viewportMin.y + 8.0f;
  drawList->AddRectFilled(ImVec2(bx, by), ImVec2(bx + sz.x + 20.0f, by + sz.y + 8.0f),
                          IM_COL32(18, 90, 130, 215), 4.0f);
  drawList->AddRect(ImVec2(bx, by), ImVec2(bx + sz.x + 20.0f, by + sz.y + 8.0f),
                    IM_COL32(70, 225, 255, 235), 4.0f, 0, 1.5f);
  drawList->AddText(ImVec2(bx + 10.0f, by + 4.0f), IM_COL32(255, 255, 255, 255), banner);
}

void MinimalLatestApp::drawPTDebugSplitViewport(ImDrawList* drawList,
                                                       const ImVec2& viewportMin,
                                                       const ImVec2& viewportMax,
                                                       ImTextureID ptTextureId)
{
  if(drawList == nullptr)
  {
    return;
  }
  const float viewportW = viewportMax.x - viewportMin.x;
  const float viewportH = viewportMax.y - viewportMin.y;
  if(viewportW <= 16.0f || viewportH <= 16.0f)
  {
    return;
  }

  const ImVec2 viewportMid((viewportMin.x + viewportMax.x) * 0.5f,
                           (viewportMin.y + viewportMax.y) * 0.5f);
  const demo::rhi::Extent2D renderExt = m_rendering.displayControl->getDisplayExtent();
  const float renderAspect = (renderExt.width > 0u && renderExt.height > 0u)
      ? static_cast<float>(renderExt.width) / static_cast<float>(renderExt.height)
      : (viewportW / viewportH);

  const auto aspectFitRect = [&](const ImVec2& boxMin, const ImVec2& boxMax,
                                 ImVec2& outMin, ImVec2& outMax)
  {
    const float boxW = std::max(boxMax.x - boxMin.x, 1.0f);
    const float boxH = std::max(boxMax.y - boxMin.y, 1.0f);
    float fitW = boxW;
    float fitH = fitW / renderAspect;
    if(fitH > boxH)
    {
      fitH = boxH;
      fitW = fitH * renderAspect;
    }
    const float cx = (boxMin.x + boxMax.x) * 0.5f;
    const float cy = (boxMin.y + boxMax.y) * 0.5f;
    outMin = ImVec2(cx - fitW * 0.5f, cy - fitH * 0.5f);
    outMax = ImVec2(cx + fitW * 0.5f, cy + fitH * 0.5f);
  };

  const auto drawCornerBadge = [&](const ImVec2& anchor, bool rightAlign, bool bottomAlign, const char* text)
  {
    const ImVec2 textSize = ImGui::CalcTextSize(text);
    const float padX = 6.0f;
    const float padY = 3.0f;
    const float boxW = textSize.x + padX * 2.0f;
    const float boxH = textSize.y + padY * 2.0f;
    const float x = rightAlign ? (anchor.x - boxW - 8.0f) : (anchor.x + 8.0f);
    const float y = bottomAlign ? (anchor.y - boxH - 8.0f) : (anchor.y + 8.0f);
    drawList->AddRectFilled(ImVec2(x, y), ImVec2(x + boxW, y + boxH), IM_COL32(0, 0, 0, 185), 3.0f);
    drawList->AddText(ImVec2(x + padX, y + padY), IM_COL32(240, 240, 240, 245), text);
  };

  const uint32_t activeSignals = m_rendering.referenceControl->getActivePTDebugSignalMask();
  const auto paneLabel = [&](uint32_t m) -> std::string
  {
    std::string label(demo::introDebugModeName(m));
    if(demo::introDebugModeInactive(m, activeSignals))
    {
      label += " (inactive)";
    }
    return label;
  };

  drawList->AddRectFilled(viewportMin, viewportMax, IM_COL32(14, 14, 18, 255));

  const demo::ImGuiRhiRenderer::TextureID quadTexId = m_rendering.referenceControl->getPTDebugQuadTextureId();
  const demo::DebugViewportLayout layout =
      m_ptDebugQuadConfig.layout == demo::DebugViewportLayout::Off
          ? demo::DebugViewportLayout::FiveWayInset
          : m_ptDebugQuadConfig.layout;
  const ImU32 dividerCol = IM_COL32(255, 255, 255, 92);

  if(layout == demo::DebugViewportLayout::Single)
  {
    if(quadTexId != 0u)
    {
      drawList->AddImage(static_cast<ImTextureID>(quadTexId), viewportMin, viewportMax);
    }
    drawCornerBadge(ImVec2(viewportMin.x, viewportMin.y), false, false,
                    paneLabel(m_ptDebugQuadConfig.quadrantModes[0]).c_str());
    return;
  }

  if(layout == demo::DebugViewportLayout::Split2Up)
  {
    if(quadTexId != 0u)
    {
      ImVec2 lMin, lMax, rMin, rMax;
      aspectFitRect(viewportMin, ImVec2(viewportMid.x, viewportMax.y), lMin, lMax);
      aspectFitRect(ImVec2(viewportMid.x, viewportMin.y), viewportMax, rMin, rMax);
      drawList->AddImage(static_cast<ImTextureID>(quadTexId), lMin, lMax,
                         ImVec2(0.0f, 0.0f), ImVec2(0.5f, 1.0f));
      drawList->AddImage(static_cast<ImTextureID>(quadTexId), rMin, rMax,
                         ImVec2(0.5f, 0.0f), ImVec2(1.0f, 1.0f));
    }
    drawList->AddLine(ImVec2(viewportMid.x, viewportMin.y), ImVec2(viewportMid.x, viewportMax.y),
                      dividerCol, 1.5f);
    drawCornerBadge(ImVec2(viewportMin.x, viewportMin.y), false, false,
                    paneLabel(m_ptDebugQuadConfig.quadrantModes[0]).c_str());
    drawCornerBadge(ImVec2(viewportMax.x, viewportMin.y), true, false,
                    paneLabel(m_ptDebugQuadConfig.quadrantModes[1]).c_str());
    return;
  }

  if(layout == demo::DebugViewportLayout::WipeCompare)
  {
    if(quadTexId != 0u)
    {
      drawList->AddImage(static_cast<ImTextureID>(quadTexId), viewportMin, viewportMax);
    }
    const float wipeX = viewportMin.x + viewportW * std::clamp(m_ptDebugQuadConfig.wipePosition, 0.0f, 1.0f);
    drawList->AddLine(ImVec2(wipeX, viewportMin.y), ImVec2(wipeX, viewportMax.y),
                      IM_COL32(255, 220, 70, 240), 2.0f);
    drawList->AddCircleFilled(ImVec2(wipeX, viewportMid.y), 7.0f, IM_COL32(255, 220, 70, 240));
    drawList->AddCircle(ImVec2(wipeX, viewportMid.y), 7.0f, IM_COL32(0, 0, 0, 220), 0, 1.5f);
    drawCornerBadge(ImVec2(viewportMin.x, viewportMin.y), false, false,
                    ("L: " + paneLabel(m_ptDebugQuadConfig.quadrantModes[0])).c_str());
    drawCornerBadge(ImVec2(viewportMax.x, viewportMin.y), true, false,
                    ("R: " + paneLabel(m_ptDebugQuadConfig.quadrantModes[1])).c_str());
    return;
  }

  // Quad2x2 and FiveWayInset: 4 outer aspect-fitted quadrants.
  const ImVec2 quadBoxMin[4] = {
    ImVec2(viewportMin.x, viewportMin.y),
    ImVec2(viewportMid.x, viewportMin.y),
    ImVec2(viewportMin.x, viewportMid.y),
    ImVec2(viewportMid.x, viewportMid.y),
  };
  const ImVec2 quadBoxMax[4] = {
    ImVec2(viewportMid.x, viewportMid.y),
    ImVec2(viewportMax.x, viewportMid.y),
    ImVec2(viewportMid.x, viewportMax.y),
    ImVec2(viewportMax.x, viewportMax.y),
  };
  const ImVec2 quadUv0[4] = {
    ImVec2(0.0f, 0.0f), ImVec2(0.5f, 0.0f), ImVec2(0.0f, 0.5f), ImVec2(0.5f, 0.5f),
  };
  const ImVec2 quadUv1[4] = {
    ImVec2(0.5f, 0.5f), ImVec2(1.0f, 0.5f), ImVec2(0.5f, 1.0f), ImVec2(1.0f, 1.0f),
  };
  if(quadTexId != 0u)
  {
    for(int q = 0; q < 4; ++q)
    {
      ImVec2 imgMin, imgMax;
      aspectFitRect(quadBoxMin[q], quadBoxMax[q], imgMin, imgMax);
      drawList->AddImage(static_cast<ImTextureID>(quadTexId), imgMin, imgMax, quadUv0[q], quadUv1[q]);
    }
  }

  drawList->AddLine(ImVec2(viewportMid.x, viewportMin.y), ImVec2(viewportMid.x, viewportMax.y), dividerCol, 1.0f);
  drawList->AddLine(ImVec2(viewportMin.x, viewportMid.y), ImVec2(viewportMax.x, viewportMid.y), dividerCol, 1.0f);

  drawCornerBadge(ImVec2(viewportMin.x, viewportMin.y), false, false, paneLabel(m_ptDebugQuadConfig.quadrantModes[0]).c_str());
  drawCornerBadge(ImVec2(viewportMax.x, viewportMin.y), true,  false, paneLabel(m_ptDebugQuadConfig.quadrantModes[1]).c_str());
  drawCornerBadge(ImVec2(viewportMin.x, viewportMax.y), false, true,  paneLabel(m_ptDebugQuadConfig.quadrantModes[2]).c_str());
  drawCornerBadge(ImVec2(viewportMax.x, viewportMax.y), true,  true,  paneLabel(m_ptDebugQuadConfig.quadrantModes[3]).c_str());

  if(layout == demo::DebugViewportLayout::Quad2x2)
  {
    return;
  }

  // FiveWayInset: aspect-fitted live FinalColor output centered over the 4 quadrants.
  const ImVec2 maxInsetMin(viewportMid.x - viewportW * m_ptDebugCenterScale * 0.5f,
                           viewportMid.y - viewportH * m_ptDebugCenterScale * 0.5f);
  const ImVec2 maxInsetMax(viewportMid.x + viewportW * m_ptDebugCenterScale * 0.5f,
                           viewportMid.y + viewportH * m_ptDebugCenterScale * 0.5f);
  ImVec2 insetMin, insetMax;
  aspectFitRect(maxInsetMin, maxInsetMax, insetMin, insetMax);

  drawList->AddRectFilled(ImVec2(insetMin.x - 4.0f, insetMin.y - 4.0f),
                          ImVec2(insetMax.x + 4.0f, insetMax.y + 4.0f),
                          IM_COL32(0, 0, 0, 200), 6.0f);
  if(ptTextureId != ImTextureID{})
  {
    drawList->AddImage(ptTextureId, insetMin, insetMax);
  }
  drawList->AddRect(insetMin, insetMax, IM_COL32(255, 72, 82, 240), 4.0f, 0, 2.5f);

  const demo::IntroFrameSchedule introSched = m_rendering.referenceControl->getIntroSchedule();
  std::string centerLabel;
  if(introSched.mode == demo::IntroMode::Reference)
  {
    const demo::ReferenceAccumulatorState st = m_rendering.referenceControl->getIntroReferenceState();
    centerLabel = "Reference PT (" + std::to_string(st.accumulatedSamples) + "/"
                + (st.targetSamples == 0u ? std::string("inf") : std::to_string(st.targetSamples)) + ")";
  }
  else
  {
    centerLabel = "PT Result | " + std::string(demo::introPreset(introSched.activeStep).label);
  }
  const ImVec2 lblSize = ImGui::CalcTextSize(centerLabel.c_str());
  drawList->AddRectFilled(ImVec2(insetMin.x + 6.0f, insetMin.y + 6.0f),
                          ImVec2(insetMin.x + 18.0f + lblSize.x, insetMin.y + 12.0f + lblSize.y),
                          IM_COL32(0, 0, 0, 185), 3.0f);
  drawList->AddText(ImVec2(insetMin.x + 12.0f, insetMin.y + 9.0f),
                    IM_COL32(255, 255, 255, 250), centerLabel.c_str());
}
void MinimalLatestApp::drawCSMDebugPanel()
{
  if(ImGui::CollapsingHeader("CSM Shadows"))
  {
    ImGui::Indent();

    ImGui::Checkbox("Show Cascade Frustums", &m_showShadowCascades);

    if(m_showShadowCascades)
    {
      static const char* cascadeNames[] = {
        "All Cascades", "Cascade 0 (Near)", "Cascade 1", "Cascade 2", "Cascade 3 (Far)"
      };
      ImGui::Combo("Cascade Filter", &m_cascadeIndex, cascadeNames, 5);

      ImGui::Checkbox("Cascade Overlay (Screen)", &m_cascadeOverlayMode);
      if(m_cascadeOverlayMode)
      {
        ImGui::SliderFloat("Overlay Alpha", &m_cascadeOverlayAlpha, 0.1f, 0.5f);
      }
    }

    // Display split distances from shadow uniforms
    const shaderio::ShadowUniforms* shadowData = m_rendering.shadowDebug->getShadowUniformsData();
    if(shadowData != nullptr)
    {
      ImGui::Separator();
      ImGui::Text("Cascade Split Distances:");
      const glm::vec4& splits = shadowData->cascadeSplitDistances;
      ImGui::Text("  C0: %.2f", splits.x);
      ImGui::Text("  C1: %.2f", splits.y);
      ImGui::Text("  C2: %.2f", splits.z);
      ImGui::Text("  C3: %.2f", splits.w);
      ImGui::Text("  Resolution: %d", m_rendering.shadowDebug->getCascadeResolution());
    }

    ImGui::Unindent();
  }
}

void MinimalLatestApp::updateRuntimeProfiler()
{
  try
  {
    auto snapshot = renderProfileSnapshot();
    for(size_t i = 0; i < snapshot.gpuPassDurationsMs.size(); ++i)
      if(!demo::RenderTelemetry::available(snapshot, i))
        snapshot.gpuPassDurationsMs[i] = 0.0;
    if(snapshot.passNames.empty())
    {
      return;
    }

    static constexpr size_t kMaxReasonableProfilePassCount = 256;
    const size_t safePassCount = std::min({
        snapshot.passNames.size(),
        snapshot.cpuPassDurationsMs.size(),
        snapshot.gpuPassDurationsMs.size(),
        kMaxReasonableProfilePassCount,
    });
    if(safePassCount == 0)
    {
      return;
    }

    static constexpr std::array<uint32_t, 8> kTaskColors = {
        legit::Colors::peterRiver,
        legit::Colors::emerald,
        legit::Colors::sunFlower,
        legit::Colors::carrot,
        legit::Colors::amethyst,
        legit::Colors::alizarin,
        legit::Colors::clouds,
        legit::Colors::turqoise,
    };

    auto buildTasks = [](const std::vector<std::string>& passNames,
                         const std::vector<double>& durationsMs,
                         size_t count,
                         const std::array<uint32_t, 8>& colors,
                         std::vector<legit::ProfilerTask>& outTasks) {
      outTasks.clear();
      outTasks.reserve(count);

      double cursorSeconds = 0.0;
      for(size_t i = 0; i < count; ++i)
      {
        const double durationSeconds = std::max(0.0, durationsMs[i]) * 1e-3;
        if(durationSeconds <= 0.0)
        {
          continue;
        }

        legit::ProfilerTask task{};
        task.startTime = cursorSeconds;
        task.endTime = cursorSeconds + durationSeconds;
        task.name = passNames[i];
        task.color = colors[i % colors.size()];
        outTasks.push_back(task);
        cursorSeconds = task.endTime;
      }
    };

    buildTasks(snapshot.passNames, snapshot.cpuPassDurationsMs, safePassCount, kTaskColors, m_cpuProfilerTasks);
    buildTasks(snapshot.passNames, snapshot.gpuPassDurationsMs, safePassCount, kTaskColors, m_gpuProfilerTasks);

    m_cpuProfilerGraph.LoadFrameData(m_cpuProfilerTasks.data(), m_cpuProfilerTasks.size());
    if(snapshot.gpuValid)
    {
      m_gpuProfilerGraph.LoadFrameData(m_gpuProfilerTasks.data(), m_gpuProfilerTasks.size());
    }
    else
    {
      m_gpuProfilerGraph.LoadFrameData(nullptr, 0);
    }

    m_runtimeProfilerInitialized = true;
  }
  catch(const std::bad_alloc&)
  {
    m_cpuProfilerTasks.clear();
    m_gpuProfilerTasks.clear();
    m_cpuProfilerGraph.LoadFrameData(nullptr, 0);
    m_gpuProfilerGraph.LoadFrameData(nullptr, 0);
    m_runtimeProfilerInitialized = false;
    m_runtimeProfilerDisabled = true;
    LOGE("Runtime profiler disabled after allocation failure");
  }
}

void MinimalLatestApp::drawRuntimeProfilerPanel()
{
  if(m_runtimeProfilerDisabled)
  {
    ImGui::TextUnformatted("Runtime Profiler: disabled after allocation failure.");
    return;
  }

  if(!m_runtimeProfilerInitialized)
  {
    ImGui::TextUnformatted("Runtime Profiler: waiting for frame timings...");
    return;
  }

  ImGui::SeparatorText("Runtime Profiler");
  const float maxFrameTime = std::max(1.0f / 30.0f, ImGui::GetIO().DeltaTime * 1.5f);
  const float availableWidth = ImGui::GetContentRegionAvail().x;
  const int legendWidth = 220;
  const int graphWidth = std::max(120, static_cast<int>(availableWidth) - legendWidth);

  ImGui::TextUnformatted("CPU Pass Timeline");
  m_cpuProfilerGraph.useColoredLegendText = true;
  m_cpuProfilerGraph.frameWidth = 3;
  m_cpuProfilerGraph.frameSpacing = 1;
  m_cpuProfilerGraph.RenderTimings(graphWidth, legendWidth, 140, 0, maxFrameTime);

  ImGui::Spacing();
  ImGui::TextUnformatted("GPU Pass Timeline");
  m_gpuProfilerGraph.useColoredLegendText = true;
  m_gpuProfilerGraph.frameWidth = 3;
  m_gpuProfilerGraph.frameSpacing = 1;
  m_gpuProfilerGraph.RenderTimings(graphWidth, legendWidth, 140, 0, maxFrameTime);
}
