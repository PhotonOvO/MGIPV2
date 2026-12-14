#define SDL_MAIN_HANDLED

#include "render/GPURuntime.h"
#include "rhi/RHIFactory.h"
#include "common/logger.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <cstdint>
#include <cstdio>
#include <exception>
#include <stdexcept>

namespace rhi = demo::rhi;

namespace
{
int fail(const char* message)
{
  std::fprintf(stderr, "A108 FAIL: %s\n", message);
  return 1;
}

bool checkContext(const demo::FrameContext& context,
                  demo::GPURuntime& runtime,
                  rhi::CommandBuffer& commandBuffer,
                  uint32_t expectedSlot,
                  const char* label)
{
  if(context.device != runtime.devicePtr())
  {
    std::fprintf(stderr, "A108 FAIL: %s has the wrong device\n", label);
    return false;
  }
  if(context.queue != &runtime.frameScheduler.queue())
  {
    std::fprintf(stderr, "A108 FAIL: %s has the wrong queue\n", label);
    return false;
  }
  if(context.commandBuffer != &commandBuffer)
  {
    std::fprintf(stderr, "A108 FAIL: %s has the wrong command buffer\n", label);
    return false;
  }
  if(context.frameIndex != expectedSlot)
  {
    std::fprintf(stderr, "A108 FAIL: %s has slot %u instead of %u\n",
                 label, static_cast<unsigned>(context.frameIndex),
                 static_cast<unsigned>(expectedSlot));
    return false;
  }
  if(context.submission.isValid())
  {
    std::fprintf(stderr, "A108 FAIL: %s already carries a submission\n", label);
    return false;
  }
  return true;
}

bool rejectsWithLogicError(demo::GPURuntime& runtime,
                           rhi::CommandBuffer& commandBuffer,
                           const char* label)
{
  try
  {
    (void)runtime.frameContext(commandBuffer);
  }
  catch(const std::logic_error&)
  {
    return true;
  }
  catch(const std::exception& error)
  {
    std::fprintf(stderr, "A108 FAIL: %s threw an unexpected exception: %s\n",
                 label, error.what());
    return false;
  }
  catch(...)
  {
    std::fprintf(stderr, "A108 FAIL: %s threw a non-standard exception\n", label);
    return false;
  }
  std::fprintf(stderr, "A108 FAIL: %s did not throw std::logic_error\n", label);
  return false;
}

bool sameQueue(rhi::Queue& queue, const rhi::SubmissionToken& token)
{
  return token.isValid() && token.queue == queue.identity();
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

  try
  {
    if(!SDL_Init(SDL_INIT_VIDEO))
    {
      std::fprintf(stderr, "A108 FAIL: SDL_Init(SDL_INIT_VIDEO): %s\n", SDL_GetError());
      return 1;
    }
    sdlCleanup.sdlInitialized = true;

    if(!SDL_Vulkan_LoadLibrary(nullptr))
    {
      std::fprintf(stderr, "A108 FAIL: SDL_Vulkan_LoadLibrary(nullptr): %s\n", SDL_GetError());
      return 1;
    }
    sdlCleanup.vulkanLoaded = true;

    utils::Logger::getInstance().setLogLevel(utils::Logger::LogLevel::eINFO);

    rhi::DeviceCreateInfo deviceInfo{};
    deviceInfo.enableValidationLayers = true;

    demo::GPURuntime runtime;
    runtime.initOwned(rhi::createDevice(rhi::BackendType::vulkan), deviceInfo, 2);

    if(runtime.device().getBackendInfo().type != rhi::BackendType::vulkan)
      return fail("runtime device is not Vulkan");

    demo::FrameScheduler& scheduler = runtime.frameScheduler;
    uint32_t beginFrameCalls = 0;
    uint32_t submitFrameCalls = 0;

    rhi::CommandBuffer& abandonedCommand = scheduler.beginFrame();
    ++beginFrameCalls;
    const demo::FrameContext abandonedContext = runtime.frameContext(abandonedCommand);
    if(!checkContext(abandonedContext, runtime, abandonedCommand, 0, "abandoned context"))
      return 1;

    if(!scheduler.abandonFrame(abandonedCommand))
      return fail("abandonFrame failed for slot 0");
    if(!rejectsWithLogicError(runtime, abandonedCommand, "abandoned frameContext"))
      return 1;
    std::printf("A108 ABANDON_REJECTED\n");
    std::fflush(stdout);

    rhi::CommandBuffer& firstCommand = scheduler.beginFrame();
    ++beginFrameCalls;
    const demo::FrameContext firstContext = runtime.frameContext(firstCommand);
    if(!checkContext(firstContext, runtime, firstCommand, 0, "first slot-0 context"))
      return 1;

    const rhi::SubmissionToken first = scheduler.submitFrame(firstCommand);
    ++submitFrameCalls;
    if(!sameQueue(scheduler.queue(), first))
      return fail("first submission token is invalid or on the wrong queue");
    if(!rejectsWithLogicError(runtime, firstCommand, "submitted frameContext"))
      return 1;
    std::printf("A108 SUBMITTED_REJECTED\n");
    std::fflush(stdout);

    rhi::CommandBuffer& secondCommand = scheduler.beginFrame();
    ++beginFrameCalls;
    if(!rejectsWithLogicError(runtime, firstCommand, "wrong-slot frameContext"))
      return 1;
    std::printf("A108 WRONG_SLOT_REJECTED\n");
    std::fflush(stdout);

    const demo::FrameContext secondContext = runtime.frameContext(secondCommand);
    if(!checkContext(secondContext, runtime, secondCommand, 1, "second slot-1 context"))
      return 1;

    const rhi::SubmissionToken second = scheduler.submitFrame(secondCommand);
    ++submitFrameCalls;
    if(!sameQueue(scheduler.queue(), second))
      return fail("second submission token is invalid or on the wrong queue");

    rhi::CommandBuffer& thirdCommand = scheduler.beginFrame();
    ++beginFrameCalls;
    const demo::FrameContext thirdContext = runtime.frameContext(thirdCommand);
    if(!checkContext(thirdContext, runtime, thirdCommand, 0, "third slot-0 context"))
      return 1;

    const rhi::SubmissionToken third = scheduler.submitFrame(thirdCommand);
    ++submitFrameCalls;
    if(!sameQueue(scheduler.queue(), third))
      return fail("third submission token is invalid or on the wrong queue");

    if(beginFrameCalls != 4)
      return fail("beginFrame was not called exactly four times");
    if(submitFrameCalls != 3)
      return fail("submitFrame was not called exactly three times");

    const rhi::QueueIdentity queueIdentity = scheduler.queue().identity();
    if(!first.isValid() || !second.isValid() || !third.isValid())
      return fail("one or more submission tokens are invalid");
    if(first.queue != queueIdentity ||
       second.queue != queueIdentity ||
       third.queue != queueIdentity)
      return fail("submission tokens do not share the scheduler queue");
    if(!(first.value < second.value && second.value < third.value))
      return fail("submission token values are not strictly increasing");

    std::printf("A108 ROTATION_OK\n");
    std::fflush(stdout);
  }
  catch(const std::exception& error)
  {
    std::fprintf(stderr, "A108 FAIL: unexpected exception: %s\n", error.what());
    return 1;
  }
  catch(...)
  {
    std::fprintf(stderr, "A108 FAIL: unexpected non-standard exception\n");
    return 1;
  }

  return 0;
}
