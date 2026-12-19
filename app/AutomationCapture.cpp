#include "MinimalLatestApp.h"

void MinimalLatestApp::waitForAutomationCaptureHandshake(
    const char* forcedMarker, const char* phase)
{
#if defined(MGIF_EDITOR_LIVE_REPLAY)
  if(m_editorLiveEnabled && forcedMarker == nullptr)
  {
    return;
  }
#endif
  if(!isAutomationCaptureSyncEnabled() || !m_automationStarted || m_automationComplete)
  {
    return;
  }

  const char* boundary = forcedMarker != nullptr
      ? forcedMarker
      : automationCaptureHandshakeMarkerForFrame(m_automationFrame);
  if(boundary == nullptr)
  {
    return;
  }

  const bool visualNormalRendered =
      m_editorVisualEnabled && std::string_view(boundary) == "normal-rendered";
  const bool visualPostRenderBoundary =
      m_editorVisualEnabled &&
      (visualNormalRendered ||
       std::string_view(boundary) == "control-rendered" ||
       std::string_view(boundary) == "control-presented");
  const bool visualScreenshotBoundary =
      m_editorVisualEnabled &&
      (visualPostRenderBoundary ||
       std::string_view(boundary) == "arm-settled" ||
       std::string_view(boundary) == "settled" ||
       std::string_view(boundary) == "control-still" ||
       std::string_view(boundary) == "control-rendered" ||
       std::string_view(boundary) == "control-presented");
#if defined(MGIF_EDITOR_LIVE_REPLAY)
  const bool liveScreenshotBoundary =
      m_editorLiveEnabled && forcedMarker != nullptr;
#else
  constexpr bool liveScreenshotBoundary = false;
#endif
  const bool visualFrameBinding =
      visualScreenshotBoundary || liveScreenshotBoundary ||
      (m_editorVisualEnabled &&
       (std::string_view(boundary) == "arm-settled" ||
        std::string_view(boundary) == "settled"));
  const char* handshakePhase = visualPostRenderBoundary
      ? "post-render"
      : (phase != nullptr && phase[0] != '\0'
      ? phase
      : "pre-render");

  if(visualScreenshotBoundary || liveScreenshotBoundary)
  {
    // Drain the backend before every visual screenshot fence so the state and
    // pixels observe a completed preceding frame, not a CPU-only submit.
    m_editorVisualGpuIdleWaited = true;
    waitForRendererIdle();
  }

  if(m_editorVisualEnabled && m_editorVisualStage != EditorVisualStage::idle)
  {
    // The adapter snapshot was closed at the end of the preceding frame; seal
    // that coherent value before publishing each boundary consumed by the
    // external capture harness.
    m_editorVisualBoundary = boundary;
    writeEditorVisualState();
  }

  std::error_code filesystemError;
  std::filesystem::create_directories(m_automationOptions.captureSyncDirectory, filesystemError);
  if(filesystemError)
  {
    throw std::runtime_error("Could not create capture sync directory: " + filesystemError.message());
  }

  const std::filesystem::path readyPath =
      m_automationOptions.captureSyncDirectory / (std::string(boundary) + ".ready.json");
  const std::filesystem::path readyTempPath = readyPath.string() + ".tmp";
  const std::filesystem::path continuePath =
      m_automationOptions.captureSyncDirectory / (std::string(boundary) + ".continue");

  const auto removeStaleMarker = [](const std::filesystem::path& path) {
    std::error_code removeError;
    std::filesystem::remove(path, removeError);
    if(removeError)
    {
      throw std::runtime_error("Could not remove stale capture sync marker " + path.string()
                               + ": " + removeError.message());
    }
  };
  removeStaleMarker(readyTempPath);
  removeStaleMarker(readyPath);
  removeStaleMarker(continuePath);

  {
    std::ofstream readyFile(readyTempPath, std::ios::out | std::ios::trunc);
    if(!readyFile)
    {
      throw std::runtime_error("Could not open capture ready marker: " + readyTempPath.string());
    }
    readyFile << std::fixed << std::setprecision(9)
              << "{\n"
              << "  \"protocol\": \"mgif-csm-capture-sync-v1\",\n"
              << "  \"phase\": \"" << handshakePhase << "\",\n"
              << (visualFrameBinding
                      ? "  \"rendered_frame\": "
                        + std::to_string(m_automationFrame == 0u
                                             ? 0u
                                             : m_automationFrame - 1u)
                        + ",\n"
                      : "")
              << "  \"no_post\": " << (m_automationOptions.noPost ? "true" : "false") << ",\n"
              << "  \"no_ddgi\": " << (m_automationOptions.noDdgi ? "true" : "false") << ",\n"
              << "  \"taa\": " << (m_automationOptions.taa ? "true" : "false") << ",\n"
              << "  \"capture_control\": " << (m_automationOptions.captureControlFrame ? "true" : "false") << ",\n"
              << "  \"marker\": \"" << boundary << "\",\n"
              << "  \"mode\": \"" << automationModeName() << "\",\n"
              << "  \"frame\": " << m_automationFrame << ",\n";
#if defined(MGIF_EDITOR_LIVE_REPLAY)
    if(m_editorLiveEnabled)
    {
      const auto authority = captureEditorLiveAuthority();
      readyFile << "  \"live\": {\n"
                << "    \"case\": \""
                << m_automationOptions.editorLiveCase << "\",\n"
                << "    \"dispatch_mode\": \"direct-typed-command\",\n"
                << "    \"os_click\": false,\n"
                << "    \"native_dialog\": false,\n"
                << "    \"state_path\": \""
                << (m_automationOptions.editorLiveEvidenceDirectory /
                    "state.json").generic_string() << "\",\n"
                << "    \"result_path\": \""
                << (m_automationOptions.editorLiveEvidenceDirectory /
                    "result.json").generic_string() << "\",\n"
                << "    \"executable_sha256\": \""
                << m_automationOptions.editorLiveExecutableSha256
                << "\",\n"
                << "    \"source_sha256\": \""
                << m_automationOptions.editorLiveSourceSha256 << "\",\n"
                << "    \"document_digest\": \""
                << authority.documentDigest << "\",\n"
                << "    \"projection_digest\": \""
                << authority.projectionDigest << "\"\n"
                << "  },\n";
    }
#endif
    readyFile << "  \"current\": {\n"
              << "    \"position\": [" << m_automationCurrentPose.position.x << ", "
              << m_automationCurrentPose.position.y << ", " << m_automationCurrentPose.position.z << "],\n"
              << "    \"yaw_degrees\": " << m_automationCurrentPose.yawDegrees << ",\n"
              << "    \"pitch_degrees\": " << m_automationCurrentPose.pitchDegrees << "\n"
              << "  },\n"
              << "  \"previous\": {\n"
              << "    \"position\": [" << m_automationPreviousPose.position.x << ", "
              << m_automationPreviousPose.position.y << ", " << m_automationPreviousPose.position.z << "],\n"
              << "    \"yaw_degrees\": " << m_automationPreviousPose.yawDegrees << ",\n"
              << "    \"pitch_degrees\": " << m_automationPreviousPose.pitchDegrees << "\n"
              << "  }\n"
              << "}\n";
    readyFile.flush();
    if(!readyFile)
    {
      throw std::runtime_error("Could not write capture ready marker: " + readyTempPath.string());
    }
  }

  std::filesystem::rename(readyTempPath, readyPath, filesystemError);
  if(filesystemError)
  {
    throw std::runtime_error("Could not publish capture ready marker: " + filesystemError.message());
  }

  const std::string readyPathText = readyPath.string();
  LOGI("[CSM_AUTOMATION] marker=capture-ready boundary=%s mode=%s frame=%llu phase=%s no_post=%d no_ddgi=%d taa=%d capture_control=%d ready=%s",
       boundary,
       automationModeName(),
       static_cast<unsigned long long>(m_automationFrame),
       handshakePhase,
       m_automationOptions.noPost ? 1 : 0,
       m_automationOptions.noDdgi ? 1 : 0,
       m_automationOptions.taa ? 1 : 0,
       m_automationOptions.captureControlFrame ? 1 : 0,
       readyPathText.c_str());

  const auto deadline = std::chrono::steady_clock::now()
                      + std::chrono::milliseconds(m_automationOptions.captureSyncTimeoutMilliseconds);
  while(true)
  {
    const bool continueRequested = std::filesystem::exists(continuePath, filesystemError);
    if(filesystemError)
    {
      throw std::runtime_error("Could not query capture continue marker: " + filesystemError.message());
    }
    if(continueRequested)
    {
      break;
    }
    if(std::chrono::steady_clock::now() >= deadline)
    {
      LOGE("[CSM_AUTOMATION] marker=capture-timeout boundary=%s mode=%s frame=%llu timeout_ms=%u",
           boundary,
           automationModeName(),
           static_cast<unsigned long long>(m_automationFrame),
           m_automationOptions.captureSyncTimeoutMilliseconds);
      throw std::runtime_error("Timed out waiting for capture continue marker: " + continuePath.string());
    }
    // The Windows visual harness intentionally pauses at each capture
    // boundary. Keep the native window responsive so DWM never substitutes a
    // white ghost window and posted pointer/button input reaches GLFW before
    // the following frame. Other capture protocols preserve their old loop.
    if(m_editorVisualEnabled
#if defined(MGIF_EDITOR_LIVE_REPLAY)
       || m_editorLiveEnabled
#endif
    )
    {
      glfwPollEvents();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }

  for(std::uint32_t attempt = 0u; ; ++attempt)
  {
    filesystemError.clear();
    std::filesystem::remove(continuePath, filesystemError);
    if(!filesystemError || attempt >= 20u)
    {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  if(filesystemError)
  {
    throw std::runtime_error("Could not consume capture continue marker: " + filesystemError.message());
  }
  LOGI("[CSM_AUTOMATION] marker=capture-continue boundary=%s mode=%s frame=%llu phase=%s",
       boundary,
       automationModeName(),
       static_cast<unsigned long long>(m_automationFrame),
       handshakePhase);
}

void MinimalLatestApp::logAutomationMarker(const char* marker) const
{
  LOGI("[CSM_AUTOMATION] marker=%s mode=%s frame=%llu current_pos=(%.6f,%.6f,%.6f) current_yaw_pitch=(%.6f,%.6f) previous_pos=(%.6f,%.6f,%.6f) previous_yaw_pitch=(%.6f,%.6f)",
       marker,
       automationModeName(),
       static_cast<unsigned long long>(m_automationFrame),
       m_automationCurrentPose.position.x,
       m_automationCurrentPose.position.y,
       m_automationCurrentPose.position.z,
       m_automationCurrentPose.yawDegrees,
       m_automationCurrentPose.pitchDegrees,
       m_automationPreviousPose.position.x,
       m_automationPreviousPose.position.y,
       m_automationPreviousPose.position.z,
       m_automationPreviousPose.yawDegrees,
       m_automationPreviousPose.pitchDegrees);
}

void MinimalLatestApp::beginAutomationMetricsWindow()
{
  if(m_automationOptions.metricsOutputPath.empty() ||
     m_automationMetricsWindowStarted ||
     !m_automationStarted ||
     m_automationFrame < m_automationOptions.warmupFrames)
  {
    return;
  }

  m_rendering.telemetry->resetRhiHotPathCounters();
  m_rendering.telemetry->resetSubstituteCounters();
  m_automationFrameIntervals.clear();
  m_metricsProfileIdentity = {};
  m_automationCpuFrameMs.clear();
  m_automationGpuFrameMs.clear();
  m_automationPassNames.clear();
  m_automationPassGpuSumMs.clear();
  m_automationPassCounts.clear();
  m_automationPassGpuSamples = 0u;
  m_automationMetricsWindowStarted = true;
  LOGI("[RHI_METRICS] marker=window-start backend=%s frame=%llu",
       backendDisplayName(m_automationOptions.backend),
       static_cast<unsigned long long>(m_automationFrame));
}

void MinimalLatestApp::recordAutomationMetricsFrame()
{
  if(!m_automationMetricsWindowStarted)
  {
    return;
  }

  const demo::RuntimeProfileSnapshot snapshot = renderProfileSnapshot();
  const auto sample = demo::RenderTelemetry::from(snapshot);
  if(sample.availablePasses)
  {
    const auto& token = snapshot.identity.submission;
    const auto& previous = m_metricsProfileIdentity.submission;
    if(previous.value == token.value && previous.queue.index == token.queue.index
       && previous.queue.generation == token.queue.generation
       && m_metricsProfileIdentity.executionSerial == snapshot.identity.executionSerial)
      return;
    m_metricsProfileIdentity = snapshot.identity;
  }
  if(!snapshot.cpuPassDurationsMs.empty())
  {
    const double cpuMs = std::accumulate(
      snapshot.cpuPassDurationsMs.begin(),
      snapshot.cpuPassDurationsMs.end(), 0.0,
      [](double total, double value) {
        return total + std::max(0.0, value);
      });
    m_automationCpuFrameMs.push_back(cpuMs);
  }
  if(!sample.availablePasses) return;
  m_automationGpuFrameMs.push_back(sample.gpuPassSumMs);
  for(size_t i = 0; i < snapshot.passNames.size(); ++i)
  {
    if(!demo::RenderTelemetry::available(snapshot, i)) continue;
    const auto& name = snapshot.passNames[i];
    const auto found = std::find(m_automationPassNames.begin(), m_automationPassNames.end(), name);
    const auto index = static_cast<size_t>(found - m_automationPassNames.begin());
    if(found == m_automationPassNames.end())
    {
      m_automationPassNames.push_back(name);
      m_automationPassGpuSumMs.push_back(0.0);
      m_automationPassCounts.push_back(0);
    }
    m_automationPassGpuSumMs[index] += snapshot.gpuPassDurationsMs[i];
    ++m_automationPassCounts[index];
  }
  ++m_automationPassGpuSamples;
}

void MinimalLatestApp::writeAutomationMetrics() const
{
  if(!m_automationMetricsWindowStarted ||
     m_automationOptions.metricsOutputPath.empty())
  {
    return;
  }

  struct MetricSummary
  {
    size_t count{0};
    double average{0.0};
    double minimum{0.0};
    double maximum{0.0};
    double p95{0.0};
  };
  const auto summarize = [](const std::vector<double>& values) {
    MetricSummary summary{};
    summary.count = values.size();
    if(values.empty())
    {
      return summary;
    }
    summary.average =
      std::accumulate(values.begin(), values.end(), 0.0) /
      static_cast<double>(values.size());
    const auto [minimum, maximum] =
      std::minmax_element(values.begin(), values.end());
    summary.minimum = *minimum;
    summary.maximum = *maximum;
    std::vector<double> sorted = values;
    std::sort(sorted.begin(), sorted.end());
    const size_t p95Index = static_cast<size_t>(
      std::ceil(static_cast<double>(sorted.size()) * 0.95)) - 1u;
    summary.p95 = sorted[std::min(p95Index, sorted.size() - 1u)];
    return summary;
  };

  const MetricSummary cpu = summarize(m_automationCpuFrameMs);
  const MetricSummary gpu = summarize(m_automationGpuFrameMs);
  const demo::rhi::RHIHotPathCounters counters =
    m_rendering.telemetry->getRhiHotPathCounters();
  const demo::EditorGpuInteractionDiagnostics interactionDiagnostics =
    m_rendering.scenePicking->editorInteractionDiagnostics();
  const char* backend = backendDisplayName(m_automationOptions.backend);

  std::error_code filesystemError;
  const std::filesystem::path parent =
    m_automationOptions.metricsOutputPath.parent_path();
  if(!parent.empty())
  {
    std::filesystem::create_directories(parent, filesystemError);
    if(filesystemError)
    {
      throw std::runtime_error(
        "Could not create metrics output directory: " +
        filesystemError.message());
    }
  }

  std::ofstream output(
    m_automationOptions.metricsOutputPath,
    std::ios::out | std::ios::trunc);
  if(!output)
  {
    throw std::runtime_error(
      "Could not open metrics output: " +
      m_automationOptions.metricsOutputPath.string());
  }
  const auto writeSummary = [&output](
    const char* name, const MetricSummary& summary, bool comma) {
    output << "    " << std::quoted(name) << ": {"
           << std::quoted("samples") << ": " << summary.count
           << ", " << std::quoted("average_ms") << ": " << summary.average
           << ", " << std::quoted("min_ms") << ": " << summary.minimum
           << ", " << std::quoted("max_ms") << ": " << summary.maximum
           << ", " << std::quoted("p95_ms") << ": " << summary.p95 << "}"
           << (comma ? "," : "") << std::endl;
  };

  output << std::fixed << std::setprecision(6)
         << '{' << std::endl
         << "  " << std::quoted("schema") << ": "
         << std::quoted("mgif-rhi-stable-window-v1") << ',' << std::endl
         << "  " << std::quoted("backend") << ": "
         << std::quoted(backend) << ',' << std::endl
         << "  " << std::quoted("renderer") << ": "
         << std::quoted(demo::rendererName(m_rendering.renderer->support().type)) << ',' << std::endl
         << "  " << std::quoted("last_submitted_profile") << ": ";
  if(m_metricsProfileIdentity.submission.isValid())
  {
    const auto& id = m_metricsProfileIdentity;
    output << "{\"frame\":" << id.frameNumber << ",\"execution\":" << id.executionSerial
           << ",\"slot\":" << id.slot << ",\"queue\":" << id.submission.queue.index
           << ",\"generation\":" << id.submission.queue.generation
           << ",\"submission\":" << id.submission.value << "}";
  }
  else
    output << "null";
  output << ',' << std::endl
         << "  " << std::quoted("automation_mode") << ": "
         << std::quoted(automationModeName()) << ',' << std::endl
         << "  " << std::quoted("warmup_frames") << ": "
         << m_automationOptions.warmupFrames << ',' << std::endl
         << "  " << std::quoted("timings") << ": {" << std::endl;
  writeSummary("submit_interval", summarize(m_automationFrameIntervals), true);
  writeSummary("cpu_pass_sum", cpu, true);
  writeSummary("gpu_pass_sum", gpu, false);
  output << "  }," << std::endl;
  // Submit-to-submit wall clock includes pacing and waits, not GPU duration.
  output << "  \"submit_interval_ms\": [";
  for(size_t i = 0; i < m_automationFrameIntervals.size(); ++i)
    output << (i ? ", " : "") << m_automationFrameIntervals[i];
  output << "]," << std::endl;
#if defined(__APPLE__)
  struct rusage usage{};
  if(getrusage(RUSAGE_SELF, &usage) == 0)
    output << "  \"process_peak_rss_bytes\": " << usage.ru_maxrss << "," << std::endl;
#endif
  if(m_automationPassGpuSamples > 0u && m_automationPassNames.size() == m_automationPassGpuSumMs.size())
  {
    output << "  " << std::quoted("per_pass_gpu_ms") << ": {" << std::endl;
    for(size_t i = 0; i < m_automationPassNames.size(); ++i)
    {
      const double avgMs = m_automationPassGpuSumMs[i] / static_cast<double>(m_automationPassCounts[i]);
      output << "    " << std::quoted(m_automationPassNames[i]) << ": " << avgMs
             << (i + 1u < m_automationPassNames.size() ? "," : "") << std::endl;
    }
    output << "  }," << std::endl;
  }
  output << "  " << std::quoted("hot_path_counters") << ": {" << std::endl
         << "    " << std::quoted("command_buffer_begins") << ": "
         << counters.commandBufferBegins << ',' << std::endl
         << "    " << std::quoted("encoder_begins") << ": "
         << counters.encoderBegins << ',' << std::endl
         << "    " << std::quoted("queue_submits") << ": "
         << counters.queueSubmits << ',' << std::endl
         << "    " << std::quoted("submitted_command_buffers") << ": "
         << counters.submittedCommandBuffers << ',' << std::endl
         << "    " << std::quoted("descriptor_updates") << ": "
         << counters.descriptorUpdates << ',' << std::endl
         << "    " << std::quoted("descriptor_allocations") << ": "
         << counters.descriptorAllocations << ',' << std::endl
         << "    " << std::quoted("table_version_allocations") << ": "
         << counters.tableVersionAllocations << ',' << std::endl
         << "    " << std::quoted("pipeline_creations") << ": "
         << counters.pipelineCreations << ',' << std::endl
         << "    " << std::quoted("argument_layout_creations") << ": "
         << counters.argumentLayoutCreations << ',' << std::endl
         << "    " << std::quoted("texture_view_creations") << ": "
         << counters.textureViewCreations << ',' << std::endl
         << "    " << std::quoted("command_recording_heap_allocations") << ": "
         << counters.commandRecordingHeapAllocations << ',' << std::endl
         << "    " << std::quoted("command_recording_native_object_creations") << ": "
         << counters.commandRecordingNativeObjectCreations << std::endl
         << "  }," << std::endl
         << "  " << std::quoted("stable_recording_budget_met") << ": "
         << (counters.stableRecordingBudgetMet() ? "true" : "false") << ',' << std::endl;
  {
    // Feature 002 T035: hybrid RT telemetry, straight from the GPU counters (no CPU estimate).
    const demo::IntroFrameSchedule introSchedule = m_rendering.referenceControl->getIntroSchedule();
    const demo::HybridTelemetrySnapshot telemetry = m_rendering.telemetry->getHybridTelemetrySnapshot();
    output << "  " << std::quoted("intro_hybrid") << ": {" << std::endl
           << "    " << std::quoted("mode") << ": "
           << std::quoted(demo::introModeName(introSchedule.mode)) << ',' << std::endl
           << "    " << std::quoted("active_step") << ": "
           << static_cast<unsigned>(introSchedule.activeStep) << ',' << std::endl
           << "    " << std::quoted("pass_count") << ": " << introSchedule.passCount() << ',' << std::endl
           << "    " << std::quoted("suppressed_substitutes") << ": "
           << introSchedule.suppressedSubstitutes << ',' << std::endl
           << "    " << std::quoted("telemetry_valid") << ": "
           << (telemetry.valid ? "true" : "false") << ',' << std::endl
           << "    " << std::quoted("traced_diffuse_pixels") << ": "
           << telemetry.tracedDiffusePixels << ',' << std::endl
           << "    " << std::quoted("traced_specular_pixels") << ": "
           << telemetry.tracedSpecularPixels << ',' << std::endl
           << "    " << std::quoted("stage_recorded") << ": " << telemetry.stageRecorded
           << ',' << std::endl
           << "    " << std::quoted("stage_early_out") << ": " << telemetry.stageEarlyOut
           << ',' << std::endl
           << "    " << std::quoted("sharc") << ": {" << std::endl
           << "      " << std::quoted("queries") << ": " << telemetry.sharcQueries << ',' << std::endl
           << "      " << std::quoted("hits") << ": " << telemetry.sharcHits << ',' << std::endl
           << "      " << std::quoted("hit_rate") << ": " << telemetry.sharcHitRate() << ',' << std::endl
           << "      " << std::quoted("evictions") << ": " << telemetry.sharcEvictions << std::endl
           << "    }," << std::endl
           // ReSTIR reuse is not implemented yet (Steps 7/8 still route through the legacy
           // direct-lighting path), so the field is reported as 0 rather than guessed.
           << "    " << std::quoted("restir") << ": {\n"
           << "      " << std::quoted("reuse_rate") << ": 0.0\n"
           << "    }," << std::endl
           << "    " << std::quoted("descriptor_allocations") << ": "
           << counters.descriptorAllocations << ',' << std::endl
           << "    " << std::quoted("substitute_work") << ": {" << std::endl;
    const demo::RTSubstituteCounters& substitutes = m_rendering.telemetry->getSubstituteCounters();
    for(uint32_t i = 0u; i < static_cast<uint32_t>(demo::RTSubstituteWork::Count); ++i)
    {
      const auto substitute = static_cast<demo::RTSubstituteWork>(i);
      output << "      " << std::quoted(demo::rtSubstituteName(substitute)) << ": {"
             << std::quoted("executed") << ": " << substitutes.executed[i]
             << ", " << std::quoted("suppressed") << ": " << substitutes.suppressed[i] << "}"
             << (i + 1u < static_cast<uint32_t>(demo::RTSubstituteWork::Count) ? "," : "")
             << std::endl;
    }
    output << "    }" << std::endl
           << "  }" << (m_p6NativeEnabled ? "," : "") << std::endl;
    if(m_automationOptions.ptDebugWindow && (m_automationOptions.sharcPairPreset
       || m_automationOptions.ptDebugMode >= SHARC_PAIR_MODE_FIRST))
    {
      const auto path = m_automationOptions.metricsOutputPath.string() + ".sharc.csv";
      LOGI("[SharcPair] %s %s", m_rendering.debugResources->exportResource(demo::DebugResource::sharcPairs, path.c_str()) ? "written" : "unavailable", path.c_str());
    }
    LOGI("[IntroTelemetry] valid=%d traced_diffuse=%llu traced_specular=%llu "
         "sharc_queries=%llu sharc_hits=%llu sharc_hit_rate=%.3f sharc_evictions=%llu",
         telemetry.valid ? 1 : 0,
         static_cast<unsigned long long>(telemetry.tracedDiffusePixels),
         static_cast<unsigned long long>(telemetry.tracedSpecularPixels),
         static_cast<unsigned long long>(telemetry.sharcQueries),
         static_cast<unsigned long long>(telemetry.sharcHits),
         static_cast<double>(telemetry.sharcHitRate()),
         static_cast<unsigned long long>(telemetry.sharcEvictions));
  }
  if(m_p6NativeEnabled)
  {
    const auto completionName = [](demo::editor::PickCompletion completion) {
      switch(completion)
      {
      case demo::editor::PickCompletion::hit: return "hit";
      case demo::editor::PickCompletion::miss: return "miss";
      case demo::editor::PickCompletion::error: return "error";
      case demo::editor::PickCompletion::cancelled: return "cancelled";
      }
      return "unknown";
    };
    const auto intentName = [](demo::editor::PickIntent intent) {
      return intent == demo::editor::PickIntent::doubleFocus
                 ? "doubleFocus" : "singleSelect";
    };
    output << "  " << std::quoted("p6_native") << ": {" << std::endl
           << "    " << std::quoted("case") << ": "
           << std::quoted(m_p6NativeCase) << "," << std::endl
           << "    " << std::quoted("fixture") << ": "
           << std::quoted(m_p6NativeFixturePath.string()) << "," << std::endl
           << "    " << std::quoted("completed") << ": "
           << (m_p6NativeStage == P6NativeInteractionStage::complete
                   ? "true" : "false") << "," << std::endl
           << "    " << std::quoted("submitted") << ": "
           << m_p6NativeSubmitted << "," << std::endl
           << "    " << std::quoted("terminal_count") << ": "
           << m_p6NativeTerminals.size() << "," << std::endl
           << "    " << std::quoted("selection_effects") << ": "
           << m_p6NativeSelectionEffects << "," << std::endl
           << "    " << std::quoted("camera_effects") << ": "
           << m_p6NativeCameraEffects << "," << std::endl
           << "    " << std::quoted("highlight_updates") << ": "
           << m_p6NativeHighlightUpdates << "," << std::endl
           << "    " << std::quoted("browser_focus_events") << ": "
           << m_p6NativeBrowserFocusEvents << "," << std::endl
           << "    " << std::quoted("initial_selection_revision") << ": "
           << m_p6NativeInitialSelectionRevision << "," << std::endl
           << "    " << std::quoted("final_selection_revision") << ": "
           << (m_editorController ? m_editorController->selectionRevision() : 0u)
           << "," << std::endl
           << "    " << std::quoted("initial_view_revision") << ": "
           << m_p6NativeInitialViewRevision << "," << std::endl
           << "    " << std::quoted("final_view_revision") << ": "
           << m_editorViewRevision << "," << std::endl
           << "    " << std::quoted("initial_move_speed") << ": "
           << m_p6NativeInitialMoveSpeed << "," << std::endl
           << "    " << std::quoted("final_move_speed") << ": "
           << m_moveSpeed << "," << std::endl
           << "    " << std::quoted("gpu_occurrence_passes") << ": "
           << interactionDiagnostics.occurrencePassExecutions << "," << std::endl
           << "    " << std::quoted("gpu_highlight_passes") << ": "
           << interactionDiagnostics.highlightPassExecutions << "," << std::endl
           << "    " << std::quoted("gpu_highlight_occurrence_count") << ": "
           << interactionDiagnostics.lastHighlightOccurrenceCount << "," << std::endl
           << "    " << std::quoted("gpu_highlight_selection_revision") << ": "
           << interactionDiagnostics.lastHighlightSelectionRevision << "," << std::endl
           << "    " << std::quoted("terminals") << ": [" << std::endl;
    for(std::size_t index = 0u; index < m_p6NativeTerminals.size(); ++index)
    {
      const demo::editor::EditorPickResult &terminal = m_p6NativeTerminals[index];
      output << "      {" << std::quoted("serial") << ": " << terminal.serial
             << ", " << std::quoted("intent") << ": "
             << std::quoted(intentName(terminal.intent))
             << ", " << std::quoted("completion") << ": "
             << std::quoted(completionName(terminal.completion))
             << ", " << std::quoted("reason") << ": "
             << static_cast<unsigned>(terminal.reason)
             << ", " << std::quoted("occurrence_slot") << ": "
             << (terminal.occurrence ? terminal.occurrence->slot : 0u)
             << "}" << (index + 1u == m_p6NativeTerminals.size() ? "" : ",")
             << std::endl;
    }
    output << "    ]" << std::endl << "  }" << std::endl;
  }
  output << '}' << std::endl;
  output.flush();
  if(!output)
  {
    throw std::runtime_error(
      "Could not write metrics output: " +
      m_automationOptions.metricsOutputPath.string());
  }
	LOGI("[RHI_METRICS] marker=written backend=%s output=%s",
	     backend, m_automationOptions.metricsOutputPath.string().c_str());
}
