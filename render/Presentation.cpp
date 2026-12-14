#include "Presentation.h"
#include "../rhi/RHIDevice.h"

namespace demo {

void Presentation::init(rhi::Device& device, rhi::Surface& surface,
                        const rhi::WindowHandle& window, bool vsync)
{
  device.initSurface(surface, window);
  swapchain = device.createSwapchain(surface, vsync);
  vSync = vsync;
  rebuild();
}

void Presentation::rebuild()
{
  currentImageIndex = 0;
  resetAcquisition();
  if(swapchain == nullptr)
  {
    imageStates.clear();
    return;
  }
  swapchain->rebuild();
  resetImageStates();
}

void Presentation::adopt(std::unique_ptr<rhi::Swapchain> chain, bool vsync)
{
  swapchain = std::move(chain);
  vSync = vsync;
  currentImageIndex = 0;
  hasAcquiredImage = false;
  acquireWaitPoint = {};
  renderCompleteSignal = {};
  imageStates.clear();
  if(swapchain != nullptr)
    resetImageStates();
}

void Presentation::shutdown()
{
  hasAcquiredImage = false;
  acquireWaitPoint = {};
  renderCompleteSignal = {};
  if(swapchain != nullptr)
  {
    swapchain->deinit();
    swapchain.reset();
  }
  imageStates.clear();
  currentImageIndex = 0;
}

void Presentation::resetAcquisition() noexcept
{
  hasAcquiredImage = false;
  acquireWaitPoint = {};
  renderCompleteSignal = {};
}

bool Presentation::acquire()
{
  ++acquireCount;
  resetAcquisition();
  if(swapchain == nullptr)
    return false;

  const rhi::AcquireResult result = swapchain->acquireNextImage();
  if(result.status == rhi::AcquireResult::Status::outOfDate
     || result.status == rhi::AcquireResult::Status::notReady)
  {
    // Preserve the legacy late-acquire behavior: only forward an explicit
    // rebuild request; the backend may still hand out a usable image next time.
    if(swapchain->needsRebuild())
      swapchain->requestRebuild();
    return false;
  }

  currentImageIndex = result.imageIndex;
  acquireWaitPoint = result.waitPoint;
  renderCompleteSignal = result.signalPoint;
  if(currentImageIndex >= imageStates.size())
  {
    imageStates.resize(currentImageIndex + 1u, rhi::ResourceState::Undefined);
  }
  hasAcquiredImage = true;
  return true;
}

void Presentation::encodePresent(rhi::CommandBuffer& commandBuffer)
{
  if(swapchain != nullptr && hasAcquiredImage)
    swapchain->encodePresent(commandBuffer);
}

Presentation::PresentStatus Presentation::present()
{
  ++presentCount;
  if(swapchain == nullptr)
  {
    resetAcquisition();
    return PresentStatus::skipped;
  }

  // Always forward present() to the backend, exactly like the legacy endFrame:
  // some backends advance their frame-resource ring even when no image was
  // acquired this frame. The acquisition state is captured first because the
  // backend clears its own copy inside present().
  const bool hadAcquiredImage = hasAcquiredImage;
  const rhi::PresentResult result = swapchain->present();
  resetAcquisition();
  if(hadAcquiredImage
     && (result.status == rhi::PresentResult::Status::suboptimal
         || result.status == rhi::PresentResult::Status::outOfDate))
  {
    swapchain->requestRebuild();
    return PresentStatus::rebuildRequested;
  }
  return hadAcquiredImage ? PresentStatus::presented : PresentStatus::skipped;
}

void Presentation::setVSync(bool enabled)
{
  vSync = enabled;
  if(swapchain != nullptr)
    swapchain->setVSync(enabled);
}

void Presentation::setFullscreen(bool enabled, void* platformHandle)
{
  if(swapchain == nullptr)
    return;
  swapchain->setFullscreen(enabled, platformHandle);
  swapchain->requestRebuild();
}

const char* Presentation::presentModeName() const
{
  return swapchain != nullptr ? swapchain->getPresentModeName() : "Unavailable";
}

bool Presentation::needsRebuild() const
{
  return swapchain != nullptr && swapchain->needsRebuild();
}

void Presentation::requestRebuild()
{
  if(swapchain != nullptr)
    swapchain->requestRebuild();
}

void Presentation::resetImageStates()
{
  if(swapchain == nullptr)
  {
    imageStates.clear();
    return;
  }
  imageStates.assign(swapchain->getMaxFramesInFlight(), rhi::ResourceState::Undefined);
}

}  // namespace demo
