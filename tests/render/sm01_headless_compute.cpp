#define SDL_MAIN_HANDLED

#include "render/GPURuntime.h"
#include "rhi/RHIFactory.h"
#include "rhi/RHICommandBuffer.h"
#include "rhi/RHIDevice.h"
#include "common/logger.h"
#include "shaders/shader_io.h"
#include "_autogen/shader.bitonic_sort.slang.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <algorithm>
#include <array>
#include <cstddef>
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

constexpr uint32_t count = 128;
constexpr size_t bytes = count * sizeof(uint32_t);
static_assert(sizeof(BitonicSortPushConstants) == 16);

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

struct ScopedRuntime
{
  demo::GPURuntime runtime;

  ~ScopedRuntime()
  {
    runtime.shutdown();
  }
};

void computeAndVerify(demo::GPURuntime& runtime)
{
  auto& device = runtime.device();
  auto& frames = runtime.frameScheduler;
  auto& queue = frames.queue();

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
      .format = ShaderIRFormat::spirv,
      .data = std::as_bytes(std::span{shader_bitonic_sort_slang}),
      .debugName = "A111.headless.bitonic"});
  const RootBindingDesc constants{0, RootBindingKind::constants, ShaderStage::compute,
                                 sizeof(BitonicSortPushConstants), alignof(BitonicSortPushConstants)};
  const PipelineBindingSchemaStorage schema{std::span{&layout, 1}, std::span{&constants, 1}};
  const auto pipeline = device.createComputePipeline({
      .shaderStage = {.stage = ShaderStage::compute, .library = library,
                      .entryPoint = "bitonicSortMain"},
      .bindingSchema = schema.view(), .threadgroupSize = {64, 1, 1},
      .specializationVariant = 0x6401u});
  require(pipeline.isValid(), "pipeline creation failed");

  SubmissionToken receipt{};
  for(uint32_t round = 0; round < 2; ++round)
  {
    require(frames.currentFrameToken() == receipt, "lost slot token");
    std::array<uint32_t, count * 2> data{};
    std::array<std::pair<uint32_t, uint32_t>, count> reference{};
    for(uint32_t i = 0; i < count; ++i)
    {
      data[i] = (i * 73 + 17 + round * 31) % count;
      data[i + count] = i + round * count;
      reference[i] = {data[i], data[i + count]};
    }
    std::sort(reference.begin(), reference.end());
    if(round != 0)
      std::reverse(reference.begin(), reference.end());

    auto mapped = device.mapBufferRange(upload,
        {.size = sizeof(data), .mode = BufferMapMode::write});
    require(mapped.succeeded() && mapped.value.data != nullptr, "upload map failed");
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
    require(frameContext.frameIndex == 0u, "frame context is not slot 0");

    auto* copy = command.beginComputePass();
    require(copy != nullptr, "beginComputePass returned no encoder");
    copy->copyBuffer(upload, 0, keys, 0, bytes);
    copy->copyBuffer(upload, bytes, values, 0, bytes);
    command.endEncoding();
    command.barrier(StageFlags::transfer, StageFlags::compute, HazardFlags::bufferWrites);

    for(uint32_t level = 2; level <= count; level *= 2)
    {
      for(uint32_t mask = level / 2; mask != 0; mask /= 2)
      {
        const BitonicSortPushConstants args{count, level, mask, round};
        auto* enc = command.beginComputePass();
        require(enc != nullptr, "beginComputePass returned no encoder");
        enc->setPipeline(pipeline);
        enc->setArgumentTable(0, table);
        enc->setRootConstants(0, std::as_bytes(std::span{&args, 1}));
        enc->dispatch({count / 64, 1, 1});
        command.endEncoding();
        const bool last = level == count && mask == 1;
        command.barrier(StageFlags::compute,
                        last ? StageFlags::transfer : StageFlags::compute,
                        HazardFlags::bufferWrites);
      }
    }

    copy = command.beginComputePass();
    require(copy != nullptr, "beginComputePass returned no encoder");
    copy->copyBuffer(keys, 0, readback, 0, bytes);
    copy->copyBuffer(values, 0, readback, bytes, bytes);
    command.endEncoding();

    receipt = frames.submitFrame(command);
    require(receipt.isValid(), "invalid submission receipt");
    frames.waitForFrame(0);
    require(queue.isComplete(receipt), "submission incomplete");

    mapped = device.mapBufferRange(readback,
        {.size = sizeof(data), .mode = BufferMapMode::read,
         .invalidateBeforeRead = true});
    require(mapped.succeeded() && mapped.value.data != nullptr, "readback map failed");
    std::memcpy(data.data(), mapped.value.data, sizeof(data));
    device.unmapBuffer(readback);

    for(uint32_t i = 0; i < count; ++i)
      require(reference[i] == std::pair{data[i], data[count + i]},
              "CPU/GPU mismatch");
  }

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

int main(int, char**)
{
  SdlCleanup sdlCleanup;
  ScopedRuntime state;

  try
  {
    if(!SDL_Init(SDL_INIT_VIDEO))
      throw std::runtime_error(SDL_GetError());
    sdlCleanup.sdlInitialized = true;

    if(!SDL_Vulkan_LoadLibrary(nullptr))
      throw std::runtime_error(SDL_GetError());
    sdlCleanup.vulkanLoaded = true;

    utils::Logger::getInstance().setLogLevel(utils::Logger::LogLevel::eINFO);

    rhi::DeviceCreateInfo deviceInfo{};
    deviceInfo.enableValidationLayers = true;

    state.runtime.initOwned(rhi::createDevice(rhi::BackendType::vulkan), deviceInfo, 1);

    rhi::Device& device = state.runtime.device();
    if(device.getBackendInfo().type != rhi::BackendType::vulkan)
      throw std::runtime_error("runtime device is not Vulkan");

    computeAndVerify(state.runtime);

    std::printf("A111 VERIFIED pairs=128 rounds=2\n");
    std::fflush(stdout);
  }
  catch(const std::exception& error)
  {
    std::fprintf(stderr, "A111 FAIL: %s\n", error.what());
    return 1;
  }
  catch(...)
  {
    std::fprintf(stderr, "A111 FAIL: unexpected non-standard exception\n");
    return 1;
  }

  return 0;
}
