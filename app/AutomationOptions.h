#pragma once

#include "../render/RendererSettings.h"
#include "../rhi/RHIFactory.h"
#include <glm/vec3.hpp>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#if defined(MGIF_EDITOR_OS_REPLAY)
#include "editor/EditorUiOsReplayCli.h"
#endif

namespace demo::app
{
  enum class AutomationMode
  {
    none,
    csmTranslateStop,
    csmRotateStop,
    rtSponzaCloister,
  };

  struct AutomationOptions
  {
    demo::rhi::BackendType backend{demo::rhi::defaultBackend()};
    demo::RendererType rendererType{demo::RendererType::automatic};
    AutomationMode mode{AutomationMode::none};
    float fixedDeltaSeconds{1.0f / 60.0f};
    uint32_t warmupFrames{60u};
    uint32_t motionFrames{60u};
    uint32_t holdFrames{60u};
    bool noUi{false};
    // Batch rendering must not steal focus. Hidden by default whenever a frame is dumped with the UI
    // off (that is always an automated run); --hidden-window forces it for manual sessions too.
    bool hiddenWindow{false};
    // Performance viewer: hide the editor/ImGui UI (full-screen 3D only) and
    // enable MetalFX temporal upscaling at 0.5x render scale plus frame generation.
    bool viewer{false};
    bool threadedUi{false};
    bool noPost{false};
    bool noFrameGeneration{false};
    bool noDdgi{false};
    // Headless-parity reference capture: the editor grid/axes/gizmo packet is a UI layer that
    // draws into the output texture. Suppressing it lets a hidden-window capture be compared
    // against the windowless renderer path, which never receives an overlay packet.
    bool noEditorOverlay{false};
    bool rtgi{false};
    // IntroSample-style progression (feature 002). -1 = unset, use the mode default.
    int introStep{-1};
    bool ptReference{false};
    // --scene=<gltf> runs the automation against a purpose-built asset instead of the built-in model.
    // Honoured by both the scene-path chooser and the scene-ready gate below.
    std::filesystem::path sceneOverride{};

    uint32_t ptRefSamples{256u};
    bool noSharc{false};
    bool ptDebugWindow{false};
    // --pt-debug-mode=<0..37|sharc-pairs>: force all four PT Debug quadrants to one mode. Batch captures use it
    // so a single frame proves a specific signal (e.g. 12 = SHaRC Cache) without an interactive UI.
    int ptDebugMode{-1};
    bool sharcPairPreset{false};
    bool rtDirect{false};
    bool noRtDirect{false};
    // Verification override for the direct-lighting RIS candidate count (0 = use the step preset).
    // Exposed because SC-007's variance progression has to be measured at fixed settings.
    uint32_t rtDirectRisCandidates{0u};
    // Opt-in for the ReSTIR DI reuse path while its combination bias is being fixed.
    bool rtDirectRestir{false};
    bool rtao{false};
    // The demo spawns 128 animated random point lights purely to exercise
    // GPUDrivenClusteredLightCulling. They are unshadowed in the deferred path, move
    // every frame, and dominate the interior lighting, so any physically based GI
    // comparison (or reproducible capture) must be able to switch them off.
    bool noTestLights{false};
    bool withTestLights{false};
    // Verification only: keep the demo point lights static so ReSTIR temporal reuse can be measured.
    bool staticTestLights{false};
    bool noIbl{false};
    bool forceIbl{false};
    bool ddgiSmoke{false};
    bool ddgiHardwareRT{false};
    bool ddgiHardwareRTMatch{false};
    bool ddgiDebugIrradiance{false};
    bool ddgiNoTemporal{false};
    bool noAaJitter{false};
    uint32_t ddgiTraceReadbackFrame{0};
    uint32_t temporalDiffFrame{0};
    uint32_t velocityReadbackFrame{0};
    bool taa{false};
    // Enables screen-space reflections without a UI, so the SSR pass can be exercised (and its
    // per-frame argument-table path observed) under automation.
    bool ssr{false};
    bool autoExit{false};
    bool captureControlFrame{false};
    std::filesystem::path captureSyncDirectory{};
    std::filesystem::path metricsOutputPath{};
    // When set, the automation settled frame is written here as an 8-bit PNG so a rendering
    // change can be compared pixel-for-pixel against a recorded baseline.
    std::filesystem::path dumpFramePath{};
    // Linear-HDR dump (PFM): the frame before the display transform, for comparison against an
    // offline render in linear light.
    std::filesystem::path dumpFrameHdrPath{};
    // Absolute automation frame the batch dump is taken at (0 = the settled frame as before).
    uint64_t dumpAtFrame{0u};
    // Optional camera pose overrides for automation/indirect-lighting inspection.
    std::optional<glm::vec3> cameraPosOverride{};
    std::optional<float> cameraYawOverride{};
    std::optional<float> cameraPitchOverride{};
    // Normal production-editor startup controls. Automation paths retain
    // their fixture selection; these options make Demo a direct editor entry.
    bool editorEmptyStart{false};
    std::filesystem::path editorStartupScene{};
    std::filesystem::path editorTransactionDirectory{};
    // Test-only, Windows desktop visual evidence controls.  Empty values keep
    // the production automation path byte-for-byte compatible.
    std::string editorVisualCase{};
    std::filesystem::path editorVisualStatePath{};
    std::filesystem::path editorVisualSyncDirectory{};
    std::string editorVisualVariant{};
    std::optional<std::uint32_t> editorVisualComponent{};
    float editorVisualDpi{1.0f};
    // Pinned UI matrix DPI axis for the live acceptance target.  The host
    // monitor scale is fixed and SetProcessDpiAwarenessContext fails from a
    // child process, so the native window content scale cannot be varied.
    // Dear ImGui lays out in logical pixels and scales text plus auto-sized
    // windows by io.FontGlobalScale, which is the observable UI-scale lever
    // available here.  The applied value is read back and published in the
    // live state as a measured fact rather than assumed.
    float editorLiveUiDpiScale{1.0f};
    std::string editorVisualExecutableSha256{};
    std::string editorVisualSourceSha256{};
    // Test-only, Windows desktop visual evidence control.  A decorated window
    // cannot present a client area as tall as the host virtual screen because
    // the default WM_GETMINMAXINFO maximum track size is the virtual screen and
    // the non-client frame consumes part of it (measured 2560x1421 on a
    // 2560x1440 host).  The pinned resolution axis includes 2560x1440, so the
    // visual harness asks for an undecorated window to reach that exact client
    // extent.  Default false keeps every production window decorated.
    bool windowUndecorated{false};
#if defined(MGIF_EDITOR_LIVE_REPLAY)
    std::string editorLiveCase{};
    std::filesystem::path editorLiveEvidenceDirectory{};
    std::filesystem::path editorLiveSyncDirectory{};
    std::string editorLiveExecutableSha256{};
    std::string editorLiveSourceSha256{};
#endif
#if defined(MGIF_EDITOR_OS_REPLAY)
    demo::editor::testing::osreplay::CliOptions editorOsReplay{};
#endif
    uint32_t captureSyncTimeoutMilliseconds{30000u};
  };

  [[nodiscard]] AutomationOptions parseAutomationOptions(int argc, char** argv, bool& showHelp);
  void printUsage();
} // namespace demo::app
