#define SDL_MAIN_HANDLED

#include "render/GPURuntime.h"
#include "rhi/RHIFactory.h"
#include "common/logger.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <cstdio>
#include <exception>
#include <memory>
#include <stdexcept>
#include <utility>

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
