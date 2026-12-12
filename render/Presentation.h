#pragma once

#include "../rhi/RHISwapchain.h"
#include "../rhi/RHIQueue.h"
#include "../rhi/RHITypes.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace demo {
namespace rhi { class Device; class Surface; struct WindowHandle; }

// Presentation is the optional, independently owned surface/present stage.
// It owns the swapchain and the per-image acquire/present bookkeeping, but it
// never records GPU work or waits on the GPU: a caller submits a frame through
// GPURuntime and only then asks Presentation to present it.
//
// A Presentation with no swapchain is headless. acquire() then reports "no
// image" and present() is a no-op success, so compute/copy/readback workloads
// (and later offscreen graphics) run with no window, surface or swapchain.
//
// A failed present after a successful submit must not invalidate the submitted
// work: present() only reports that the swapchain should be rebuilt, and the
// caller keeps the submission and its resources alive until the submission
// token completes.
struct Presentation
{
  enum class PresentStatus : uint8_t
  {
    presented,        // the acquired image was presented
    skipped,          // no image was acquired (headless or late acquire)
    rebuildRequested, // present reported suboptimal/out-of-date
  };

  void init(rhi::Device& device, rhi::Surface& surface, const rhi::WindowHandle& window, bool vsync);
  void rebuild();

  // Adopt the swapchain the backend created from an initialized surface.
  // Passing nullptr (or calling without ever adopting) keeps Presentation
  // headless. Takes ownership of the swapchain.
  void adopt(std::unique_ptr<rhi::Swapchain> chain, bool vsync);
  // Waits for nothing; releases the swapchain and clears presentation state.
  void shutdown();

  [[nodiscard]] bool headless() const noexcept { return swapchain == nullptr; }

  // Clears the current acquisition without presenting. Used by late-acquire
  // paths that decided not to write a presentable image this frame.
  void resetAcquisition() noexcept;

  // Acquires the next swapchain image. Returns false (and leaves hasAcquiredImage
  // false) in headless mode and when the backend reports out-of-date/not-ready.
  // Never blocks on GPU work beyond what the backend acquire itself does.
  [[nodiscard]] bool acquire();

  // Records any backend-required drawable copy into the frame command buffer.
  // No-op when headless or when no image was acquired.
  void encodePresent(rhi::CommandBuffer& commandBuffer);

  // Presents the acquired image. Distinguishes a successful submit whose
  // presentation failed: the caller must not roll back the submission.
  [[nodiscard]] PresentStatus present();

  void setVSync(bool enabled);
  void setFullscreen(bool enabled, void* platformHandle);
  [[nodiscard]] const char* presentModeName() const;
  [[nodiscard]] bool needsRebuild() const;
  void requestRebuild();

  // Allocates the per-image resource-state array to match the current
  // swapchain's in-flight image count. Call after init and after rebuild.
  void resetImageStates();

  std::unique_ptr<rhi::Swapchain> swapchain;
  std::vector<rhi::ResourceState> imageStates; // per-image layout state
  rhi::SubmitWaitPoint acquireWaitPoint{};
  rhi::SubmitSignalPoint renderCompleteSignal{};
  uint32_t currentImageIndex{0};
  bool hasAcquiredImage{false};
  bool vSync{true};
  // Debug counters: the headless harness asserts these stay zero.
  uint64_t acquireCount{0};
  uint64_t presentCount{0};
};

}  // namespace demo
