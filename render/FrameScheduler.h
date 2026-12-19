#pragma once

#include "../rhi/RHICommandAllocator.h"
#include "../rhi/RHICommandBuffer.h"
#include "../rhi/RHIDevice.h"
#include "../rhi/RHIQueue.h"
#include "TransientAllocator.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace demo {

class FrameScheduler
{
public:
  FrameScheduler() = default;
  ~FrameScheduler();

  FrameScheduler(const FrameScheduler&) = delete;
  FrameScheduler& operator=(const FrameScheduler&) = delete;

  void init(rhi::Device& device, uint32_t frameCount, uint32_t transientBufferSize = 0);
  void shutdown();

  [[nodiscard]] rhi::CommandBuffer& beginFrame();
  [[nodiscard]] rhi::SubmissionToken submitFrame(
    rhi::CommandBuffer& commandBuffer,
    rhi::SubmitWaitPoint waitPoint = {},
    rhi::SubmitSignalPoint signalPoint = {});
  // Abandons only the current unsubmitted recording. The graphics queue head
  // must still match the value observed by beginFrame(); this never waits and
  // never treats an unknown submit outcome as an abandoned frame.
  [[nodiscard]] bool abandonFrame(rhi::CommandBuffer& commandBuffer) noexcept;

  void waitForFrame(uint32_t frameIndex);
  void waitForAllFrames();
  [[nodiscard]] bool allFramesComplete() const;

  [[nodiscard]] uint32_t frameCount() const noexcept;
  [[nodiscard]] uint32_t currentFrameIndex() const noexcept;
  [[nodiscard]] rhi::SubmissionToken currentFrameToken() const noexcept;
  [[nodiscard]] bool isRecording() const noexcept;
  // A108: true only while this scheduler is recording the exact active slot
  // command buffer and that buffer has not left the recording state.
  [[nodiscard]] bool ownsRecording(const rhi::CommandBuffer& commandBuffer) const noexcept
  {
    return m_recording && m_currentFrameIndex < m_frames.size() &&
           m_frames[m_currentFrameIndex].commandBuffer.get() == &commandBuffer &&
           commandBuffer.state() == rhi::CommandBufferState::recording;
  }
  [[nodiscard]] rhi::Queue& queue() const;
  // Per-slot transient memory. Bound to the slot's submission: beginFrame()
  // waits the slot token, then resets that slot's allocator. Throws when the
  // scheduler was created without a transient buffer size.
  [[nodiscard]] TransientAllocator& transientAllocator(uint32_t frameIndex);
  [[nodiscard]] bool hasTransientAllocator() const noexcept { return m_transientBufferSize != 0; }

private:
  struct FrameSlot
  {
    std::unique_ptr<rhi::CommandAllocator> allocator;
    std::unique_ptr<rhi::CommandBuffer> commandBuffer;
    TransientAllocator transientAllocator;
    rhi::SubmissionToken submission{};
  };

  rhi::Device* m_device{nullptr};
  rhi::Queue* m_queue{nullptr};
  std::vector<FrameSlot> m_frames;
  uint32_t m_currentFrameIndex{0};
  uint64_t m_frameCounter{0}; // diagnostic only (MGIP_FRAME_TRACE)
  uint32_t m_transientBufferSize{0};
  bool m_recording{false};
  rhi::SubmissionToken m_recordingBaseline{};
};

}  // namespace demo
