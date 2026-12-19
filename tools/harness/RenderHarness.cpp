// H04: an independent, windowless graphics RenderHarness. It never creates a
// window, Surface, Swapchain, ImGui or Editor context, never calls
// acquire/present, and writes an explicit offscreen output. Two modes:
//
// * default: a minimal RHI workload (fullscreen triangle) emitting PNG (LDR) or
//   PFM (HDR) with an explicit extent/format/color space.
// * --legacy-device or --hmobile-device: select a scene renderer through
//   RendererFactory. Both drive the real
//   GPUDrivenRenderer/PassExecutor pipeline from explicit RenderParams,
//   replaying the hidden-window automation capture (warmup/motion/hold frames at
//   a fixed dt, csm camera trajectory) so H05 can compare both paths on
//   identical scene, camera, quality and frame index. Flags: --width/--height,
//   --warmup/--motion/--hold, --preroll, --automation, --taa/--no-post,
//   --no-ddgi, --dump-frame, --scene, --output.
#include "render/GPURuntime.h"
#include "render/Presentation.h"
#include "render/Camera.h"
#include "render/RendererFactory.h"
#include "render/RenderDevice.h"
#include "render/SceneViewResolver.h"
#include "render/rt/intro/IntroHybridPipeline.h"
#include "loader/GltfLoader.h"
#include "scene/SceneAssetBuilder.h"
#include "scene/SceneUploadPlanner.h"
#include "rhi/RHICommandBuffer.h"
#include "rhi/RHIDevice.h"
#include "rhi/RHIFactory.h"
#include "stb_image_write.h"
#include "_autogen/shader.blit.slang.metallib.h"

#include <glm/glm.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace demo::rhi;

void require(bool ok, const char* message)
{
  if(!ok)
    throw std::runtime_error(message);
}

struct Options
{
  uint32_t width{64};
  uint32_t height{64};
  TextureFormat format{TextureFormat::rgba8Unorm};
  bool srgb{true};
  std::string output;
};

Options parseArguments(int argc, char** argv)
{
  Options options;
  for(int index = 1; index < argc; ++index)
  {
    const std::string_view arg{argv[index]};
    const auto next = [&](const char* what) -> std::string_view {
      if(index + 1 >= argc)
        throw std::runtime_error(std::string("missing value for ") + what);
      return std::string_view{argv[++index]};
    };
    if(arg == "--width")
      options.width = static_cast<uint32_t>(std::stoul(std::string(next("--width"))));
    else if(arg == "--height")
      options.height = static_cast<uint32_t>(std::stoul(std::string(next("--height"))));
    else if(arg == "--output")
      options.output = std::string(next("--output"));
    else if(arg == "--format")
    {
      const std::string_view value = next("--format");
      if(value == "rgba8unorm")
        options.format = TextureFormat::rgba8Unorm;
      else if(value == "rgba16sfloat")
        options.format = TextureFormat::rgba16Sfloat;
      else
        throw std::runtime_error("unsupported --format");
    }
    else if(arg == "--colorspace")
    {
      const std::string_view value = next("--colorspace");
      if(value == "srgb")
        options.srgb = true;
      else if(value == "linear")
        options.srgb = false;
      else
        throw std::runtime_error("unsupported --colorspace");
    }
    else
      throw std::runtime_error("unknown argument");
  }
  require(options.width > 0 && options.height > 0, "output size must be non-empty");
  require(!options.output.empty(), "missing --output");
  const bool hdr = options.format == TextureFormat::rgba16Sfloat;
  require(hdr ? !options.srgb : true, "PFM output requires --colorspace linear");
  if(hdr)
    require(options.output.size() > 4
            && options.output.substr(options.output.size() - 4) == ".pfm",
            "rgba16sfloat output must be .pfm");
  else
    require(options.output.size() > 4
            && options.output.substr(options.output.size() - 4) == ".png",
            "rgba8unorm output must be .png");
  return options;
}

const char* formatName(TextureFormat format)
{
  switch(format)
  {
  case TextureFormat::rgba8Unorm:
    return "rgba8unorm";
  case TextureFormat::rgba16Sfloat:
    return "rgba16sfloat";
  default:
    return "unknown";
  }
}

float decodeHalf(uint16_t half)
{
  const uint32_t sign = (half >> 15) & 0x1u;
  const uint32_t exponent = (half >> 10) & 0x1fu;
  const uint32_t mantissa = half & 0x3ffu;
  float value = 0.0f;
  if(exponent == 0u)
    value = std::ldexp(static_cast<float>(mantissa), -24);
  else if(exponent == 31u)
    value = mantissa != 0u ? NAN : INFINITY;
  else
    value = std::ldexp(static_cast<float>(mantissa + 1024u), static_cast<int>(exponent) - 25);
  return sign != 0u ? -value : value;
}

uint16_t encodeHalf(float value)
{
  // Round-to-nearest encoding is overkill for a known exact test color
  // (0.25/0.5/0.75/1.0 are exactly representable in binary16).
  uint32_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  const uint32_t sign = (bits >> 31) & 0x1u;
  int32_t exponent = static_cast<int32_t>((bits >> 23) & 0xffu) - 127 + 15;
  uint32_t mantissa = bits & 0x7fffffu;
  if(exponent <= 0)
    return static_cast<uint16_t>(sign << 15);
  if(exponent >= 31)
    return static_cast<uint16_t>((sign << 15) | (31u << 10));
  return static_cast<uint16_t>((sign << 15) | (static_cast<uint32_t>(exponent) << 10) |
                               (mantissa >> 13));
}

uint8_t linearToSrgb8(float linear)
{
  const float clamped = std::clamp(linear, 0.0f, 1.0f);
  const float encoded = clamped <= 0.0031308f
    ? clamped * 12.92f
    : 1.055f * std::pow(clamped, 1.0f / 2.4f) - 0.055f;
  return static_cast<uint8_t>(std::lround(clamped <= 0.0f ? 0.0f : encoded * 255.0f));
}

void writePfm(const std::string& path, uint32_t width, uint32_t height,
              const std::vector<uint16_t>& halfRgba)
{
  std::FILE* file = std::fopen(path.c_str(), "wb");
  require(file != nullptr, "cannot open PFM output");
  std::fprintf(file, "PF\n%u %u\n-1.0\n", width, height);
  std::vector<float> row(static_cast<size_t>(width) * 3u);
  bool ok = true;
  for(uint32_t y = 0; y < height && ok; ++y)
  {
    const uint32_t srcY = height - 1u - y; // PFM rows are bottom-up.
    for(uint32_t x = 0; x < width; ++x)
    {
      const size_t src = (static_cast<size_t>(srcY) * width + x) * 4u;
      row[x * 3u + 0u] = decodeHalf(halfRgba[src + 0u]);
      row[x * 3u + 1u] = decodeHalf(halfRgba[src + 1u]);
      row[x * 3u + 2u] = decodeHalf(halfRgba[src + 2u]);
    }
    ok = std::fwrite(row.data(), sizeof(float), row.size(), file) == row.size();
  }
  std::fclose(file);
  require(ok, "PFM write failed");
}

void writePng(const std::string& path, uint32_t width, uint32_t height,
              const std::vector<uint8_t>& rgba, bool srgb)
{
  std::vector<uint8_t> encoded(rgba.size());
  for(size_t index = 0; index < rgba.size(); index += 4u)
  {
    encoded[index + 0u] = srgb ? linearToSrgb8(rgba[index + 0u] / 255.0f) : rgba[index + 0u];
    encoded[index + 1u] = srgb ? linearToSrgb8(rgba[index + 1u] / 255.0f) : rgba[index + 1u];
    encoded[index + 2u] = srgb ? linearToSrgb8(rgba[index + 2u] / 255.0f) : rgba[index + 2u];
    encoded[index + 3u] = rgba[index + 3u];
  }
  require(stbi_write_png(path.c_str(), static_cast<int>(width), static_cast<int>(height), 4,
                         encoded.data(), static_cast<int>(width * 4u)) != 0,
          "PNG write failed");
}

void run(demo::GPURuntime& runtime, const Options& options)
{
  auto& device = runtime.device();
  auto& frames = runtime.frameScheduler;
  auto& queue = frames.queue();

  const bool hdr = options.format == TextureFormat::rgba16Sfloat;
  const uint32_t texelBytes = hdr ? 8u : 4u;
  const std::array<float, 4> linearColor{0.25f, 0.5f, 0.75f, 1.0f};

  std::vector<std::byte> sourceTexels(4u * texelBytes);
  if(hdr)
  {
    auto* half = reinterpret_cast<uint16_t*>(sourceTexels.data());
    for(uint32_t texel = 0; texel < 4u; ++texel)
      for(uint32_t channel = 0; channel < 4u; ++channel)
        half[texel * 4u + channel] = encodeHalf(linearColor[channel]);
  }
  else
  {
    for(uint32_t texel = 0; texel < 4u; ++texel)
      for(uint32_t channel = 0; channel < 4u; ++channel)
        sourceTexels[static_cast<size_t>(texel) * 4u + channel] =
          static_cast<std::byte>(std::lround(linearColor[channel] * 255.0f));
  }

  const auto source = device.createTexture({.format = options.format,
                                            .usage = TextureUsageFlags::sampled |
                                                     TextureUsageFlags::transferDst,
                                            .extent = {2, 2, 1},
                                            .debugName = "RenderHarness.source"});
  const auto sourceView = device.createTextureView({.image = source, .format = options.format,
                                                    .levelCount = 1, .layerCount = 1,
                                                    .debugName = "RenderHarness.source"});
  const auto target = device.createTexture({.format = options.format,
                                            .usage = TextureUsageFlags::colorAttachment |
                                                     TextureUsageFlags::transferSrc,
                                            .extent = {options.width, options.height, 1},
                                            .debugName = "RenderHarness.target"});
  const auto targetView = device.createTextureView({.image = target, .format = options.format,
                                                    .levelCount = 1, .layerCount = 1,
                                                    .debugName = "RenderHarness.target"});
  const auto upload = device.createBuffer({.size = sourceTexels.size(),
                                           .usage = BufferUsageFlags::transferSrc,
                                           .memoryUsage = MemoryUsage::cpuToGpu});
  const auto readbackBytes =
    static_cast<uint64_t>(options.width) * options.height * texelBytes;
  const auto readback = device.createBuffer({.size = readbackBytes,
                                             .usage = BufferUsageFlags::transferDst,
                                             .memoryUsage = MemoryUsage::gpuToCpu});
  const auto sampler = device.createSampler({.magFilter = Filter::nearest,
                                             .minFilter = Filter::nearest,
                                             .mipmapMode = MipmapMode::nearest,
                                             .addressModeU = AddressMode::clampToEdge,
                                             .addressModeV = AddressMode::clampToEdge,
                                             .addressModeW = AddressMode::clampToEdge,
                                             .debugName = "RenderHarness.sampler"});
  require(source && sourceView && target && targetView && upload && readback && sampler,
          "offscreen resource creation failed");

  auto mapped = device.mapBufferRange(upload, {.size = sourceTexels.size(), .mode = BufferMapMode::write});
  require(mapped.succeeded() && mapped.value.data, "source upload map failed");
  std::memcpy(mapped.value.data, sourceTexels.data(), sourceTexels.size());
  device.unmapBuffer(upload);

  const std::array<ArgumentBinding, 1> bindings{{
      {0, ArgumentType::combinedImageSampler, ShaderStage::fragment}}};
  const auto layout = device.createArgumentLayout({.bindings = bindings});
  const auto table = device.createArgumentTable({.layout = layout});
  const std::array<ArgumentWrite, 1> writes{{
      {.binding = 0, .type = ArgumentType::combinedImageSampler, .textureView = sourceView,
       .sampler = sampler, .accessIntent = ArgumentAccessIntent::sampledRead}}};
  device.updateArgumentTable(table, writes);

  const auto library = device.createShaderLibrary({
      .format = ShaderIRFormat::metalLibrary,
      .data = std::as_bytes(std::span{shader_blit_slang_metal_lib}),
      .debugName = "RenderHarness.blit"});
  require(library.isValid(), "shader library creation failed");
  const std::array<ShaderEntry, 2> stages{{
      {.stage = ShaderStage::vertex, .library = library, .entryPoint = "blitVertexMain"},
      {.stage = ShaderStage::fragment, .library = library, .entryPoint = "blitFragmentMain"}}};
  const RootBindingDesc constants{0, RootBindingKind::constants, ShaderStage::allGraphics,
                                  sizeof(float) * 4u, alignof(float) * 4u};
  const PipelineBindingSchemaStorage schema{std::span{&layout, 1}, std::span{&constants, 1}};
  const std::array<BlendAttachmentState, 1> blendStates{{
      {.blendEnable = false, .colorWriteMask = ColorComponentFlags::all}}};
  const std::array<DynamicState, 2> dynamicStates{{DynamicState::viewport, DynamicState::scissor}};
  const std::array<TextureFormat, 1> colorFormats{{options.format}};
  const auto pipeline = device.createGraphicsPipeline({
      .shaderStages = stages,
      .vertexInput = VertexInputLayoutDesc{},
      .rasterState = {.topology = PrimitiveTopology::triangleList, .cullMode = CullMode::none},
      .depthState = DepthState{},
      .blendStates = blendStates,
      .dynamicStates = dynamicStates,
      .renderingInfo = {.colorFormats = colorFormats, .depthFormat = TextureFormat::undefined},
      .bindingSchema = schema.view()});
  require(pipeline.isValid(), "graphics pipeline creation failed");

  auto& command = frames.beginFrame();
  const TextureSubresourceRange range{TextureAspect::color, 0, 1, 0, 1};
  const std::array<TextureBarrier, 1> toTransferDst{{
      {.texture = source, .before = ResourceState::Undefined,
       .after = ResourceState::TransferDst, .range = range}}};
  command.resourceBarrier(toTransferDst, {});
  auto* copy = command.beginComputePass();
  copy->copyBufferToTexture({.buffer = upload, .texture = source, .mipLevel = 0,
                             .baseArrayLayer = 0, .layerCount = 1, .width = 2, .height = 2,
                             .depth = 1});
  command.endEncoding();
  command.barrier(StageFlags::transfer, StageFlags::all, HazardFlags::textureWrites);
  const std::array<TextureBarrier, 1> toShaderRead{{
      {.texture = source, .before = ResourceState::TransferDst,
       .after = ResourceState::ShaderRead, .range = range}}};
  command.resourceBarrier(toShaderRead, {});

  const std::array<TextureBarrier, 1> toColorAttachment{{
      {.texture = target, .before = ResourceState::Undefined,
       .after = ResourceState::ColorAttachment, .range = range}}};
  command.resourceBarrier(toColorAttachment, {});
  const RenderTargetDesc colorTarget{.texture = target, .view = targetView,
                                     .state = ResourceState::ColorAttachment,
                                     .loadOp = LoadOp::clear, .storeOp = StoreOp::store,
                                     .clearColor = {0.0f, 0.0f, 0.0f, 1.0f}};
  auto* render = command.beginRenderPass(RenderPassDesc{
      .renderArea = {{0, 0}, {options.width, options.height}},
      .colorTargets = std::span{&colorTarget, 1},
      .depthTarget = nullptr});
  render->setViewport(Viewport{0.0f, 0.0f, static_cast<float>(options.width),
                               static_cast<float>(options.height), 0.0f, 1.0f});
  render->setScissor(Rect2D{{0, 0}, {options.width, options.height}});
  render->setPipeline(pipeline);
  render->setArgumentTable(ShaderStage::allGraphics, 0, table);
  const std::array<float, 4> sourceUvRect{0.0f, 0.0f, 1.0f, 1.0f};
  render->setRootConstants(ShaderStage::allGraphics, 0, std::as_bytes(std::span{sourceUvRect}));
  render->draw(DrawDesc{.vertexCount = 3});
  command.endEncoding();
  command.barrier(StageFlags::rasterColorOut, StageFlags::transfer, HazardFlags::textureWrites);
  const std::array<TextureBarrier, 1> toTransferSrc{{
      {.texture = target, .before = ResourceState::ColorAttachment,
       .after = ResourceState::TransferSrc, .range = range}}};
  command.resourceBarrier(toTransferSrc, {});
  copy = command.beginComputePass();
  copy->copyTextureToBuffer({.buffer = readback, .texture = target, .mipLevel = 0,
                             .baseArrayLayer = 0, .layerCount = 1,
                             .width = options.width, .height = options.height, .depth = 1});
  command.endEncoding();

  const auto token = frames.submitFrame(command);
  require(token.isValid(), "offscreen submit failed");
  frames.waitForFrame(0);
  require(queue.isComplete(token), "offscreen submission incomplete");
  std::cerr << "[RenderHarness] rendered token=" << token.value << " size="
            << options.width << 'x' << options.height << '\n';

  std::vector<std::byte> pixels(static_cast<size_t>(readbackBytes));
  mapped = device.mapBufferRange(readback, {.size = readbackBytes, .mode = BufferMapMode::read});
  require(mapped.succeeded() && mapped.value.data, "readback map failed");
  std::memcpy(pixels.data(), mapped.value.data, pixels.size());
  device.unmapBuffer(readback);

  float maxError = 0.0f;
  const auto pixelsCount = static_cast<size_t>(options.width) * options.height;
  if(hdr)
  {
    std::vector<uint16_t> halfPixels(pixelsCount * 4u);
    std::memcpy(halfPixels.data(), pixels.data(), pixels.size());
    for(size_t texel = 0; texel < pixelsCount; ++texel)
      for(uint32_t channel = 0; channel < 4u; ++channel)
        maxError = std::max(maxError, std::fabs(decodeHalf(halfPixels[texel * 4u + channel])
                                               - linearColor[channel]));
    writePfm(options.output, options.width, options.height, halfPixels);
  }
  else
  {
    std::vector<uint8_t> rgba(pixelsCount * 4u);
    std::memcpy(rgba.data(), pixels.data(), pixels.size());
    for(size_t texel = 0; texel < pixelsCount; ++texel)
      for(uint32_t channel = 0; channel < 4u; ++channel)
        maxError = std::max(maxError,
                            std::fabs(static_cast<float>(rgba[texel * 4u + channel]) / 255.0f
                                      - linearColor[channel]));
    writePng(options.output, options.width, options.height, rgba, options.srgb);
  }
  require(maxError <= (hdr ? 1e-3f : 1.5f / 255.0f), "offscreen output color mismatch");
  std::cerr << "[RenderHarness] verify pixels=" << pixelsCount << " max-error=" << maxError << '\n';

  device.destroyPipeline(pipeline);
  device.destroyShaderLibrary(library);
  device.destroyArgumentTable(table);
  device.destroyArgumentLayout(layout);
  device.destroySampler(sampler);
  device.destroyBuffer(readback);
  device.destroyBuffer(upload);
  device.destroyTextureView(targetView);
  device.destroyTextureView(sourceView);
  device.destroyTexture(target);
  device.destroyTexture(source);
}

// --- H04 phase 3: legacy pipeline adapter --------------------------------
// Drives the real GPUDrivenRenderer/PassExecutor pipeline from explicit
// RenderParams with no WSI. It mirrors the hidden-window automation capture
// (warmup + motion + hold frames at a fixed dt) so H05 can compare the two
// paths on identical scene, camera, quality and frame index.

struct LegacyOptions
{
  uint32_t width{64};
  uint32_t height{48};
  uint32_t warmup{8};
  uint32_t motion{24};
  uint32_t hold{8};
  uint32_t dumpFrame{UINT32_MAX}; // default: the settled (last) frame
  std::string automation{};
  std::string scene{"resources/GLTF_Sponza/sponza.gltf"};
  std::string output{"out/h04/phase3/legacy.png"};
  bool taa{false};
  bool noDdgi{false};
  bool noPost{false};
  // Diagnostic: extra frames rendered before the automation sequence, used to
  // probe how much of a residual image delta comes from temporal accumulation
  // starting at a different frame counter.
  uint32_t preroll{0};

  [[nodiscard]] uint32_t totalFrames() const { return warmup + motion + hold; }
};

// Mirrors MinimalLatestApp::automationPoseForFrame for the two camera
// trajectories the smoke runbooks use. Single source of the numbers is the
// app; keep them in sync (A005 records the capture profile).
struct AutomationPose
{
  glm::vec3 position{8.0f, 1.5f, 0.0f};
  float yaw{180.0f};
  float pitch{0.0f};
};

AutomationPose automationPose(const LegacyOptions& options, uint64_t frame)
{
  AutomationPose start{};
  const bool translate = options.automation == "csm-translate-stop";
  const bool rotate = options.automation == "csm-rotate-stop";
  if(!translate && !rotate)
    return start;
  AutomationPose finish = start;
  if(translate)
    finish.position.z += 1.0f;
  else
    finish.yaw += 8.0f;
  const uint64_t motionStart = options.warmup;
  const uint64_t motionEnd = motionStart + options.motion;
  if(frame < motionStart)
    return start;
  if(frame >= motionEnd)
    return finish;
  const float progress = static_cast<float>(frame - motionStart + 1u)
                       / static_cast<float>(options.motion);
  AutomationPose pose;
  pose.position = glm::mix(start.position, finish.position, progress);
  pose.yaw = glm::mix(start.yaw, finish.yaw, progress);
  pose.pitch = glm::mix(start.pitch, finish.pitch, progress);
  return pose;
}

void runScene(const demo::RendererCreateResult& session, const LegacyOptions& options)
{
  require(options.totalFrames() > 0u, "legacy automation needs at least one frame");
  require(session.renderer->initializeHeadless({options.width, options.height}, TextureFormat::rgba8Unorm),
          "headless renderer initialization failed");
  std::cerr << "[RenderHarness] renderer=" << demo::rendererName(session.renderer->support().type) << '\n';
  std::cerr << "[RenderHarness] legacy headless=1 ring="
            << session.telemetry->frameSlotCount() << " swapchain=0 surface=0 imGui=0\n";

  demo::GltfLoader loader;
  demo::GltfModel model;
  require(loader.load(options.scene, model), "headless glTF load failed");

  // Same projection options the editor uses for a document load
  // (SceneProjection: buildMeshlets + buildMeshLod), so the GPU scene layout
  // matches the hidden-window path instead of the legacy Android upload path.
  demo::SceneAssetBuilder::BuildOptions buildOptions;
  buildOptions.buildMeshlets = true;
  buildOptions.buildMeshLod = true;
  auto asset = std::make_shared<demo::SceneAsset>(
    demo::SceneAssetBuilder::build(model, buildOptions));
  demo::SceneUploadPlanner planner;
  demo::SceneUploadPlan plan = planner.build(demo::makeSceneAssetView(*asset)).plan;
  const demo::SceneUploadPlanValidationResult validation =
    demo::SceneUploadPlanner::validate(demo::makeSceneAssetView(*asset), plan);
  require(validation.valid, "legacy scene upload plan failed validation");

  demo::SceneUploadResult upload;
  session.sceneUpload->executeUploadCommand([&](demo::rhi::CommandBuffer& cmd) {
    upload = session.sceneUpload->commitSceneUploadPlan(*asset, plan, cmd);
  });
  session.sceneUpload->waitForIdle();

  // Match the app's automation schedule: the fallback step keeps every raster
  // substitute and only runs PrepareLights + DeferredCombine.
  const bool rayQueryInCompute =
    session.giDebug->supportsRayQueryInCompute();
  session.referenceControl->setIntroSchedule(demo::introBuildSchedule(
    {.mode = demo::IntroMode::Realtime,
     .step = demo::kIntroFallbackStep,
     .rayTracingAvailable = rayQueryInCompute,
     .desktopTarget = true}));
  if(options.noDdgi)
    session.giDebug->setDDGIEnabled(false);

  demo::Camera camera;
  camera.setClipSpaceConvention(demo::clipspace::BackendConvention::metal);
  camera.setPerspective(45.0f,
                        static_cast<float>(options.width) / static_cast<float>(options.height),
                        0.1f, 100.0f);

  demo::DirectionalLightSettings lightSettings{};
  if(!demo::applyPrimarySceneDirectionalLight(asset->lights, asset->nodes,
                                             std::span<const demo::GltfNodeData>{},
                                             lightSettings))
  {
    lightSettings.color = glm::vec3(0.0f);
    lightSettings.ambient = glm::vec3(0.0f);
  }

  const float fixedDt = 1.0f / 60.0f;
  const uint32_t dumpFrame = options.dumpFrame == UINT32_MAX
                               ? options.totalFrames() - 1u
                               : std::min<uint32_t>(options.dumpFrame,
                                                    options.totalFrames() - 1u);
  shaderio::CameraUniforms cameraUniforms{};
  const auto renderFrame = [&](const AutomationPose& pose, float timeSeconds)
  {
    camera.setPosition(pose.position);
    camera.setYawPitch(pose.yaw, pose.pitch);
    demo::populateCameraUniforms(camera.getViewMatrix(), camera.getProjectionMatrix(),
                                camera.getPosition(), cameraUniforms);

    demo::RenderParams params{};
    params.viewportSize = {options.width, options.height};
    params.deltaTime = fixedDt;
    params.timeSeconds = timeSeconds;
    params.renderUi = false;
    params.cameraUniforms = &cameraUniforms;
    params.lightSettings = lightSettings;
    params.sceneLights = asset->lights;
    params.sceneLightSceneNodes = asset->nodes;
    auto& debug = params.debugOptions;
    debug.enableGPUFrustumCulling = false;
    debug.enableGPUOcclusionCulling = false;
    debug.enableGPUMeshletOcclusionCulling = false;
    debug.enableIBL = false;
    debug.enableSSR = false;
    if(options.noPost)
    {
      debug.enablePostProcessing = false;
      debug.enableTAA = false;
      debug.upscalingMode = 0;
    }
    else if(options.taa)
    {
      debug.enablePostProcessing = true;
      debug.enableTAA = true;
      debug.upscalingMode = 1;
    }
    if(options.noDdgi)
    {
      debug.ddgiDebugVisualize = false;
      debug.flaxGIDebugOverlayEnabled = false;
      debug.flaxGIDebugViewMask = 0u;
      debug.flaxGIDebugMode = 0;
      debug.flaxGIDebugTelemetryEnabled = false;
    }
    demo::RenderOutput frameOutput{};
    session.renderer->record({&params}, frameOutput);
    require(frameOutput.recorded, "headless scene frame not submitted");
  };
  for(uint32_t preroll = 0; preroll < options.preroll; ++preroll)
    renderFrame(automationPose(options, 0u), -static_cast<float>(options.preroll - preroll) * fixedDt);
  for(uint32_t frame = 0; frame < options.totalFrames(); ++frame)
  {
    renderFrame(automationPose(options, frame), static_cast<float>(frame) * fixedDt);

    if(frame == dumpFrame)
    {
      // The app dumps the settled frame after its submission, through the
      // upload manager's own copy submission.
      session.outputCapture->requestOutputTextureDump(options.output.c_str());
      const bool dumped = session.outputCapture->flushPendingOutputTextureDump();
      std::cerr << "[FRAME_DUMP] marker=" << (dumped ? "written" : "failed")
                << " path=" << options.output << " frame=" << frame << '\n';
      require(dumped, "headless legacy pipeline dump failed");
    }
  }
  session.sceneUpload->waitForIdle();
  // A301/M02-107: expose the visibility lifecycle counters for the validator. They are
  // observable state, not a test hook: the same accessor is what a runbook would read.
  {
    const demo::VisibilityDiagnostics& diagnostics =
      session.telemetry->visibilityDiagnostics();
    std::cerr << "[RenderHarness] visibility counters ring-alloc=" << diagnostics.ringAllocations
              << " slot-reuse=" << diagnostics.slotReuse
              << " readbacks=" << diagnostics.readbacks
              << " readbacks-pending=" << diagnostics.readbacksPending
              << " readback-age=" << diagnostics.readbackAgeFrames << '\n';
  }
  std::cerr << "[RenderHarness] legacy frames=" << options.totalFrames()
            << " dump-frame=" << dumpFrame << " size=" << options.width << 'x'
            << options.height << " scene=" << options.scene << '\n';
  std::cerr << "[RenderHarness] legacy shutdown begin\n";
  session.renderer->shutdown();
  std::cerr << "[RenderHarness] legacy complete\n";
}

} // namespace

int main(int argc, char** argv)
{
  // Legacy-adapter flags. They are parsed separately so the phase-1 offscreen
  // contract keeps its own argument set; in legacy mode we return before the
  // phase-1 parser ever sees them.
  LegacyOptions legacy;
  bool legacyMode = false;
  demo::RendererType sceneRenderer = demo::RendererType::legacyGpuDriven;
  try
  {
    for(int index = 1; index < argc; ++index)
    {
      const std::string_view arg{argv[index]};
      const auto next = [&](const char* what) -> std::string_view {
        if(index + 1 >= argc)
          throw std::runtime_error(std::string("missing value for ") + what);
        return std::string_view{argv[++index]};
      };
      if(arg == "--legacy-device" || arg == "--hmobile-device")
      {
        require(!legacyMode, "choose exactly one headless scene renderer");
        legacyMode = true;
        if(arg == "--hmobile-device") sceneRenderer = demo::RendererType::hmobile;
      }
      else if(arg == "--width")
        legacy.width = static_cast<uint32_t>(std::stoul(std::string(next("--width"))));
      else if(arg == "--height")
        legacy.height = static_cast<uint32_t>(std::stoul(std::string(next("--height"))));
      else if(arg == "--warmup")
        legacy.warmup = static_cast<uint32_t>(std::stoul(std::string(next("--warmup"))));
      else if(arg == "--motion")
        legacy.motion = static_cast<uint32_t>(std::stoul(std::string(next("--motion"))));
      else if(arg == "--hold")
        legacy.hold = static_cast<uint32_t>(std::stoul(std::string(next("--hold"))));
      else if(arg == "--dump-frame")
        legacy.dumpFrame = static_cast<uint32_t>(std::stoul(std::string(next("--dump-frame"))));
      else if(arg == "--scene")
        legacy.scene = std::string(next("--scene"));
      else if(arg == "--taa")
        legacy.taa = true;
      else if(arg == "--no-ddgi")
        legacy.noDdgi = true;
      else if(arg == "--no-post")
        legacy.noPost = true;
      else if(arg == "--preroll")
        legacy.preroll = static_cast<uint32_t>(std::stoul(std::string(next("--preroll"))));
      else if(arg.starts_with("--automation="))
        legacy.automation = std::string(arg.substr(std::string_view{"--automation="}.size()));
      else if(arg == "--output")
        legacy.output = std::string(next("--output"));
    }
  }
  catch(const std::exception& error)
  {
    std::cerr << "[RenderHarness] argument error: " << error.what() << '\n';
    return 2;
  }

  if(legacyMode)
  {
    try
    {
      auto session = demo::RendererFactory::create(sceneRenderer, demo::rhi::BackendType::metal);
      require(bool(session), session.diagnostic.c_str());
      runScene(session, legacy);
      std::cerr << "[MGIP_SHUTDOWN] begin\n";
      std::cerr << "[MGIP_SHUTDOWN] app-released\n";
      return 0;
    }
    catch(const std::exception& error)
    {
      std::cerr << "[RenderHarness] scene renderer failed: " << error.what() << '\n';
      return 1;
    }
  }
  try
  {
    const Options options = parseArguments(argc, argv);
    demo::GPURuntime runtime;
    runtime.initOwned(demo::rhi::createDevice(demo::rhi::BackendType::metal),
                      {.enableValidationLayers = true}, 1);
    std::cerr << "[RenderHarness] device=" << runtime.device().getDeviceName()
              << " owns-device=" << (runtime.ownsDevice() ? 1 : 0) << '\n';
    // The headless presentation component exists but is never acquired or
    // presented: this proves the graphics path needs no WSI.
    demo::Presentation presentation;
    require(presentation.headless(), "headless presentation expected");
    std::cerr << "[RenderHarness] config size=" << options.width << 'x' << options.height
              << " format=" << formatName(options.format)
              << " colorspace=" << (options.srgb ? "srgb" : "linear") << '\n';
    std::cerr << "[RenderHarness] wsi window=0 surface=0 swapchain=0 imGui=0 editor=0\n";
    std::cerr << "[RenderHarness] present acquire=" << presentation.acquireCount
              << " present=" << presentation.presentCount << '\n';
    require(presentation.acquireCount == 0 && presentation.presentCount == 0,
            "headless harness must not acquire or present");

    run(runtime, options);
    std::cerr << "[RenderHarness] output path=" << options.output << '\n';
    std::cerr << "[RenderHarness] complete\n[MGIP_SHUTDOWN] begin\n";
    presentation.shutdown();
    runtime.shutdown();
    std::cerr << "[MGIP_SHUTDOWN] app-released\n";
    return 0;
  }
  catch(const std::exception& error)
  {
    std::cerr << "[RenderHarness] failed: " << error.what() << '\n';
    return 1;
  }
}
