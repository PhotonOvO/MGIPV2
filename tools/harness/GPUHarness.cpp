// H03: shared runtime without application, window, surface, swapchain or scene.
#include "render/GPURuntime.h"
#include "render/Presentation.h"
#include "rhi/RHICommandBuffer.h"
#include "rhi/RHIDevice.h"
#include "rhi/RHIFactory.h"
#include "shaders/shader_io.h"
#include "_autogen/shader.bitonic_sort.slang.metallib.h"
#include "_autogen/shader.blit.slang.metallib.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace {
using namespace demo::rhi;
constexpr uint32_t count = 128;
constexpr size_t bytes = count * sizeof(uint32_t);
static_assert(sizeof(BitonicSortPushConstants) == 16);

// A swapchain whose present always reports out-of-date. H03 uses it to prove
// that a present failure after a successful submit does not invalidate the
// submission or retire its resources early. It owns no surface.
class FailingSwapchain final : public demo::rhi::Swapchain
{
public:
  demo::rhi::AcquireResult acquireNextImage() override
  {
    return demo::rhi::AcquireResult{.texture = {}, .imageIndex = 0,
                              .status = demo::rhi::AcquireResult::Status::success};
  }
  demo::rhi::PresentResult present() override
  {
    return demo::rhi::PresentResult{.status = demo::rhi::PresentResult::Status::outOfDate};
  }
  void requestRebuild() override { m_needsRebuild = true; }
  [[nodiscard]] bool needsRebuild() const override { return m_needsRebuild; }
  void rebuild() override { m_needsRebuild = false; }
  [[nodiscard]] demo::rhi::TextureHandle currentTexture() const override { return {}; }
  [[nodiscard]] demo::rhi::Extent2D getExtent() const override { return {16, 16}; }
  [[nodiscard]] uint32_t getMaxFramesInFlight() const override { return 3; }
  [[nodiscard]] uint32_t getRequestedImageCount() const override { return 3; }
  [[nodiscard]] demo::rhi::TextureFormat getFormat() const override
  {
    return demo::rhi::TextureFormat::bgra8Unorm;
  }

private:
  bool m_needsRebuild{false};
};

void require(bool ok, const char* message)
{
  if(!ok)
    throw std::runtime_error(message);
}

// A112 graphics coverage: an offscreen RGBA8 render pass draws a fullscreen
// triangle that samples a uniform source texture, then the result is copied
// back to host memory. No window, surface or swapchain participates.
void runGraphics(demo::GPURuntime& runtime)
{
  auto& device = runtime.device();
  auto& frames = runtime.frameScheduler;
  auto& queue = frames.queue();

  constexpr uint32_t side = 16;
  constexpr uint32_t texels = side * side;
  constexpr uint32_t texelBytes = 4;
  const std::array<uint8_t, texelBytes> sourceColor{0x20, 0xA0, 0xE0, 0xFF};

  std::array<uint8_t, 4 * texelBytes> sourcePixels{};
  for(uint32_t texel = 0; texel < 4; ++texel)
    std::memcpy(sourcePixels.data() + texel * texelBytes, sourceColor.data(), texelBytes);

  const auto source = device.createTexture({.format = TextureFormat::rgba8Unorm,
                                            .usage = TextureUsageFlags::sampled |
                                                     TextureUsageFlags::transferDst,
                                            .extent = {2, 2, 1},
                                            .debugName = "GraphicsHarness.source"});
  const auto sourceView = device.createTextureView({.image = source,
                                                    .format = TextureFormat::rgba8Unorm,
                                                    .levelCount = 1,
                                                    .layerCount = 1,
                                                    .debugName = "GraphicsHarness.source"});
  const auto destination = device.createTexture({.format = TextureFormat::rgba8Unorm,
                                                 .usage = TextureUsageFlags::colorAttachment |
                                                          TextureUsageFlags::transferSrc,
                                                 .extent = {side, side, 1},
                                                 .debugName = "GraphicsHarness.target"});
  const auto destinationView = device.createTextureView({.image = destination,
                                                         .format = TextureFormat::rgba8Unorm,
                                                         .levelCount = 1,
                                                         .layerCount = 1,
                                                         .debugName = "GraphicsHarness.target"});
  const auto upload = device.createBuffer({.size = sourcePixels.size(),
                                           .usage = BufferUsageFlags::transferSrc,
                                           .memoryUsage = MemoryUsage::cpuToGpu});
  const auto readback = device.createBuffer({.size = texels * texelBytes,
                                             .usage = BufferUsageFlags::transferDst,
                                             .memoryUsage = MemoryUsage::gpuToCpu});
  const auto sampler = device.createSampler({.magFilter = Filter::nearest,
                                             .minFilter = Filter::nearest,
                                             .mipmapMode = MipmapMode::nearest,
                                             .addressModeU = AddressMode::clampToEdge,
                                             .addressModeV = AddressMode::clampToEdge,
                                             .addressModeW = AddressMode::clampToEdge,
                                             .debugName = "GraphicsHarness.sampler"});
  require(source && destination && upload && readback && sourceView && destinationView && sampler,
          "graphics resource creation failed");

  auto mapped = device.mapBufferRange(upload, {.size = sourcePixels.size(), .mode = BufferMapMode::write});
  require(mapped.succeeded() && mapped.value.data, "graphics upload map failed");
  std::memcpy(mapped.value.data, sourcePixels.data(), sourcePixels.size());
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
      .debugName = "GraphicsHarness.blit"});
  require(library.isValid(), "graphics shader library creation failed");
  const std::array<ShaderEntry, 2> stages{{
      {.stage = ShaderStage::vertex, .library = library, .entryPoint = "blitVertexMain"},
      {.stage = ShaderStage::fragment, .library = library, .entryPoint = "blitFragmentMain"}}};
  const RootBindingDesc constants{0, RootBindingKind::constants, ShaderStage::allGraphics,
                                  sizeof(float) * 4u, alignof(float) * 4u};
  const PipelineBindingSchemaStorage schema{std::span{&layout, 1}, std::span{&constants, 1}};
  const std::array<BlendAttachmentState, 1> blendStates{{
      {.blendEnable = false, .colorWriteMask = ColorComponentFlags::all}}};
  const std::array<DynamicState, 2> dynamicStates{{DynamicState::viewport, DynamicState::scissor}};
  const std::array<TextureFormat, 1> colorFormats{{TextureFormat::rgba8Unorm}};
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
      {.texture = destination, .before = ResourceState::Undefined,
       .after = ResourceState::ColorAttachment, .range = range}}};
  command.resourceBarrier(toColorAttachment, {});
  const RenderTargetDesc colorTarget{.texture = destination, .view = destinationView,
                                     .state = ResourceState::ColorAttachment,
                                     .loadOp = LoadOp::clear, .storeOp = StoreOp::store,
                                     .clearColor = {0.0f, 0.0f, 0.0f, 1.0f}};
  auto* render = command.beginRenderPass(RenderPassDesc{
      .renderArea = {{0, 0}, {side, side}},
      .colorTargets = std::span{&colorTarget, 1},
      .depthTarget = nullptr});
  render->setViewport(Viewport{0.0f, 0.0f, static_cast<float>(side), static_cast<float>(side), 0.0f, 1.0f});
  render->setScissor(Rect2D{{0, 0}, {side, side}});
  render->setPipeline(pipeline);
  render->setArgumentTable(ShaderStage::allGraphics, 0, table);
  const std::array<float, 4> sourceUvRect{0.0f, 0.0f, 1.0f, 1.0f};
  render->setRootConstants(ShaderStage::allGraphics, 0, std::as_bytes(std::span{sourceUvRect}));
  render->draw(DrawDesc{.vertexCount = 3});
  command.endEncoding();
  command.barrier(StageFlags::rasterColorOut, StageFlags::transfer, HazardFlags::textureWrites);
  const std::array<TextureBarrier, 1> toTransferSrc{{
      {.texture = destination, .before = ResourceState::ColorAttachment,
       .after = ResourceState::TransferSrc, .range = range}}};
  command.resourceBarrier(toTransferSrc, {});
  copy = command.beginComputePass();
  copy->copyTextureToBuffer({.buffer = readback, .texture = destination, .mipLevel = 0,
                             .baseArrayLayer = 0, .layerCount = 1, .width = side,
                             .height = side, .depth = 1});
  command.endEncoding();

  const auto token = frames.submitFrame(command);
  require(token.isValid(), "graphics submit failed");
  frames.waitForFrame(0);
  require(queue.isComplete(token), "graphics submission incomplete");
  std::cerr << "[GPUHarness] graphics submitted token=" << token.value << " draw=fullscreen-triangle\n";

  std::array<uint8_t, texels * texelBytes> result{};
  mapped = device.mapBufferRange(readback, {.size = result.size(), .mode = BufferMapMode::read});
  require(mapped.succeeded() && mapped.value.data, "graphics readback map failed");
  std::memcpy(result.data(), mapped.value.data, result.size());
  device.unmapBuffer(readback);
  for(uint32_t texel = 0; texel < texels; ++texel)
  {
    const uint8_t* pixel = result.data() + texel * texelBytes;
    if(std::memcmp(pixel, sourceColor.data(), texelBytes) != 0)
    {
      std::cerr << "graphics mismatch texel=" << texel << " got=("
                << unsigned(pixel[0]) << ',' << unsigned(pixel[1]) << ','
                << unsigned(pixel[2]) << ',' << unsigned(pixel[3]) << ")\n";
      throw std::runtime_error("graphics readback mismatch");
    }
  }
  std::cerr << "[GPUHarness] graphics verified pixels=" << texels << " token=" << token.value << '\n';

  device.destroyPipeline(pipeline);
  device.destroyShaderLibrary(library);
  device.destroyArgumentTable(table);
  device.destroyArgumentLayout(layout);
  device.destroySampler(sampler);
  device.destroyBuffer(readback);
  device.destroyBuffer(upload);
  device.destroyTextureView(destinationView);
  device.destroyTextureView(sourceView);
  device.destroyTexture(destination);
  device.destroyTexture(source);
}

// A105: the UploadManager owns an independent staging ring and its own
// synchronization. Stage a host pattern through it, flush on its own ring, then
// read the destination back through the frame ring.
void runUploadManager(demo::GPURuntime& runtime)
{
  auto& device = runtime.device();
  auto& frames = runtime.frameScheduler;
  auto& queue = frames.queue();

  constexpr uint32_t words = 32;
  std::array<uint32_t, words> pattern{};
  for(uint32_t index = 0; index < words; ++index)
    pattern[index] = index * 7u + 3u;

  const auto target = device.createBuffer({.size = sizeof(pattern),
                                           .usage = BufferUsageFlags::transferDst |
                                                    BufferUsageFlags::transferSrc,
                                           .memoryUsage = MemoryUsage::gpuOnly});
  const auto readback = device.createBuffer({.size = sizeof(pattern),
                                             .usage = BufferUsageFlags::transferDst,
                                             .memoryUsage = MemoryUsage::gpuToCpu});
  require(target && readback, "upload-manager buffer allocation failed");

  const rhi::SubmissionToken upload = runtime.uploadManager.stageAndExecuteTransfer(
      std::as_bytes(std::span{pattern}),
      [&](CommandBuffer& command, const demo::UploadManager::StagingSlice& slice)
      {
        auto* copy = command.beginComputePass();
        copy->copyBuffer(slice.buffer, slice.offset, target, 0, slice.size);
        command.endEncoding();
      });
  require(upload.isValid(), "upload-manager upload did not return a token");

  auto& command = frames.beginFrame();
  auto* copy = command.beginComputePass();
  copy->copyBuffer(target, 0, readback, 0, sizeof(pattern));
  command.endEncoding();
  const auto token = frames.submitFrame(
      command, rhi::SubmitWaitPoint{.submission = upload,
                                    .stage = rhi::SubmitStage::transfer});
  require(token.isValid(), "upload-manager submit failed");
  frames.waitForFrame(0);
  require(queue.isComplete(token), "upload-manager submission incomplete");

  std::array<uint32_t, words> result{};
  auto mapped = device.mapBufferRange(readback, {.size = sizeof(result), .mode = BufferMapMode::read});
  require(mapped.succeeded() && mapped.value.data, "upload-manager readback map failed");
  std::memcpy(result.data(), mapped.value.data, sizeof(result));
  device.unmapBuffer(readback);
  require(result == pattern, "upload-manager staging copy mismatch");
  std::cerr << "[GPUHarness] upload-manager staged-bytes=" << sizeof(pattern)
            << " token=" << token.value << " verified\n";

  device.destroyBuffer(readback);
  device.destroyBuffer(target);
}

// A106: the frame slot owns its transient memory. beginFrame() resets the slot
// allocator after waiting that slot's submission, so allocation reuses the same
// ring next frame. Growth is a re-init with a larger buffer.
void runTransientAllocator(demo::GPURuntime& runtime)
{
  auto& device = runtime.device();
  auto& transient = runtime.frameScheduler.transientAllocator(0);
  const uint32_t capacity = transient.getCapacity();
  require(capacity >= 1024u, "frame slot transient allocator is too small");

  const demo::TransientAllocator::Allocation first = transient.allocate(512u, 256u);
  const demo::TransientAllocator::Allocation second = transient.allocate(512u, 256u);
  require(first.offset == 0u && second.offset >= 512u, "transient allocations overlap");
  require(first.handle == transient.getBufferHandle() && first.handle == second.handle,
          "frame slot transient handle is unstable");

  transient.reset();
  const demo::TransientAllocator::Allocation reused = transient.allocate(512u, 256u);
  require(reused.offset == 0u, "frame slot transient allocator did not reuse its ring");
  std::cerr << "[GPUHarness] transient-allocator capacity=" << capacity
            << " reuse-offset=" << reused.offset << " verified\n";

  demo::TransientAllocator growing;
  growing.init(device, 256u);
  const uint32_t smallCapacity = growing.getCapacity();
  require(growing.allocate(200u, 16u).offset == 0u, "small transient allocation failed");
  growing.destroy();
  growing.init(device, 4096u);
  const demo::TransientAllocator::Allocation big = growing.allocate(2048u, 16u);
  require(growing.getCapacity() == 4096u && big.offset == 0u, "transient growth failed");
  growing.destroy();
  std::cerr << "[GPUHarness] transient-allocator growth-from=" << smallCapacity
            << " to=4096 verified\n";
}

void run(demo::GPURuntime& runtime, bool injectMismatch)
{
  auto& device = runtime.device();
  auto& frames = runtime.frameScheduler;
  auto& queue = frames.queue();
  const auto head = queue.lastSubmittedToken();
  auto& discarded = frames.beginFrame();
  require(frames.abandonFrame(discarded) && !frames.isRecording()
          && queue.lastSubmittedToken() == head && !frames.currentFrameToken().isValid(),
          "abandon changed submission state");
  std::cerr << "[GPUHarness] abandoned slot=0\n";
  const auto upload = device.createBuffer({.size = 2 * bytes, .usage = BufferUsageFlags::transferSrc,
                                          .memoryUsage = MemoryUsage::cpuToGpu});
  const auto readback = device.createBuffer({.size = 2 * bytes, .usage = BufferUsageFlags::transferDst,
                                            .memoryUsage = MemoryUsage::gpuToCpu});
  const BufferDesc storage{.size = bytes, .usage = BufferUsageFlags::storage |
      BufferUsageFlags::transferDst | BufferUsageFlags::transferSrc,
      .allowArgumentTableBinding = true, .structuredElementStride = sizeof(uint32_t)};
  const auto keys = device.createBuffer(storage);
  const auto values = device.createBuffer(storage);
  require(upload && readback && keys && values, "buffer allocation failed");

  const std::array<ArgumentBinding, 2> bindings{{
      {0, ArgumentType::storageBuffer, ShaderStage::compute},
      {1, ArgumentType::storageBuffer, ShaderStage::compute}}};
  const auto layout = device.createArgumentLayout({.bindings = bindings});
  const auto table = device.createArgumentTable({.layout = layout});
  const std::array<ArgumentWrite, 2> writes{{
      {.binding = 0, .type = ArgumentType::storageBuffer, .buffer = keys, .size = bytes,
       .accessIntent = ArgumentAccessIntent::readWrite},
      {.binding = 1, .type = ArgumentType::storageBuffer, .buffer = values, .size = bytes,
       .accessIntent = ArgumentAccessIntent::readWrite}}};
  device.updateArgumentTable(table, writes);
  const auto library = device.createShaderLibrary({
      .format = ShaderIRFormat::metalLibrary,
      .data = std::as_bytes(std::span{shader_bitonic_sort_slang_metal_lib}),
      .debugName = "GPUHarness.bitonic"});
  const RootBindingDesc constants{0, RootBindingKind::constants, ShaderStage::compute,
                                 sizeof(BitonicSortPushConstants), alignof(BitonicSortPushConstants)};
  const PipelineBindingSchemaStorage schema{std::span{&layout, 1}, std::span{&constants, 1}};
  const auto pipeline = device.createComputePipeline({
      .shaderStage = {.stage = ShaderStage::compute, .library = library, .entryPoint = "bitonicSortMain"},
      .bindingSchema = schema.view(), .threadgroupSize = {64, 1, 1}, .specializationVariant = 0x6401u});
  require(pipeline.isValid(), "pipeline creation failed");

  SubmissionToken token{};
  for(uint32_t round = 0; round < 2; ++round)
  {
    // The preceding iteration waited for its exact token before any reuse.
    require(frames.currentFrameToken() == token, "lost slot token");
    std::array<uint32_t, count * 2> data{};
    std::array<std::pair<uint32_t, uint32_t>, count> reference{};
    for(uint32_t i = 0; i < count; ++i)
    {
      data[i] = (i * 73 + 17 + round * 31) % count;
      data[i + count] = i + round * count;
      reference[i] = {data[i], data[i + count]};
    }
    std::sort(reference.begin(), reference.end());
    if(round)
      std::reverse(reference.begin(), reference.end());
    auto mapped = device.mapBufferRange(upload, {.size = sizeof(data), .mode = BufferMapMode::write});
    require(mapped.succeeded() && mapped.value.data, "upload map failed");
    std::memcpy(mapped.value.data, data.data(), sizeof(data));
    const auto flushed = device.flushMappedBufferRange(upload, 0, sizeof(data));
    device.unmapBuffer(upload);
    require(flushed.succeeded(), "upload flush failed");

    auto& command = frames.beginFrame();
    const demo::FrameContext frameContext = runtime.frameContext(command);
    require(frameContext.isValid() && frameContext.frameIndex == frames.currentFrameIndex()
            && frameContext.commandBuffer == &command && frameContext.device == &device
            && frameContext.queue == &queue,
            "frame context does not identify the recording frame");
    if(round == 0)
      std::cerr << "[GPUHarness] frame-context index=" << frameContext.frameIndex
                << " valid=1\n";
    auto* copy = command.beginComputePass();
    copy->copyBuffer(upload, 0, keys, 0, bytes);
    copy->copyBuffer(upload, bytes, values, 0, bytes);
    command.endEncoding();
    command.barrier(StageFlags::transfer, StageFlags::compute, HazardFlags::bufferWrites);
    for(uint32_t level = 2; level <= count; level *= 2)
      for(uint32_t mask = level / 2; mask; mask /= 2)
      {
        const BitonicSortPushConstants args{count, level, mask, round};
        auto* enc = command.beginComputePass();
        enc->setPipeline(pipeline);
        enc->setArgumentTable(0, table);
        enc->setRootConstants(0, std::as_bytes(std::span{&args, 1}));
        enc->dispatch({count / 64, 1, 1});
        command.endEncoding();
        const bool last = level == count && mask == 1;
        command.barrier(StageFlags::compute, last ? StageFlags::transfer : StageFlags::compute,
                         HazardFlags::bufferWrites);
      }
    copy = command.beginComputePass();
    copy->copyBuffer(keys, 0, readback, 0, bytes);
    copy->copyBuffer(values, 0, readback, bytes, bytes);
    command.endEncoding();
    token = frames.submitFrame(command);
    require(token.isValid(), "invalid submission token");
    std::cerr << "[GPUHarness] submitted round=" << round << " token=" << token.value << '\n';
    frames.waitForFrame(0);
    require(queue.isComplete(token), "submission incomplete");
    mapped = device.mapBufferRange(readback, {.size = sizeof(data), .mode = BufferMapMode::read});
    require(mapped.succeeded() && mapped.value.data, "readback map failed");
    std::memcpy(data.data(), mapped.value.data, sizeof(data));
    device.unmapBuffer(readback);
    if(injectMismatch && round == 1)
      data[count] ^= 1;
    for(uint32_t i = 0; i < count; ++i)
      if(reference[i] != std::pair{data[i], data[count + i]})
      {
        std::cerr << "mismatch round=" << round << " index=" << i << " expected="
                  << reference[i].first << ',' << reference[i].second
                  << " actual=" << data[i] << ',' << data[count + i] << '\n';
        throw std::runtime_error("CPU/GPU mismatch");
      }
    std::cerr << "[GPUHarness] verified round=" << round << " pairs=" << count << '\n';
  }

  // H03: a present failure after a successful submit must not invalidate the
  // submit, and a buffer destroyed while its copy is still in flight must stay
  // alive until the submission token completes.
  {
    auto failing = std::make_unique<FailingSwapchain>();
    FailingSwapchain* failingRaw = failing.get();
    demo::Presentation presentation;
    presentation.adopt(std::move(failing), true);
    require(presentation.acquire(), "fake swapchain acquire failed");
    require(presentation.hasAcquiredImage, "presentation did not record acquisition");

    const auto source = device.createBuffer(
        {.size = sizeof(uint32_t), .usage = BufferUsageFlags::transferSrc,
         .memoryUsage = MemoryUsage::cpuToGpu});
    const auto destination = device.createBuffer(
        {.size = sizeof(uint32_t), .usage = BufferUsageFlags::transferDst,
         .memoryUsage = MemoryUsage::gpuToCpu});
    require(source && destination, "present-failure buffer allocation failed");
    const uint32_t sentinel = 0xC0FFEEu;
    auto written =
        device.mapBufferRange(source, {.size = sizeof(sentinel), .mode = BufferMapMode::write});
    require(written.succeeded() && written.value.data, "present-failure map failed");
    std::memcpy(written.value.data, &sentinel, sizeof(sentinel));
    device.unmapBuffer(source);

    auto& command = frames.beginFrame();
    presentation.encodePresent(command); // the fake swapchain records no drawable copy
    auto* copy = command.beginComputePass();
    copy->copyBuffer(source, 0, destination, 0, sizeof(sentinel));
    command.endEncoding();
    const auto presentToken = frames.submitFrame(command);
    require(presentToken.isValid(), "present-failure submit failed");
    // Destroy the source now that the copy is queued: retirement must hold the
    // native buffer until the token completes.
    device.destroyBuffer(source);
    const demo::Presentation::PresentStatus presented = presentation.present();
    require(presented == demo::Presentation::PresentStatus::rebuildRequested,
            "present did not report a rebuild");
    require(failingRaw->needsRebuild(), "present failure did not request swapchain rebuild");
    require(!presentation.hasAcquiredImage, "presentation kept acquisition after failure");
    std::cerr << "[GPUHarness] present-failure token=" << presentToken.value
              << " status=rebuild\n";
    frames.waitForFrame(0);
    require(queue.isComplete(presentToken), "present failure invalidated the submit");
    device.collectGarbage();
    uint32_t readbackValue = 0;
    auto read = device.mapBufferRange(
        destination, {.size = sizeof(readbackValue), .mode = BufferMapMode::read});
    require(read.succeeded() && read.value.data, "present-failure readback map failed");
    std::memcpy(&readbackValue, read.value.data, sizeof(readbackValue));
    device.unmapBuffer(destination);
    require(readbackValue == sentinel, "post-submit copy did not complete");
    std::cerr << "[GPUHarness] retire-in-flight reclaimed token=" << presentToken.value << '\n';
    presentation.shutdown();
    device.destroyBuffer(destination);
  }

  // A112: graphics render pass on an offscreen target (no surface/swapchain).
  runGraphics(runtime);

  // A105: independent upload staging ring and its own synchronization.
  runUploadManager(runtime);

  // A106: per-frame-slot transient memory reuse and growth.
  runTransientAllocator(runtime);

  device.destroyPipeline(pipeline);
  device.destroyShaderLibrary(library);
  device.destroyArgumentTable(table);
  device.destroyArgumentLayout(layout);
  device.destroyBuffer(values);
  device.destroyBuffer(keys);
  device.destroyBuffer(readback);
  device.destroyBuffer(upload);
}
} // namespace

int main(int argc, char** argv)
{
  if(argc > 2 || (argc == 2 && std::string_view(argv[1]) != "--inject-mismatch"))
    return 2;
  try
  {
    demo::GPURuntime runtime;
    runtime.initOwned(demo::rhi::createDevice(demo::rhi::BackendType::metal),
                      {.enableValidationLayers = true}, 1, 4096u);
    std::cerr << "[GPUHarness] device=" << runtime.device().getDeviceName()
              << " owns-device=" << (runtime.ownsDevice() ? 1 : 0) << '\n';
    run(runtime, argc == 2);
    std::cerr << "[GPUHarness] complete\n[MGIP_SHUTDOWN] begin\n";
    runtime.shutdown();
    std::cerr << "[MGIP_SHUTDOWN] app-released\n";
    return 0;
  }
  catch(const std::exception& error)
  {
    std::cerr << "[GPUHarness] failed: " << error.what() << '\n';
    return 1;
  }
}
