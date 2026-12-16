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
#include <exception>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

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

struct ScopedSdlWindow
{
  SDL_Window* window{nullptr};

  ~ScopedSdlWindow()
  {
    if(window != nullptr)
      SDL_DestroyWindow(window);
  }
};

void runTeardownOrderAssertions(const rhi::DeviceCreateInfo& deviceInfo)
{
  ScopedSdlWindow window;
  window.window = SDL_CreateWindow(
      "A111 Teardown Order", 64, 64, SDL_WINDOW_HIDDEN | SDL_WINDOW_VULKAN);
  require(window.window != nullptr,
          "A111: SDL_CreateWindow(SDL_WINDOW_HIDDEN | SDL_WINDOW_VULKAN) failed");

  // Round 1: explicit three-stage teardown (drain upload & frame slots ->
  // release external surface -> destroy device) plus out-of-order rejections.
  {
    demo::GPURuntime runtime;
    std::unique_ptr<rhi::Surface> surface;

    runtime.initOwned(rhi::createDevice(rhi::BackendType::vulkan), deviceInfo, 2);
    require(runtime.isInitialized(), "A111: runtime not initialized");
    require(runtime.areFramesInitialized(), "A111: frames not initialized");
    require(runtime.uploadManager.isInitialized(), "A111: uploadManager not initialized");
    require(runtime.uploadManager.slotCount() == 2u, "A111: unexpected upload slot count");
    require(runtime.frameScheduler.frameCount() == 2u, "A111: unexpected frame slot count");

    rhi::Device& dev = runtime.device();
    // A111: query active allocator/surface counts via test-only Device::testHooks().
    rhi::DeviceTestHooks* hooks = dev.testHooks();
    require(hooks != nullptr, "A111: Vulkan device did not expose testHooks()");
    require(hooks->activeCommandAllocatorCount() > 0u,
            "A111: expected active command allocators after initOwned");
    require(hooks->activeSurfaceCount() == 0u,
            "A111: expected zero active surfaces before initSurface");

    surface = rhi::createSurface(rhi::BackendType::vulkan);
    require(surface != nullptr, "A111: createSurface returned null");
    require(!surface->isInitialized(), "A111: surface reported initialized before initSurface");

    dev.initSurface(*surface, rhi::WindowHandle{window.window});
    require(surface->isInitialized(), "A111: surface not initialized after initSurface");
    require(hooks->activeSurfaceCount() == 1u,
            "A111: activeSurfaceCount did not increment after initSurface");

    const std::array<uint32_t, 4> payload{
      0xA1110001u, 0xA1110002u, 0xA1110003u, 0xA1110004u};
    const rhi::BufferHandle dstBuffer = dev.createBuffer(
        {.size = sizeof(payload),
         .usage = rhi::BufferUsageFlags::transferDst,
         .memoryUsage = rhi::MemoryUsage::gpuOnly,
         .debugName = "A111 teardown target"});
    require(dstBuffer.isValid(), "A111: failed to allocate upload target buffer");

    const rhi::SubmissionToken uploadToken =
        runtime.uploadManager.stageAndExecuteTransfer(
            std::as_bytes(std::span{payload}),
            [&](rhi::CommandBuffer& cmd, const demo::UploadManager::StagingSlice& slice)
            {
              auto* encoder = cmd.beginComputePass();
              require(encoder != nullptr, "A111: upload compute pass encoder is null");
              encoder->copyBuffer(slice.buffer, slice.offset, dstBuffer, 0, slice.size);
              cmd.endEncoding();
            });
    require(uploadToken.isValid(), "A111: upload submission token is invalid");

    rhi::Queue* const uploadQueue =
        dev.getQueue(runtime.uploadManager.transferExecutionQueueClass());
    rhi::Queue& frameQueue = runtime.frameScheduler.queue();
    require(uploadQueue != nullptr, "A111: upload queue lookup failed");

    rhi::CommandBuffer& frameCmd = runtime.frameScheduler.beginFrame();
    const rhi::SubmissionToken frameToken = runtime.frameScheduler.submitFrame(
        frameCmd,
        rhi::SubmitWaitPoint{.submission = uploadToken,
                             .stage = rhi::SubmitStage::transfer});
    require(frameToken.isValid(), "A111: frame submission token is invalid");

    dev.destroyBuffer(dstBuffer);

    // Negative assertion 1: device.deinit() before draining upload & frame slots must throw.
    const uint64_t allocatorsBefore = hooks->activeCommandAllocatorCount();
    bool deinitBeforeFramesThrew = false;
    try
    {
      dev.deinit();
    }
    catch(const std::logic_error&)
    {
      deinitBeforeFramesThrew = true;
    }
    require(deinitBeforeFramesThrew,
            "A111: device.deinit() succeeded before draining upload and frame slots");
    require(hooks->activeCommandAllocatorCount() == allocatorsBefore,
            "A111: rejected deinit altered active command allocator count");
    require(hooks->activeSurfaceCount() == 1u && surface->isInitialized(),
            "A111: rejected deinit disturbed live surface");
    require(runtime.isInitialized() && runtime.areFramesInitialized(),
            "A111: rejected deinit disturbed runtime frame state");

    // Stage 1: drain upload and frame slots while keeping device and surface alive.
    runtime.shutdownFrames();
    require(uploadQueue->isComplete(uploadToken),
            "A111: upload submission did not complete during shutdownFrames()");
    require(frameQueue.isComplete(frameToken),
            "A111: frame submission did not complete during shutdownFrames()");
    require(!runtime.areFramesInitialized(),
            "A111: areFramesInitialized() stayed true after shutdownFrames()");
    require(!runtime.uploadManager.isInitialized() && runtime.uploadManager.slotCount() == 0u,
            "A111: uploadManager stayed initialized after shutdownFrames()");
    require(runtime.frameScheduler.frameCount() == 0u,
            "A111: frameScheduler still holds slots after shutdownFrames()");
    require(hooks->activeCommandAllocatorCount() == 0u,
            "A111: activeCommandAllocatorCount() did not reach 0 after shutdownFrames()");
    require(runtime.isInitialized(),
            "A111: runtime released device prematurely during shutdownFrames()");
    require(surface->isInitialized() && hooks->activeSurfaceCount() == 1u,
            "A111: surface was disturbed by shutdownFrames()");

    // Negative assertion 2: device.deinit() before releasing external surface must throw.
    bool deinitBeforeSurfaceThrew = false;
    try
    {
      dev.deinit();
    }
    catch(const std::logic_error&)
    {
      deinitBeforeSurfaceThrew = true;
    }
    require(deinitBeforeSurfaceThrew,
            "A111: device.deinit() succeeded before releasing external surface");
    require(surface->isInitialized() && hooks->activeSurfaceCount() == 1u,
            "A111: rejected deinit before surface release disturbed live surface");
    require(runtime.isInitialized(),
            "A111: rejected deinit before surface release disturbed device state");

    // Stage 2: release external surface before device destruction.
    surface->deinit();
    require(!surface->isInitialized(),
            "A111: surface stayed initialized after surface->deinit()");
    require(hooks->activeSurfaceCount() == 0u,
            "A111: activeSurfaceCount() did not reach 0 after surface->deinit()");
    surface.reset();

    // Stage 3: destroy device cleanly.
    dev.deinit();
    runtime.shutdown();
    require(!runtime.isInitialized(), "A111: runtime stayed initialized after shutdown()");
    require(!runtime.ownsDevice(), "A111: runtime retained device ownership after shutdown()");
    require(!runtime.areFramesInitialized(), "A111: frames reported initialized after shutdown()");
  }

  // Round 2: structured GPURuntime::shutdownWith(...) enforces exact order
  // ["frames_drained", "surface_released", "device_destroyed"] and leaves
  // borrowed devices intact when called on a borrower runtime.
  {
    demo::GPURuntime ownerRuntime;
    demo::GPURuntime borrowedRuntime;
    std::unique_ptr<rhi::Surface> surface;

    ownerRuntime.initOwned(rhi::createDevice(rhi::BackendType::vulkan), deviceInfo, 1);
    rhi::Device& ownerDev = ownerRuntime.device();
    rhi::DeviceTestHooks* hooks = ownerDev.testHooks();
    require(hooks != nullptr, "A111(Round2): Vulkan device did not expose testHooks()");

    borrowedRuntime.init(ownerDev, 1);
    surface = rhi::createSurface(rhi::BackendType::vulkan);
    require(surface != nullptr, "A111(Round2): createSurface returned null");
    ownerDev.initSurface(*surface, rhi::WindowHandle{window.window});
    require(surface->isInitialized() && hooks->activeSurfaceCount() == 1u,
            "A111(Round2): surface did not initialize");

    {
      rhi::CommandBuffer& borrowedCmd = borrowedRuntime.frameScheduler.beginFrame();
      const rhi::SubmissionToken borrowedToken =
          borrowedRuntime.frameScheduler.submitFrame(borrowedCmd);
      require(borrowedToken.isValid(), "A111(Round2): borrowed frame submit failed");

      rhi::CommandBuffer& ownerCmd = ownerRuntime.frameScheduler.beginFrame();
      const rhi::SubmissionToken ownerToken =
          ownerRuntime.frameScheduler.submitFrame(ownerCmd);
      require(ownerToken.isValid(), "A111(Round2): owner frame submit failed");
    }

    bool borrowerCallbackRan = false;
    borrowedRuntime.shutdownWith([&]()
    {
      require(!borrowedRuntime.areFramesInitialized(),
              "A111(Round2): borrower frames not drained before callback");
      require(borrowedRuntime.isInitialized(),
              "A111(Round2): borrower lost device pointer before callback");
      borrowerCallbackRan = true;
    });
    require(borrowerCallbackRan, "A111(Round2): borrower shutdownWith callback did not run");
    require(!borrowedRuntime.isInitialized() && !borrowedRuntime.ownsDevice(),
            "A111(Round2): borrower still initialized after shutdownWith");
    require(ownerRuntime.isInitialized() && ownerRuntime.areFramesInitialized(),
            "A111(Round2): borrower shutdownWith disturbed owner runtime");
    require(surface->isInitialized() && hooks->activeSurfaceCount() == 1u,
            "A111(Round2): borrower shutdownWith disturbed owner surface");

    std::vector<std::string> events;
    ownerRuntime.shutdownWith([&]()
    {
      require(!ownerRuntime.areFramesInitialized(),
              "A111(Round2): owner frames not drained before releaseExternal");
      require(ownerRuntime.isInitialized(),
              "A111(Round2): owner device destroyed before releaseExternal");
      require(hooks->activeCommandAllocatorCount() == 0u,
              "A111(Round2): active command allocators remained during releaseExternal");
      require(hooks->activeSurfaceCount() == 1u && surface->isInitialized(),
              "A111(Round2): surface missing during releaseExternal");
      events.push_back("frames_drained");

      surface->deinit();
      require(!surface->isInitialized() && hooks->activeSurfaceCount() == 0u,
              "A111(Round2): surface did not release during releaseExternal");
      surface.reset();
      events.push_back("surface_released");
    });

    require(!ownerRuntime.isInitialized() && !ownerRuntime.ownsDevice() &&
                !ownerRuntime.areFramesInitialized(),
            "A111(Round2): owner runtime not cleared after shutdownWith");
    events.push_back("device_destroyed");

    const std::vector<std::string> expected{
      "frames_drained", "surface_released", "device_destroyed"};
    require(events == expected, "A111(Round2): teardown event sequence mismatch");
  }

  std::printf("A111 TEARDOWN_ORDER_OK\n");
  std::fflush(stdout);
}
}  // namespace

int main(int, char**)
{
  SdlCleanup sdlCleanup;
  demo::GPURuntime runtime;
  demo::GPURuntime borrower;

  try
  {
    require(SDL_Init(SDL_INIT_VIDEO), "SDL_Init(SDL_INIT_VIDEO) failed");
    sdlCleanup.sdlInitialized = true;

    require(SDL_Vulkan_LoadLibrary(nullptr), "SDL_Vulkan_LoadLibrary(nullptr) failed");
    sdlCleanup.vulkanLoaded = true;

    utils::Logger::getInstance().setLogLevel(utils::Logger::LogLevel::eINFO);

    bool deviceThrew = false;
    try
    {
      (void)runtime.device();
    }
    catch(const std::runtime_error&)
    {
      deviceThrew = true;
    }
    require(deviceThrew, "uninitialized GPURuntime::device() did not throw");

    rhi::DeviceCreateInfo deviceInfo{};
    deviceInfo.enableValidationLayers = true;

    auto ownedDevice = rhi::createDevice(rhi::BackendType::vulkan);
    require(ownedDevice != nullptr, "Vulkan device creation returned null");
    runtime.initOwned(std::move(ownedDevice), deviceInfo, 1);

    rhi::Device& ownerDevice = runtime.device();
    require(ownerDevice.getBackendInfo().type == rhi::BackendType::vulkan,
            "runtime device is not Vulkan");
    require(runtime.ownsDevice(), "owner runtime does not own its device");
    require(runtime.isInitialized(), "owner runtime is not initialized");
    require(runtime.devicePtr() != nullptr, "owner runtime devicePtr is null");
    require(runtime.devicePtr() == &ownerDevice, "owner devicePtr is not device()");

    borrower.init(ownerDevice, 1);
    require(!borrower.ownsDevice(), "borrower runtime owns a device");
    require(borrower.isInitialized(), "borrower runtime is not initialized");
    require(borrower.devicePtr() == &ownerDevice,
            "borrower does not point at the owner device");
    require(borrower.devicePtr() == runtime.devicePtr(),
            "borrower and owner device pointers differ");

    bool duplicateOwnerThrew = false;
    try
    {
      runtime.initOwned(std::unique_ptr<rhi::Device>{}, deviceInfo, 1);
    }
    catch(const std::runtime_error&)
    {
      duplicateOwnerThrew = true;
    }
    require(duplicateOwnerThrew, "duplicate owner init did not throw");
    require(runtime.ownsDevice(), "duplicate owner init changed ownership");
    require(runtime.isInitialized(), "duplicate owner init cleared initialization");
    require(runtime.devicePtr() == &ownerDevice,
            "duplicate owner init changed the device pointer");

    bool duplicateBorrowerThrew = false;
    try
    {
      borrower.init(ownerDevice, 1);
    }
    catch(const std::runtime_error&)
    {
      duplicateBorrowerThrew = true;
    }
    require(duplicateBorrowerThrew, "duplicate borrower init did not throw");
    require(!borrower.ownsDevice(), "duplicate borrower init changed ownership");
    require(borrower.isInitialized(), "duplicate borrower init cleared initialization");
    require(borrower.devicePtr() == &ownerDevice,
            "duplicate borrower init changed the borrowed pointer");

    rhi::Queue& ownerQueue = runtime.frameScheduler.queue();

    rhi::CommandBuffer& borrowerCommand = borrower.frameScheduler.beginFrame();
    rhi::SubmissionToken firstReceipt =
        borrower.frameScheduler.submitFrame(borrowerCommand);
    require(firstReceipt.isValid(), "borrower submission receipt is invalid");
    require(firstReceipt.queue == ownerQueue.identity(),
            "borrower submission used the wrong queue");

    borrower.frameScheduler.waitForFrame(0);
    borrower.shutdown();
    require(!borrower.isInitialized(), "borrower shutdown left it initialized");
    require(!borrower.ownsDevice(), "borrower shutdown changed ownership");
    require(borrower.devicePtr() == nullptr, "borrower shutdown left a device pointer");
    require(ownerQueue.isComplete(firstReceipt),
            "owner queue did not complete the borrower submission");

    rhi::CommandBuffer& ownerCommand = runtime.frameScheduler.beginFrame();
    rhi::SubmissionToken secondReceipt =
        runtime.frameScheduler.submitFrame(ownerCommand);
    require(secondReceipt.isValid(), "owner submission receipt is invalid");
    require(secondReceipt.queue == ownerQueue.identity(),
            "owner submission used the wrong queue");

    runtime.frameScheduler.waitForFrame(0);
    require(ownerQueue.isComplete(secondReceipt),
            "owner queue did not complete the owner submission");

    borrower.shutdown();
    runtime.shutdown();
    runtime.shutdown();
    require(!borrower.isInitialized(), "repeated borrower shutdown left it initialized");
    require(!borrower.ownsDevice(), "repeated borrower shutdown changed ownership");
    require(borrower.devicePtr() == nullptr,
            "repeated borrower shutdown left a device pointer");
    require(!runtime.isInitialized(), "repeated owner shutdown left it initialized");
    require(!runtime.ownsDevice(), "repeated owner shutdown changed ownership");
    require(runtime.devicePtr() == nullptr,
            "repeated owner shutdown left a device pointer");

    std::printf("A101 BORROW_AND_OWN_OK\n");
    std::fflush(stdout);
    std::printf("A110 HEADLESS_OK\n");
    std::fflush(stdout);

    runTeardownOrderAssertions(deviceInfo);
  }
  catch(const std::exception& error)
  {
    std::fprintf(stderr, "A101_A110 FAIL: %s\n", error.what());
    return 1;
  }
  catch(...)
  {
    std::fprintf(stderr, "A101_A110 FAIL: unknown exception\n");
    return 1;
  }

  return 0;
}
