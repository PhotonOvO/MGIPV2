#define SDL_MAIN_HANDLED

#include "render/GPURuntime.h"
#include "render/TransientAllocator.h"
#include "rhi/RHIDevice.h"
#include "rhi/RHIFactory.h"
#include "rhi/RHIResult.h"
#include "common/logger.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <stdexcept>

namespace rhi = demo::rhi;

namespace
{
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

void require(bool condition, const char* message)
{
  if(!condition)
    throw std::runtime_error(message);
}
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

    runtime.initOwned(rhi::createDevice(rhi::BackendType::vulkan), deviceInfo, 2u, 1024u);

    rhi::Device& device = runtime.device();
    require(device.getBackendInfo().type == rhi::BackendType::vulkan,
            "runtime device is not Vulkan");

    demo::FrameScheduler& frames = runtime.frameScheduler;
    rhi::Queue& queue = frames.queue();

    const rhi::BufferHandle readback = device.createBuffer(
        {.size = 12u, .usage = rhi::BufferUsageFlags::transferDst,
         .memoryUsage = rhi::MemoryUsage::gpuToCpu});
    require(!(!readback), "readback buffer allocation failed");

    const uint32_t expectedSlots[3] = {0u, 1u, 0u};
    const uint32_t expectedValues[3] = {0x11111111u, 0x22222222u, 0x33333333u};

    rhi::BufferHandle frame0Handle{};
    rhi::BufferHandle frame1Handle{};
    rhi::SubmissionToken receipts[3]{};
    rhi::SubmissionToken& first = receipts[0];
    rhi::SubmissionToken& second = receipts[1];
    rhi::SubmissionToken& third = receipts[2];

    for(uint32_t i = 0u; i < 3u; ++i)
    {
      const uint32_t slot = expectedSlots[i];
      rhi::CommandBuffer& command = frames.beginFrame();
      const demo::FrameContext frame = runtime.frameContext(command);
      require(frame.frameIndex == slot, "frame context reported the wrong slot");

      if(i == 2u)
      {
        require(queue.isComplete(first),
                "first frame did not complete before slot 0 reuse");
        require(frames.transientAllocator(0u).getBufferHandle() == frame0Handle,
                "slot 0 backing handle changed on reuse");
      }

      demo::TransientAllocator& slotAllocator = frames.transientAllocator(slot);
      const demo::TransientAllocator::Allocation sliceA =
          slotAllocator.allocate(256u, 256u);
      const demo::TransientAllocator::Allocation sliceB =
          slotAllocator.allocate(256u, 256u);

      require(sliceA.cpuPtr != nullptr && sliceB.cpuPtr != nullptr,
              "transient slice has no CPU pointer");
      require(sliceA.offset == 0u, "first transient slice offset is not 0");
      require(sliceB.offset == 256u, "second transient slice offset is not 256");
      require(sliceA.handle == slotAllocator.getBufferHandle(),
              "first transient slice has the wrong backing buffer");
      require(sliceB.handle == slotAllocator.getBufferHandle(),
              "second transient slice has the wrong backing buffer");

      const rhi::BufferHandle slotHandle = slotAllocator.getBufferHandle();
      if(i == 0u)
        frame0Handle = slotHandle;
      else if(i == 1u)
      {
        frame1Handle = slotHandle;
        require(!(frame0Handle == frame1Handle),
                "slot 0 and slot 1 share a transient buffer");
      }
      else
      {
        require(slotHandle == frame0Handle,
                "slot 0 backing handle changed on reuse");
      }

      std::memcpy(sliceA.cpuPtr, &expectedValues[i], sizeof(expectedValues[i]));
      require(device.flushMappedBufferRange(sliceA.handle, sliceA.offset,
                                           sizeof(expectedValues[i])).succeeded(),
              "transient slice flush failed");

      auto* copy = command.beginComputePass();
      require(copy != nullptr, "beginComputePass returned no encoder");
      copy->copyBuffer(sliceA.handle, sliceA.offset, readback,
                       static_cast<uint64_t>(i) * 4u, 4u);
      command.endEncoding();

      const rhi::SubmissionToken receipt = frames.submitFrame(command);
      require(receipt.isValid(), "frame submission receipt is invalid");
      if(i == 0u)
        first = receipt;
      else if(i == 1u)
        second = receipt;
      else
        third = receipt;
    }

    frames.waitForAllFrames();
    require(first.isValid() && second.isValid() && third.isValid(),
            "a frame submission receipt is invalid after wait");
    require(queue.isComplete(first), "first frame submission did not complete");
    require(queue.isComplete(second), "second frame submission did not complete");
    require(queue.isComplete(third), "third frame submission did not complete");

    auto read = device.mapBufferRange(
        readback, {.size = static_cast<uint64_t>(sizeof(expectedValues)),
                   .mode = rhi::BufferMapMode::read, .invalidateBeforeRead = true});
    require(read.succeeded(), "readback map failed");
    require(read.value.data != nullptr, "readback map returned no data");

    uint32_t actualValues[3]{};
    std::memcpy(actualValues, read.value.data, sizeof(actualValues));
    device.unmapBuffer(readback);
    for(uint32_t i = 0u; i < 3u; ++i)
      require(actualValues[i] == expectedValues[i], "readback value mismatch");

    device.destroyBuffer(readback);

    runtime.shutdownFrames();
    runtime.initFrames(2u, 4096u);

    demo::TransientAllocator& resizedSlot0 = runtime.frameScheduler.transientAllocator(0u);
    demo::TransientAllocator& resizedSlot1 = runtime.frameScheduler.transientAllocator(1u);
    require(resizedSlot0.getCapacity() == 4096u, "slot 0 capacity is not 4096");
    require(resizedSlot1.getCapacity() == 4096u, "slot 1 capacity is not 4096");
    const demo::TransientAllocator::Allocation resizedSlice =
        resizedSlot0.allocate(2048u, 1u);
    require(resizedSlice.offset == 0u, "resized transient allocation offset is not 0");
    require(resizedSlice.handle == resizedSlot0.getBufferHandle(),
            "resized transient allocation has the wrong backing buffer");

    std::printf("A102 REUSED slots=010\nA106 VERIFIED capacity=4096\n");
    std::fflush(stdout);
  }
  catch(const std::exception& error)
  {
    std::fprintf(stderr, "A102 FAIL: unexpected exception: %s\n", error.what());
    return 1;
  }
  catch(...)
  {
    std::fprintf(stderr, "A102 FAIL: unexpected non-standard exception\n");
    return 1;
  }

  return 0;
}
