#include "MinimalLatestApp.h"

// Env-gated editor-path instrumentation for the quality iteration list (task 3). Kept deliberately
// small: a frame counter, a toggle schedule and an HDR sequence dump on the same call the automation
// path uses for --dump-frame-hdr.
// Reference invalidation test: normal editor commands on the small in-memory room document.
// No input file is saved and no accumulator/revision is forced by this hook.
void MinimalLatestApp::applyScriptedReferenceMutation(std::uint64_t frame)
{
    static const std::string request = [] {
        const char* value = std::getenv("MGIP_REF_MUTATION");
        return value ? std::string(value) : std::string{};
    }();
    if(request.empty()) return;
    char kind[16]{};
    unsigned long long event = 0;
    if(std::sscanf(request.c_str(), "%15[^,],%llu", kind, &event) != 2 ||
       (std::string_view(kind) != "material" && std::string_view(kind) != "geometry"))
        throw std::invalid_argument("MGIP_REF_MUTATION expects material|geometry,frame");
    if(frame != event) return;
    if(m_automationOptions.sceneOverride.filename() != "emitter_room.gltf" ||
       !m_editorController || !m_editorController->session() || !m_editorController->projection())
        throw std::runtime_error("reference mutation requires the existing emitter-room editor document");
    namespace ui = demo::editor::ui;
    const auto& document = m_editorController->session()->document();
    const bool material = std::string_view(kind) == "material";
    const auto target = document.idAt(material ? demo::editor::EditorObjectKind::material
                                              : demo::editor::EditorObjectKind::node, 0u);
    const ui::Value value = material ? ui::Value{std::array<double, 4>{0.3, 0.58, 0.55, 1.0}}
                                    : ui::Value{std::array<double, 3>{0.5, 0.0, 0.0}};
    const auto dispatch = [&](ui::EditPhase phase) {
        ui::UiCommand command;
        command.source = ui::CommandSource::inspector;
        command.payload = ui::PropertyEdit{target, material ? ui::FieldId::baseColor : ui::FieldId::translation,
                                          phase, value};
        if(!m_editorController->dispatch(command).accepted)
            throw std::runtime_error("reference test editor mutation was rejected");
    };
    if(!material) dispatch(ui::EditPhase::begin);
    dispatch(ui::EditPhase::commit);
    LOGI("[RefMutation] host=%llu kind=%s accepted=1 publication_pending=%d file_saved=0",
         static_cast<unsigned long long>(frame), kind, m_editorRendererAdapter.hasPending() ? 1 : 0);
}

// Actual mesh event fixture: inspector commands + scene transactions, never synthetic point lights.
void MinimalLatestApp::applyScriptedEmissiveMeshEvent(std::uint64_t frame)
{
    static const std::string request = [] {
        const char* value = std::getenv("MGIP_EMISSIVE_MESH_SCRIPT");
        return value ? std::string(value) : std::string{};
    }();
    if(request.empty()) return;
    unsigned long long moveFrame = 0, offFrame = 0;
    if(std::sscanf(request.c_str(), "%llu,%llu", &moveFrame, &offFrame) != 2 || moveFrame >= offFrame)
        throw std::invalid_argument("MGIP_EMISSIVE_MESH_SCRIPT expects ordered move_frame,off_frame");
    if(std::getenv("MGIP_LIGHT_SCRIPT") || std::getenv("MGIP_LIGHT_STATE"))
        throw std::invalid_argument("emissive mesh fixture cannot be combined with analytic-light script");
    if(frame != moveFrame && frame != offFrame) return;
    if(m_automationOptions.sceneOverride.filename() != "emissive_mesh_room.gltf" ||
       !m_editorController || !m_editorController->session() || !m_editorController->projection())
        throw std::runtime_error("mesh event requires the isolated two-node emitter fixture");
    namespace ui = demo::editor::ui;
    const auto& document = m_editorController->session()->document();
    if(document.objectCount(demo::editor::EditorObjectKind::node) != 2u ||
       document.objectCount(demo::editor::EditorObjectKind::material) != 2u)
        throw std::runtime_error("mesh event fixture identity/count mismatch");
    const auto node = document.idAt(demo::editor::EditorObjectKind::node, 1u);
    if(document.objectName(node) != "MovableEmissivePanel")
        throw std::runtime_error("mesh event must target only the independent panel node");
    const bool moving = frame == moveFrame;
    const auto target = moving ? node : document.idAt(demo::editor::EditorObjectKind::material, 1u);
    const ui::Value value = moving ? ui::Value{std::array<double, 3>{2.0, 0.0, 0.0}}
                                  : ui::Value{std::array<double, 3>{0.0, 0.0, 0.0}};
    const auto dispatch = [&](ui::EditPhase phase) {
        ui::UiCommand command;
        command.source = ui::CommandSource::inspector;
        command.payload = ui::PropertyEdit{target, moving ? ui::FieldId::translation : ui::FieldId::emissiveColor,
                                          phase, value};
        if(!m_editorController->dispatch(command).accepted)
            throw std::runtime_error("emissive mesh inspector transaction was rejected");
    };
    if(moving) dispatch(ui::EditPhase::begin);
    dispatch(ui::EditPhase::commit);
    LOGI("[EmissiveMeshEvent] host=%llu state=%s node=1 material=1 action=%s accepted=1 publication_pending=%d analytic_created=0 file_saved=0",
         static_cast<unsigned long long>(frame), moving ? "B" : "off",
         moving ? "translation_2_0_0" : "emissive_RGB_zero", m_editorRendererAdapter.hasPending() ? 1 : 0);
}

void MinimalLatestApp::applyScriptedRtgiToggleAndDump()
{
    struct ScriptedSequence
    {
        std::vector<std::uint64_t> toggleFrames;
        std::string dumpDir;
        std::uint64_t dumpFrom{0u}, dumpTo{0u};
        unsigned long long cameraFrame{~0ull}, resizeFrame{~0ull};
        glm::vec3 cameraPosition{0.0f};
        double cameraYaw{0.0}, cameraPitch{0.0};
        int resizeWidth{0}, resizeHeight{0};
        bool dumpLdr{false}, exitAfterDump{false}, initialised{false};
    };
    static ScriptedSequence sequence;
    static std::uint64_t frameIndex = 0u;
    if(!sequence.initialised)
    {
        sequence.initialised = true;
        if(const char* toggleEnv = std::getenv("MGIP_RTGI_TOGGLE_FRAMES"); toggleEnv != nullptr)
        {
            std::string_view text{toggleEnv};
            while(!text.empty())
            {
                const std::size_t comma = text.find(',');
                const std::string_view item = text.substr(0u, comma);
                if(!item.empty())
                    sequence.toggleFrames.push_back(std::strtoull(std::string(item).c_str(), nullptr, 10));
                if(comma == std::string_view::npos) break;
                text.remove_prefix(comma + 1u);
            }
            std::sort(sequence.toggleFrames.begin(), sequence.toggleFrames.end());
        }
        if(const char* dir = std::getenv("MGIP_SEQ_DUMP_DIR")) sequence.dumpDir = dir;
        if(const char* from = std::getenv("MGIP_SEQ_DUMP_FROM")) sequence.dumpFrom = std::strtoull(from, nullptr, 10);
        if(const char* to = std::getenv("MGIP_SEQ_DUMP_TO")) sequence.dumpTo = std::strtoull(to, nullptr, 10);
        sequence.dumpLdr = std::getenv("MGIP_SEQ_DUMP_LDR") != nullptr;
        sequence.exitAfterDump = std::getenv("MGIP_SEQ_EXIT_AFTER_DUMP") != nullptr;
        // Explicit editor-test inputs. No scene/document mutation or automation camera substitution.
        if(const char* cut = std::getenv("MGIP_RTGI_CAMERA_CUT"))
        {
            if(std::sscanf(cut, "%llu,%f,%f,%f,%lf,%lf", &sequence.cameraFrame,
                           &sequence.cameraPosition.x, &sequence.cameraPosition.y, &sequence.cameraPosition.z,
                           &sequence.cameraYaw, &sequence.cameraPitch) != 6 ||
               !std::isfinite(sequence.cameraPosition.x) || !std::isfinite(sequence.cameraPosition.y) ||
               !std::isfinite(sequence.cameraPosition.z) || !std::isfinite(sequence.cameraYaw) ||
               !std::isfinite(sequence.cameraPitch))
                throw std::invalid_argument("MGIP_RTGI_CAMERA_CUT expects frame,x,y,z,yaw,pitch");
        }
        if(const char* resize = std::getenv("MGIP_RTGI_WINDOW_RESIZE"))
        {
            if(std::sscanf(resize, "%llu,%d,%d", &sequence.resizeFrame,
                           &sequence.resizeWidth, &sequence.resizeHeight) != 3 ||
               sequence.resizeWidth < 640 || sequence.resizeHeight < 360)
                throw std::invalid_argument("MGIP_RTGI_WINDOW_RESIZE expects frame,width>=640,height>=360");
        }
        if(!sequence.dumpDir.empty())
            LOGI("[SeqDump] dir=%s frames=%llu..%llu toggles=%zu ldr=%d", sequence.dumpDir.c_str(),
                 static_cast<unsigned long long>(sequence.dumpFrom), static_cast<unsigned long long>(sequence.dumpTo),
                 sequence.toggleFrames.size(), sequence.dumpLdr ? 1 : 0);
    }
    if(!sequence.dumpDir.empty() && frameIndex >= sequence.dumpFrom && frameIndex <= sequence.dumpTo)
    {
        // Capture-only synchronization: finish CPU recording before reading renderer state and requesting
        // readback of the previous completed output. The normal editor never enters this branch.
        waitForRenderThreadIdle();
        char path[512];
        std::snprintf(path, sizeof(path), "%s/frame_%05llu.pfm", sequence.dumpDir.c_str(),
                      static_cast<unsigned long long>(frameIndex));
        waitForRenderThreadIdle();
        const bool written = m_rendering.debugResources->exportResource(
              demo::DebugResource::outputHdr, path);
        LOGI("[SeqDump] frame=%llu marker=%s path=%s", static_cast<unsigned long long>(frameIndex),
             written ? "written" : "failed", path);
        if(sequence.dumpLdr)
        {
            std::snprintf(path, sizeof(path), "%s/frame_%05llu.png", sequence.dumpDir.c_str(),
                          static_cast<unsigned long long>(frameIndex));
            const bool ldrWritten = m_rendering.debugResources->exportResource(
              demo::DebugResource::outputLdr, path);
            LOGI("[SeqLdr] frame=%llu marker=%s path=%s", static_cast<unsigned long long>(frameIndex),
                 ldrWritten ? "written" : "failed", path);
        }
        const glm::vec3 p = m_camera.getPosition();
        LOGI("[SeqState] sample=%llu config_at_top=1 step=%u rtgi=%d viewport=%ux%u camera=(%.6f,%.6f,%.6f)",
             static_cast<unsigned long long>(frameIndex), m_rendering.referenceControl->getIntroSchedule().activeStep,
             m_rendering.giDebug->getDDGIConfig().rtgiEnabled ? 1 : 0, m_viewportSize.width, m_viewportSize.height,
             p.x, p.y, p.z);
    }
    // Events follow the dump: camera/window events first affect the next output; deferred GI mode
    // requests first affect the output two samples later. Logs distinguish requests from actual state.
    for(const std::uint64_t toggleFrame : sequence.toggleFrames)
    {
        if(toggleFrame != frameIndex) continue;
        demo::DDGIConfig config = m_rendering.giDebug->getDDGIConfig();
        const uint8_t target = config.rtgiEnabled ? demo::kIntroFallbackStep : demo::kIntroDefaultStep;
        demo::introApplyStepPresetToConfig(demo::introPreset(target), config);
        demo::IntroScheduleInputs inputs{};
        inputs.mode = demo::IntroMode::Realtime;
        inputs.step = target;
        inputs.rayTracingAvailable = m_rendering.giDebug->supportsRayQueryInCompute();
        inputs.desktopTarget = true;
        m_pendingDDGIConfig.defer(config);
        m_pendingIntroSchedule.defer(demo::introBuildSchedule(inputs));
        LOGI("[ScriptedToggle] frame=%llu rtgiEnabled=%d step=%u deferred=1 source=ui-preset",
             static_cast<unsigned long long>(frameIndex), config.rtgiEnabled ? 1 : 0, target);
    }
    if(frameIndex == sequence.cameraFrame)
    {
        m_camera.setPosition(sequence.cameraPosition);
        m_camera.setYawPitch(sequence.cameraYaw, sequence.cameraPitch);
        m_camera.update();
        m_editorForceFreeCamera = true;
        LOGI("[ScriptedCamera] frame=%llu position=(%.6f,%.6f,%.6f) yaw=%.6f pitch=%.6f",
             static_cast<unsigned long long>(frameIndex), sequence.cameraPosition.x, sequence.cameraPosition.y,
             sequence.cameraPosition.z, sequence.cameraYaw, sequence.cameraPitch);
    }
    if(frameIndex == sequence.resizeFrame)
    {
        // Real SDL3/OS size event; ordinary ImGui viewport sizing owns renderer.resize().
        if(!SDL_SetWindowSize(m_window, sequence.resizeWidth, sequence.resizeHeight))
            throw std::runtime_error("scripted SDL window resize failed");
        LOGI("[ScriptedResize] frame=%llu logical_window=%dx%d", static_cast<unsigned long long>(frameIndex),
             sequence.resizeWidth, sequence.resizeHeight);
    }
    applyScriptedReferenceMutation(frameIndex);
    applyScriptedEmissiveMeshEvent(frameIndex);
    ++frameIndex;
    if(sequence.exitAfterDump && !sequence.dumpDir.empty() && frameIndex > sequence.dumpTo)
        glfwSetWindowShouldClose(m_window, true);
}
