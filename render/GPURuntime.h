#pragma once

#include "FrameScheduler.h"
#include "FrameContext.h"
#include "UploadManager.h"
#include "../rhi/RHIDevice.h"

#include <cstdint>
#include <memory>
#include <stdexcept>

namespace demo {

// GPURuntime owns the reusable GPU execution machinery:

//   * FrameScheduler (per-slot CommandAllocator + CommandBuffer ring)
//   * UploadManager (graphics/transfer upload rings)
//   * optionally the rhi::Device (and therefore its queues) used by both.

// It never depends on Renderer, Scene, Window, Surface, Swapchain or ImGui.
// Both rings must be drained before the device is released, so a runtime that
// owns its device drains them inside shutdown() before releasing it.
struct GPURuntime
{
  FrameScheduler frameScheduler;
  UploadManager uploadManager;

  ~GPURuntime() { shutdown(); }

  GPURuntime() = default;
  GPURuntime(const GPURuntime&) = delete;
  GPURuntime& operator=(const GPURuntime&) = delete;

  // Borrow a device owned by the host. The host must keep it alive until
  // shutdown() has drained both rings.
  void init(rhi::Device& device, uint32_t slotCount, uint32_t transientBufferSize = 0)
  {
    requireNotInitialized();
    m_device = &device;
    try
    {
      initFrames(slotCount, transientBufferSize);
    }
    catch(...)
    {
      m_device = nullptr;
      throw;
    }
  }

  // The host may need the device to negotiate a slot count before initFrames.
  void adoptDevice(std::unique_ptr<rhi::Device> device)
  {
    requireNotInitialized();
    if(!device)
      throw std::invalid_argument("GPURuntime requires a device");
    m_ownedDevice = std::move(device);
    m_device = m_ownedDevice.get();
  }

  void initDevice(std::unique_ptr<rhi::Device> device, const rhi::DeviceCreateInfo& info)
  {
    requireNotInitialized();
    if(!device)
      throw std::invalid_argument("GPURuntime requires a device");
    device->init(info);
    adoptDevice(std::move(device));
  }

  void initFrames(uint32_t slotCount, uint32_t transientBufferSize = 0)
  {
    if(!m_device || frameScheduler.frameCount() != 0)
      throw std::logic_error("GPURuntime::initFrames requires a device and empty slots");
    try
    {
      frameScheduler.init(*m_device, slotCount, transientBufferSize);
      uploadManager.init(*m_device, slotCount);
    }
    catch(...)
    {
      shutdownFrames();
      throw;
    }
  }

  void initOwned(std::unique_ptr<rhi::Device> device,
                 const rhi::DeviceCreateInfo& info, uint32_t slotCount,
                 uint32_t transientBufferSize = 0)
  {
    initDevice(std::move(device), info);
    try
    {
      initFrames(slotCount, transientBufferSize);
    }
    catch(...)
    {
      shutdown();
      throw;
    }
  }

  // Keep the device alive until the host has released any external surface.
  void shutdownFrames() noexcept
  {
    uploadManager.shutdown();
    frameScheduler.shutdown();
  }

  // A111: structured three-stage teardown:
  //   1) drain upload and frame slots while the device is still alive,
  //   2) invoke releaseExternal() so the host can release external surfaces or
  //      other device-dependent objects before device destruction,
  //   3) explicitly deinit the owned device (if ownsDevice()) and clear state.
  // Remains agnostic to window/surface/presentation types.
  template <typename Callback>
  void shutdownWith(Callback&& releaseExternal)
  {
    shutdownFrames();
    releaseExternal();
    if(m_ownedDevice)
    {
      m_ownedDevice->deinit();
    }
    m_device = nullptr;
    m_ownedDevice.reset();
  }

  void shutdown() noexcept
  {
    shutdownFrames();
    m_device = nullptr;
    m_ownedDevice.reset();
  }

  [[nodiscard]] rhi::Device* devicePtr() const noexcept { return m_device; }
  [[nodiscard]] bool isInitialized() const noexcept { return m_device != nullptr; }
  [[nodiscard]] bool areFramesInitialized() const noexcept
  {
    return frameScheduler.frameCount() != 0 || uploadManager.isInitialized();
  }
  [[nodiscard]] bool ownsDevice() const noexcept { return m_ownedDevice != nullptr; }
  [[nodiscard]] rhi::Device& device() const
  {
    if(m_device == nullptr)
      throw std::runtime_error("GPURuntime::device called before init");
    return *m_device;
  }

  // A108: the lightweight execution environment for the frame currently being
  // recorded. frameIndex is the slot that will be submitted with this command
  // buffer; fill submission after submitFrame() returns.
  [[nodiscard]] FrameContext frameContext(rhi::CommandBuffer& commandBuffer) const
  {
    if(m_device == nullptr)
      throw std::runtime_error("GPURuntime::frameContext called before init");
    if(!frameScheduler.ownsRecording(commandBuffer))
      throw std::logic_error(
        "GPURuntime::frameContext requires the active recording command buffer");
    return FrameContext{
      .device = m_device,
      .queue = &frameScheduler.queue(),
      .commandBuffer = &commandBuffer,
      .frameIndex = frameScheduler.currentFrameIndex(),
      .submission = {},
    };
  }

private:
  void requireNotInitialized() const
  {
    if(m_device != nullptr || m_ownedDevice != nullptr)
      throw std::runtime_error("GPURuntime::init called twice");
  }

  std::unique_ptr<rhi::Device> m_ownedDevice;
  rhi::Device* m_device{nullptr};
};

}  // namespace demo
