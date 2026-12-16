// A105/A104 runtime regression test: upload retirement and cross-queue transfer sync.
#define SDL_MAIN_HANDLED

#include "render/GPURuntime.h"
#include "rhi/RHIFactory.h"
#include "common/logger.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <span>
#include <stdexcept>
#include <string>

namespace rhi = demo::rhi;

namespace
{
void require(bool condition, const char* message)
{
  if(!condition)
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

void runUploadRetirement(demo::GPURuntime& runtime)
{
  rhi::Device& device = runtime.device();
  demo::FrameScheduler& frames = runtime.frameScheduler;
  rhi::Queue& queue = frames.queue();

  constexpr uint32_t wordCount = 32;
  std::array<uint32_t, wordCount> pattern{};
  for(uint32_t index = 0; index < wordCount; ++index)
    pattern[index] = index * 7u + 3u;

  const auto target = device.createBuffer(
      {.size = sizeof(pattern),
       .usage = rhi::BufferUsageFlags::transferDst | rhi::BufferUsageFlags::transferSrc,
       .memoryUsage = rhi::MemoryUsage::gpuOnly});
  const auto readback = device.createBuffer(
      {.size = sizeof(pattern),
       .usage = rhi::BufferUsageFlags::transferDst,
       .memoryUsage = rhi::MemoryUsage::gpuToCpu});
  require(target && readback, "upload-retirement buffer allocation failed");

  // A105: the upload is submitted on the transfer queue and observed only through
  // the returned submission token. No CPU flush is allowed here: the graphics
  // submit must wait on that token, so the readback is ordered by the queues and
  // not by a host-side block.
  const rhi::SubmissionToken upload = runtime.uploadManager.stageAndExecuteTransfer(
      std::as_bytes(std::span{pattern}),
      [&](rhi::CommandBuffer& command, const demo::UploadManager::StagingSlice& slice)
      {
        auto* copy = command.beginComputePass();
        require(copy != nullptr, "upload staging encoder unavailable");
        copy->copyBuffer(slice.buffer, slice.offset, target, 0, slice.size);
        command.endEncoding();
      });
  require(upload.isValid(), "upload submission did not return a token");
  rhi::Queue* const transferQueue = device.getQueue(rhi::QueueClass::transfer);
  const bool transferUsed = runtime.uploadManager.transferExecutionQueueClass()
                            == rhi::QueueClass::transfer;
  rhi::Queue* const uploadQueue = transferUsed ? transferQueue : &queue;
  require(uploadQueue != nullptr, "upload-retirement queue lookup failed");
  require(upload.queue == uploadQueue->identity(),
          "upload-retirement upload used the wrong queue");

  rhi::CommandBuffer& command = frames.beginFrame();
  auto* copy = command.beginComputePass();
  require(copy != nullptr, "readback copy encoder unavailable");
  copy->copyBuffer(target, 0, readback, 0, sizeof(pattern));
  command.endEncoding();

  const rhi::SubmissionToken receipt = frames.submitFrame(
      command, rhi::SubmitWaitPoint{.submission = upload,
                                    .stage = rhi::SubmitStage::transfer});
  require(receipt.isValid(), "upload-retirement submit failed");
  require(receipt.queue == queue.identity(), "upload-retirement submit used wrong queue");

  // Retire the target's logical handle immediately after submission. Physical
  // destruction timing is not asserted; only the stale-handle contract is.
  device.destroyBuffer(target);

  frames.waitForFrame(0);
  require(queue.isComplete(receipt), "upload-retirement submission incomplete");
  require(uploadQueue->isComplete(upload), "upload-retirement upload token incomplete");
  device.collectGarbage();

  auto stale = device.mapBufferRange(
      target, {.size = sizeof(pattern), .mode = rhi::BufferMapMode::read,
               .invalidateBeforeRead = true});
  require(!stale.succeeded(), "retired upload target still maps");
  require(stale.error.code == rhi::RHIErrorCode::invalidHandle,
          "retired upload target returned the wrong error code");

  std::array<uint32_t, wordCount> result{};
  auto mapped = device.mapBufferRange(
      readback, {.size = sizeof(result), .mode = rhi::BufferMapMode::read,
                 .invalidateBeforeRead = true});
  require(mapped.succeeded() && mapped.value.data != nullptr,
          "upload-retirement readback map failed");
  std::memcpy(result.data(), mapped.value.data, sizeof(result));
  device.unmapBuffer(readback);
  require(result == pattern, "upload-retirement readback mismatch");

  device.destroyBuffer(readback);

  std::printf("A104 STALE_REJECTED\n");
  std::printf("A105 VERIFIED words=32\n");
  std::fflush(stdout);
}
}  // namespace

int main(int, char**)
{
  SdlCleanup sdlCleanup;
  demo::GPURuntime runtime;

  try
  {
    if(!SDL_Init(SDL_INIT_VIDEO))
      throw std::runtime_error(std::string("SDL_Init(SDL_INIT_VIDEO): ") + SDL_GetError());
    sdlCleanup.sdlInitialized = true;

    if(!SDL_Vulkan_LoadLibrary(nullptr))
      throw std::runtime_error(std::string("SDL_Vulkan_LoadLibrary(nullptr): ") + SDL_GetError());
    sdlCleanup.vulkanLoaded = true;

    utils::Logger::getInstance().setLogLevel(utils::Logger::LogLevel::eINFO);

    rhi::DeviceCreateInfo deviceInfo{};
    deviceInfo.enableValidationLayers = true;

    runtime.initOwned(rhi::createDevice(rhi::BackendType::vulkan), deviceInfo, 1);

    rhi::Device& device = runtime.device();
    require(device.getBackendInfo().type == rhi::BackendType::vulkan,
            "runtime device is not Vulkan");
    require(runtime.frameScheduler.frameCount() == 1,
            "runtime must have exactly one scheduler slot");

    runUploadRetirement(runtime);
  }
  catch(const std::exception& error)
  {
    std::fprintf(stderr, "A104/A105 FAIL: unexpected exception: %s\n", error.what());
    return 1;
  }
  catch(...)
  {
    std::fprintf(stderr, "A104/A105 FAIL: unexpected non-standard exception\n");
    return 1;
  }

  return 0;
}
