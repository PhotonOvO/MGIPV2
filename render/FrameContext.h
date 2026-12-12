#pragma once

#include "../rhi/RHICommandBuffer.h"
#include "../rhi/RHIDevice.h"
#include "../rhi/RHIQueue.h"

#include <cstdint>

namespace demo {

// Lightweight GPU execution environment and frame identity (A108).
//
// It deliberately carries only the device/queue, the command buffer being
// recorded, the frame slot index and (once known) the submission token. It does
// NOT mix in GBuffer, Scene, material or feature-settings state: callers pass
// those through their own explicit interfaces. Renderers must not use it as a
// service table.
struct FrameContext
{
  rhi::Device* device{nullptr};
  rhi::Queue* queue{nullptr};
  rhi::CommandBuffer* commandBuffer{nullptr};
  uint32_t frameIndex{0};
  rhi::SubmissionToken submission{};

  [[nodiscard]] bool isValid() const noexcept
  {
    return device != nullptr && queue != nullptr && commandBuffer != nullptr;
  }
};

}  // namespace demo
