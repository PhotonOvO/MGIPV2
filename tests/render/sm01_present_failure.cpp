#define SDL_MAIN_HANDLED

#include "render/GPURuntime.h"
#include "render/Presentation.h"
#include "rhi/RHIFactory.h"
#include "common/logger.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <memory>
#include <stdexcept>
#include <utility>

namespace rhi = demo::rhi;

namespace
{
// A swapchain whose present always reports out-of-date (adapted from the H03
// scenario in tools/harness/GPUHarness.cpp). Acquisition succeeds at image
// index 0; only present fails. It owns no surface.
class FailingSwapchain final : public rhi::Swapchain
{
public:
  rhi::AcquireResult acquireNextImage() override
  {
    return rhi::AcquireResult{.texture = {}, .imageIndex = 0,
                              .status = rhi::AcquireResult::Status::success};
  }
  rhi::PresentResult present() override
  {
    return rhi::PresentResult{.status = rhi::PresentResult::Status::outOfDate};
  }
  void requestRebuild() override { m_needsRebuild = true; }
  [[nodiscard]] bool needsRebuild() const override { return m_needsRebuild; }
  void rebuild() override { m_needsRebuild = false; }
  [[nodiscard]] rhi::TextureHandle currentTexture() const override { return {}; }
  [[nodiscard]] rhi::Extent2D getExtent() const override { return {16, 16}; }
  [[nodiscard]] uint32_t getMaxFramesInFlight() const override { return 3; }
  [[nodiscard]] uint32_t getRequestedImageCount() const override { return 3; }
  [[nodiscard]] rhi::TextureFormat getFormat() const override
  {
    return rhi::TextureFormat::bgra8Unorm;
  }

private:
  bool m_needsRebuild{false};
};

struct ScopedState
{
  demo::Presentation presentation;
  demo::GPURuntime runtime;

  ~ScopedState()
  {
    presentation.shutdown();
    runtime.shutdown();
  }
};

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

int fail(const char* message)
{
  std::fprintf(stderr, "A103 FAIL: %s\n", message);
  return 1;
}
}  // namespace

int main(int, char**)
{
  SdlCleanup sdlCleanup;
  ScopedState state;
  demo::Presentation& presentation = state.presentation;
  demo::GPURuntime& runtime = state.runtime;

  try
  {
    if(!SDL_Init(SDL_INIT_VIDEO))
    {
      std::fprintf(stderr, "A103 FAIL: SDL_Init(SDL_INIT_VIDEO): %s\n", SDL_GetError());
      return 1;
    }
    sdlCleanup.sdlInitialized = true;

    if(!SDL_Vulkan_LoadLibrary(nullptr))
    {
      std::fprintf(stderr, "A103 FAIL: SDL_Vulkan_LoadLibrary(nullptr): %s\n", SDL_GetError());
      return 1;
    }
    sdlCleanup.vulkanLoaded = true;

    utils::Logger::getInstance().setLogLevel(utils::Logger::LogLevel::eINFO);

    rhi::DeviceCreateInfo deviceInfo{};
    deviceInfo.enableValidationLayers = true;

    runtime.initOwned(rhi::createDevice(rhi::BackendType::vulkan), deviceInfo, 2);

    rhi::Device& device = runtime.device();
    if(device.getBackendInfo().type != rhi::BackendType::vulkan)
      return fail("runtime device is not Vulkan");

    demo::FrameScheduler& frames = runtime.frameScheduler;
    rhi::Queue& queue = frames.queue();

    auto failing = std::make_unique<FailingSwapchain>();
    FailingSwapchain* failingRaw = failing.get();
    presentation.adopt(std::move(failing), true);
    if(!presentation.acquire())
      return fail("fake swapchain acquire failed");
    if(!presentation.hasAcquiredImage)
      return fail("presentation did not record acquisition");

    const auto source = device.createBuffer(
        {.size = sizeof(uint32_t), .usage = rhi::BufferUsageFlags::transferSrc,
         .memoryUsage = rhi::MemoryUsage::cpuToGpu});
    const auto destination = device.createBuffer(
        {.size = sizeof(uint32_t), .usage = rhi::BufferUsageFlags::transferDst,
         .memoryUsage = rhi::MemoryUsage::gpuToCpu});
    if(!source || !destination)
      return fail("present-failure buffer allocation failed");

    const uint32_t sentinel = 0xC0FFEEu;
    auto written = device.mapBufferRange(
        source, {.size = sizeof(sentinel), .mode = rhi::BufferMapMode::write});
    if(!written.succeeded() || written.value.data == nullptr)
      return fail("present-failure source map failed");
    std::memcpy(written.value.data, &sentinel, sizeof(sentinel));
    if(!device.flushMappedBufferRange(source, 0, sizeof(sentinel)).succeeded())
      return fail("present-failure source flush failed");
    device.unmapBuffer(source);

    rhi::CommandBuffer& command = frames.beginFrame();
    demo::FrameContext frame = runtime.frameContext(command);
    if(frame.frameIndex != 0u)
      return fail("frame context is not slot 0");
    if(frame.commandBuffer != &command)
      return fail("frame context has the wrong command buffer");
    if(frame.device != &device)
      return fail("frame context has the wrong device");
    if(frame.queue != &queue)
      return fail("frame context has the wrong queue");
    if(!(frame.submission == rhi::SubmissionToken{}))
      return fail("frame context already carries a submission");

    presentation.encodePresent(command);
    auto* copy = command.beginComputePass();
    if(copy == nullptr)
      return fail("beginComputePass returned no encoder");
    copy->copyBuffer(source, 0, destination, 0, sizeof(sentinel));
    command.endEncoding();

    frame.submission = frames.submitFrame(command);
    if(!frame.submission.isValid())
      return fail("present-failure submit failed");
    if(frame.submission.queue != queue.identity())
      return fail("present-failure submit used the wrong queue");

    // Request retirement now that the copy is queued: the backend must keep the
    // native buffer alive until the submission completes. Only the logical
    // handle is invalidated here; physical destruction timing is not asserted.
    device.destroyBuffer(source);

    const demo::Presentation::PresentStatus presented = presentation.present();
    if(presented != demo::Presentation::PresentStatus::rebuildRequested)
      return fail("present did not report a rebuild");
    if(presentation.hasAcquiredImage)
      return fail("presentation kept acquisition after failure");
    if(!presentation.needsRebuild())
      return fail("present failure did not request swapchain rebuild");
    if(!failingRaw->needsRebuild())
      return fail("fake swapchain did not observe the rebuild request");
    std::printf("A103 REBUILD_REQUESTED\n");
    std::fflush(stdout);

    frames.waitForFrame(frame.frameIndex);
    if(!queue.isComplete(frame.submission))
      return fail("present failure invalidated the submit");
    device.collectGarbage();

    uint32_t readbackValue = 0;
    auto read = device.mapBufferRange(
        destination, {.size = sizeof(readbackValue), .mode = rhi::BufferMapMode::read,
                      .invalidateBeforeRead = true});
    if(!read.succeeded() || read.value.data == nullptr)
      return fail("present-failure readback map failed");
    std::memcpy(&readbackValue, read.value.data, sizeof(readbackValue));
    device.unmapBuffer(destination);
    if(readbackValue != sentinel)
      return fail("post-submit copy did not complete");

    std::printf("A103 READBACK_OK value=12648430 submission=%llu\n",
                static_cast<unsigned long long>(frame.submission.value));
    std::fflush(stdout);

    device.destroyBuffer(destination);

    // A102: test-only device-lost injection (via Device::testHooks()). While injected,
    // submitted tokens must not report complete and associated resources must not retire early.
    rhi::DeviceTestHooks* hooks = device.testHooks();
    if(hooks == nullptr)
      return fail("A102: Vulkan device did not expose testHooks()");
    if(hooks->isDeviceLost())
      return fail("A102: device reported lost before injection");

    struct ScopedDeviceLostReset
    {
      rhi::DeviceTestHooks* hooks{nullptr};
      ~ScopedDeviceLostReset()
      {
        if(hooks != nullptr)
          hooks->clearDeviceLost();
      }
    } deviceLostReset{hooks};

    device.collectGarbage();
    const uint64_t baselinePending = hooks->pendingRetirementCount();

    const auto lostSrc = device.createBuffer(
        {.size = sizeof(uint32_t), .usage = rhi::BufferUsageFlags::transferSrc,
         .memoryUsage = rhi::MemoryUsage::cpuToGpu});
    const auto lostDst = device.createBuffer(
        {.size = sizeof(uint32_t), .usage = rhi::BufferUsageFlags::transferDst,
         .memoryUsage = rhi::MemoryUsage::gpuOnly});
    if(!lostSrc || !lostDst)
      return fail("A102: buffer allocation failed");

    const uint32_t lostSentinel = 0xA102BEEFu;
    auto lostMapped = device.mapBufferRange(
        lostSrc, {.size = sizeof(lostSentinel), .mode = rhi::BufferMapMode::write});
    if(!lostMapped.succeeded() || lostMapped.value.data == nullptr)
      return fail("A102: source map failed");
    std::memcpy(lostMapped.value.data, &lostSentinel, sizeof(lostSentinel));
    if(!device.flushMappedBufferRange(lostSrc, 0, sizeof(lostSentinel)).succeeded())
      return fail("A102: source flush failed");
    device.unmapBuffer(lostSrc);

    rhi::CommandBuffer& lostCommand = frames.beginFrame();
    demo::FrameContext lostFrame = runtime.frameContext(lostCommand);
    auto* lostCopy = lostCommand.beginComputePass();
    if(lostCopy == nullptr)
      return fail("A102: beginComputePass returned no encoder");
    lostCopy->copyBuffer(lostSrc, 0, lostDst, 0, sizeof(lostSentinel));
    lostCommand.endEncoding();

    lostFrame.submission = frames.submitFrame(lostCommand);
    if(!lostFrame.submission.isValid())
      return fail("A102: submit failed");
    if(lostFrame.submission.queue != queue.identity())
      return fail("A102: submit used the wrong queue");

    hooks->injectDeviceLost();
    if(!hooks->isDeviceLost())
      return fail("A102: isDeviceLost() did not reflect injection");
    if(queue.isComplete(lostFrame.submission))
      return fail("A102: submission token completed prematurely during device loss");

    bool waitThrew = false;
    try
    {
      queue.wait(lostFrame.submission);
    }
    catch(const std::exception&)
    {
      waitThrew = true;
    }
    if(!waitThrew)
      return fail("A102: queue.wait() succeeded during device loss");

    device.destroyBuffer(lostSrc);
    device.destroyBuffer(lostDst);
    const uint64_t pendingAfterDestroy = hooks->pendingRetirementCount();
    if(pendingAfterDestroy <= baselinePending)
      return fail("A102: destroyed buffers were not queued for retirement");

    device.collectGarbage();
    if(hooks->pendingRetirementCount() < pendingAfterDestroy)
      return fail("A102: associated resources retired prematurely during device loss");
    if(queue.isComplete(lostFrame.submission))
      return fail("A102: submission token completed after collectGarbage during device loss");

    bool waitIdleThrew = false;
    try
    {
      device.waitIdle();
    }
    catch(const std::exception&)
    {
      waitIdleThrew = true;
    }
    if(!waitIdleThrew)
      return fail("A102: device.waitIdle() succeeded during device loss");
    if(hooks->pendingRetirementCount() < pendingAfterDestroy)
      return fail("A102: device.waitIdle() drained retirements during device loss");

    hooks->clearDeviceLost();
    if(hooks->isDeviceLost())
      return fail("A102: clearDeviceLost() did not restore normal state");

    frames.waitForFrame(lostFrame.frameIndex);
    if(!queue.isComplete(lostFrame.submission))
      return fail("A102: submission token did not complete after clearing device loss");

    device.collectGarbage();
    if(hooks->pendingRetirementCount() != baselinePending)
      return fail("A102: retired resources did not drain after clearing device loss");

    std::printf("A102 DEVICE_LOST_OK pending=%llu submission=%llu\n",
                static_cast<unsigned long long>(pendingAfterDestroy - baselinePending),
                static_cast<unsigned long long>(lostFrame.submission.value));
    std::fflush(stdout);

    presentation.shutdown();
  }
  catch(const std::exception& error)
  {
    std::fprintf(stderr, "A103 FAIL: unexpected exception: %s\n", error.what());
    return 1;
  }
  catch(...)
  {
    std::fprintf(stderr, "A103 FAIL: unexpected non-standard exception\n");
    return 1;
  }

  return 0;
}
