#define SDL_MAIN_HANDLED

#include "render/GPURuntime.h"
#include "rhi/RHIFactory.h"
#include "common/logger.h"
#include "_autogen/shader.blit.slang.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <memory>
#include <span>
#include <stdexcept>
#include <utility>

namespace rhi = demo::rhi;

namespace
{
using namespace demo::rhi;

void require(bool ok, const char* message)
{
  if(!ok)
    throw std::runtime_error(message);
}

struct SdlCleanup
{
  bool sdlInitialized{false};
  bool vulkanLoaded{false};

  ~SdlCleanup()
  {
    if(vulkanLoaded)
      SDL_Vulkan_UnloadLibrary();
    if(sdlInitialized)
      SDL_Quit();
  }
};
}  // namespace

int main(int, char**)
{
  SdlCleanup sdlCleanup;
  demo::GPURuntime runtime;

  try
  {
    require(SDL_Init(SDL_INIT_VIDEO), "SDL_Init(SDL_INIT_VIDEO) failed");
    sdlCleanup.sdlInitialized = true;

    require(SDL_Vulkan_LoadLibrary(nullptr), "SDL_Vulkan_LoadLibrary(nullptr) failed");
    sdlCleanup.vulkanLoaded = true;

    utils::Logger::getInstance().setLogLevel(utils::Logger::LogLevel::eINFO);

    rhi::DeviceCreateInfo deviceInfo{};
    deviceInfo.enableValidationLayers = true;

    runtime.initOwned(rhi::createDevice(rhi::BackendType::vulkan), deviceInfo, 1);

    rhi::Device& device = runtime.device();
    require(device.getBackendInfo().type == rhi::BackendType::vulkan,
            "runtime device is not Vulkan");

    demo::FrameScheduler& frames = runtime.frameScheduler;
    rhi::Queue& queue = frames.queue();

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
                                              .debugName = "OffscreenGraphics.source"});
    const auto sourceView = device.createTextureView({.image = source,
                                                      .format = TextureFormat::rgba8Unorm,
                                                      .levelCount = 1,
                                                      .layerCount = 1,
                                                      .debugName = "OffscreenGraphics.source"});
    const auto destination = device.createTexture({.format = TextureFormat::rgba8Unorm,
                                                   .usage = TextureUsageFlags::colorAttachment |
                                                            TextureUsageFlags::transferSrc,
                                                   .extent = {side, side, 1},
                                                   .debugName = "OffscreenGraphics.target"});
    const auto destinationView = device.createTextureView({.image = destination,
                                                           .format = TextureFormat::rgba8Unorm,
                                                           .levelCount = 1,
                                                           .layerCount = 1,
                                                           .debugName = "OffscreenGraphics.target"});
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
                                               .debugName = "OffscreenGraphics.sampler"});
    require(source && destination && upload && readback && sourceView && destinationView && sampler,
            "graphics resource creation failed");

    auto mapped = device.mapBufferRange(upload, {.size = sourcePixels.size(),
                                                 .mode = BufferMapMode::write});
    require(mapped.succeeded() && mapped.value.data != nullptr, "graphics upload map failed");
    std::memcpy(mapped.value.data, sourcePixels.data(), sourcePixels.size());
    require(device.flushMappedBufferRange(upload, 0, sourcePixels.size()).succeeded(),
            "graphics upload flush failed");
    device.unmapBuffer(upload);

    const std::array<ArgumentBinding, 1> bindings{{
        {0, ArgumentType::combinedImageSampler, ShaderStage::fragment}}};
    const auto layout = device.createArgumentLayout({.bindings = bindings});
    const auto table = device.createArgumentTable({.layout = layout});
    require(layout && table, "graphics argument setup failed");
    const std::array<ArgumentWrite, 1> writes{{
        {.binding = 0, .type = ArgumentType::combinedImageSampler, .textureView = sourceView,
         .sampler = sampler, .accessIntent = ArgumentAccessIntent::sampledRead}}};
    device.updateArgumentTable(table, writes);

    const auto library = device.createShaderLibrary({
        .format = ShaderIRFormat::spirv,
        .data = std::as_bytes(std::span{shader_blit_slang}),
        .debugName = "OffscreenGraphics.blit"});
    require(library.isValid(), "graphics shader library creation failed");

    const std::array<ShaderEntry, 2> stages{{
        {.stage = ShaderStage::vertex, .library = library, .entryPoint = "blitVertexMain"},
        {.stage = ShaderStage::fragment, .library = library, .entryPoint = "blitFragmentMain"}}};
    const RootBindingDesc constants{0, RootBindingKind::constants, ShaderStage::allGraphics,
                                    sizeof(float) * 4u, alignof(float) * 4u};
    const PipelineBindingSchemaStorage schema{std::span{&layout, 1}, std::span{&constants, 1}};
    const std::array<BlendAttachmentState, 1> blendStates{{
        {.blendEnable = false, .colorWriteMask = ColorComponentFlags::all}}};
    const std::array<DynamicState, 2> dynamicStates{{DynamicState::viewport,
                                                     DynamicState::scissor}};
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
    render->setViewport(Viewport{0.0f, 0.0f, static_cast<float>(side),
                                static_cast<float>(side), 0.0f, 1.0f});
    render->setScissor(Rect2D{{0, 0}, {side, side}});
    render->setPipeline(pipeline);
    render->setArgumentTable(ShaderStage::allGraphics, 0, table);
    const std::array<float, 4> sourceUvRect{0.0f, 0.0f, 1.0f, 1.0f};
    render->setRootConstants(ShaderStage::allGraphics, 0,
                             std::as_bytes(std::span{sourceUvRect}));
    render->draw(DrawDesc{.vertexCount = 3});
    command.endEncoding();
    command.barrier(StageFlags::rasterColorOut, StageFlags::transfer,
                    HazardFlags::textureWrites);
    const std::array<TextureBarrier, 1> toTransferSrc{{
        {.texture = destination, .before = ResourceState::ColorAttachment,
         .after = ResourceState::TransferSrc, .range = range}}};
    command.resourceBarrier(toTransferSrc, {});
    copy = command.beginComputePass();
    copy->copyTextureToBuffer({.buffer = readback, .texture = destination, .mipLevel = 0,
                               .baseArrayLayer = 0, .layerCount = 1, .width = side,
                               .height = side, .depth = 1});
    command.endEncoding();

    const auto receipt = frames.submitFrame(command);
    require(receipt.isValid(), "graphics submit failed");
    frames.waitForFrame(0);
    require(queue.isComplete(receipt), "graphics submission incomplete");
    device.collectGarbage();

    std::array<uint8_t, texels * texelBytes> result{};
    mapped = device.mapBufferRange(readback, {.size = result.size(), .mode = BufferMapMode::read,
                                             .invalidateBeforeRead = true});
    require(mapped.succeeded() && mapped.value.data != nullptr,
            "graphics readback map failed");
    std::memcpy(result.data(), mapped.value.data, result.size());
    device.unmapBuffer(readback);
    for(uint32_t texel = 0; texel < texels; ++texel)
    {
      const uint8_t* pixel = result.data() + texel * texelBytes;
      if(std::memcmp(pixel, sourceColor.data(), texelBytes) != 0)
        throw std::runtime_error("graphics readback mismatch");
    }

    std::printf("A112 VERIFIED pixels=256\n");
    std::fflush(stdout);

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
    runtime.shutdown();
  }
  catch(const std::exception& error)
  {
    std::fprintf(stderr, "A112 FAIL: %s\n", error.what());
    return 1;
  }
  catch(...)
  {
    std::fprintf(stderr, "A112 FAIL: unknown exception\n");
    return 1;
  }

  return 0;
}
