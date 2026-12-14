#define SDL_MAIN_HANDLED

#include "render/GPURuntime.h"
#include "render/Presentation.h"
#include "rhi/RHIFactory.h"
#include "rhi/RHISwapchain.h"
#include "common/logger.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <cstdint>
#include <cstdio>
#include <exception>
#include <memory>
#include <stdexcept>
#include <utility>

namespace rhi = demo::rhi;

namespace
{
void verify(bool condition, const char* message)
{
  if(!condition)
    throw std::runtime_error(message);
}

// Compare the fields, since padding is not part of the synchronization state.
constexpr bool equalsDefault(const rhi::QueueSyncPoint& point)
{
  return point.sync == rhi::QueueSyncHandle{} && point.value == 0;
}

constexpr bool equalsDefault(const rhi::SubmitWaitPoint& point)
{
  return point.submission == rhi::SubmissionToken{} && equalsDefault(point.external)
         && point.stage == rhi::SubmitStage::allCommands;
}

constexpr bool equalsDefault(const rhi::SubmitSignalPoint& point)
{
  return equalsDefault(point.external);
}

static_assert(!equalsDefault(rhi::SubmitWaitPoint{.stage = rhi::SubmitStage::compute}));
static_assert(!equalsDefault(rhi::SubmitSignalPoint{.external = {.value = 1}}));

class FailingSwapchain final : public rhi::Swapchain
{
public:
  rhi::AcquireResult acquireNextImage() override
  {
    if(!m_rebuilt)
    {
      m_needsRebuild = true;
      return rhi::AcquireResult{
        .texture = {},
        .imageIndex = 0,
        .status = rhi::AcquireResult::Status::outOfDate,
        .waitPoint = {},
        .signalPoint = {},
      };
    }

    return rhi::AcquireResult{
      .texture = {},
      .imageIndex = 0,
      .status = rhi::AcquireResult::Status::success,
      .waitPoint = {},
      .signalPoint = {},
    };
  }

  rhi::PresentResult present() override
  {
    return rhi::PresentResult{.status = rhi::PresentResult::Status::success};
  }

  void requestRebuild() override { m_needsRebuild = true; }

  [[nodiscard]] bool needsRebuild() const override { return m_needsRebuild; }

  void rebuild() override
  {
    m_needsRebuild = false;
    m_maxFramesInFlight = 3;
    m_rebuilt = true;
  }

  [[nodiscard]] rhi::TextureHandle currentTexture() const override { return {}; }

  [[nodiscard]] rhi::Extent2D getExtent() const override { return {16, 16}; }

  [[nodiscard]] uint32_t getMaxFramesInFlight() const override
  {
    return m_maxFramesInFlight;
  }

  [[nodiscard]] uint32_t getRequestedImageCount() const override
  {
    return m_maxFramesInFlight;
  }

  [[nodiscard]] rhi::TextureFormat getFormat() const override
  {
    return rhi::TextureFormat::bgra8Unorm;
  }

private:
  bool m_needsRebuild{false};
  uint32_t m_maxFramesInFlight{2};
  bool m_rebuilt{false};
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
      throw std::runtime_error(SDL_GetError());
    sdlCleanup.sdlInitialized = true;

    if(!SDL_Vulkan_LoadLibrary(nullptr))
      throw std::runtime_error(SDL_GetError());
    sdlCleanup.vulkanLoaded = true;

    utils::Logger::getInstance().setLogLevel(utils::Logger::LogLevel::eINFO);

    rhi::DeviceCreateInfo deviceInfo{};
    deviceInfo.enableValidationLayers = true;

    runtime.initOwned(rhi::createDevice(rhi::BackendType::vulkan), deviceInfo, 1);

    rhi::Device& device = runtime.device();
    verify(device.getBackendInfo().type == rhi::BackendType::vulkan,
           "runtime device is not Vulkan");

    demo::FrameScheduler& frames = runtime.frameScheduler;
    rhi::Queue& queue = frames.queue();

    verify(presentation.headless(), "presentation is not headless before adoption");
    verify(!presentation.acquire(), "headless presentation acquired an image");
    verify(!presentation.hasAcquiredImage,
           "headless presentation recorded an acquisition");
    verify(presentation.present() == demo::Presentation::PresentStatus::skipped,
           "headless presentation did not skip present");

    auto chain = std::make_unique<FailingSwapchain>();
    FailingSwapchain* raw = chain.get();
    presentation.adopt(std::move(chain), true);

    verify(presentation.imageStates.size() == 2u,
           "initial image-state count is not 2");
    verify(raw->getMaxFramesInFlight() == 2u,
           "initial frame count is not 2");

    verify(!presentation.acquire(), "out-of-date acquire returned an image");
    verify(presentation.needsRebuild(),
           "presentation did not forward the rebuild request");
    verify(raw->needsRebuild(), "fake swapchain did not set its rebuild flag");
    verify(presentation.imageStates.size() == 2u,
           "out-of-date acquire changed the image-state count");

    presentation.rebuild();
    verify(!raw->needsRebuild(), "rebuild did not clear needsRebuild");
    verify(raw->getMaxFramesInFlight() == 3u,
           "rebuild did not raise the frame count");
    verify(presentation.imageStates.size() == 3u,
           "rebuild did not resize the image states");

    verify(presentation.acquire(), "post-rebuild acquire failed");
    verify(presentation.hasAcquiredImage,
           "post-rebuild acquire was not recorded");
    verify(presentation.currentImageIndex == 0u,
           "post-rebuild acquire used an unexpected image index");

    verify(equalsDefault(presentation.acquireWaitPoint),
           "acquire wait point is not default");
    verify(equalsDefault(presentation.renderCompleteSignal),
           "acquire signal point is not default");

    rhi::CommandBuffer& command = frames.beginFrame();
    demo::FrameContext frame = runtime.frameContext(command);
    verify(frame.device == &device, "frame context has the wrong device");
    verify(frame.queue == &queue, "frame context has the wrong queue");
    verify(frame.commandBuffer == &command,
           "frame context has the wrong command buffer");
    verify(frame.submission == rhi::SubmissionToken{},
           "frame context already carries a submission");

    presentation.encodePresent(command);

    rhi::SubmissionToken receipt = frames.submitFrame(
      command, rhi::SubmitWaitPoint{}, rhi::SubmitSignalPoint{});
    frame.submission = receipt;
    verify(receipt.isValid(), "submit did not produce a valid receipt");
    verify(receipt.queue == queue.identity(),
           "submit used the wrong queue");

    const demo::Presentation::PresentStatus presented = presentation.present();
    verify(presented == demo::Presentation::PresentStatus::presented,
           "present did not report success");
    verify(!presentation.hasAcquiredImage,
           "presentation kept the acquisition after present");
    verify(equalsDefault(presentation.acquireWaitPoint),
           "presentation did not reset the acquire wait point");
    verify(equalsDefault(presentation.renderCompleteSignal),
           "presentation did not reset the render signal");

    frames.waitForFrame(frame.frameIndex);
    verify(queue.isComplete(receipt),
           "submitted frame did not complete after waitForFrame");

    std::printf("A107 VERIFIED headless=1 rebuild=1\n");
    std::fflush(stdout);
  }
  catch(const std::exception& error)
  {
    std::fprintf(stderr, "A107 FAIL: %s\n", error.what());
    return 1;
  }
  catch(...)
  {
    std::fprintf(stderr, "A107 FAIL: unknown exception\n");
    return 1;
  }

  return 0;
}
