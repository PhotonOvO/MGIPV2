#pragma once

#include "RHIHandles.h"
#include "RHIQueue.h"
#include "RHITypes.h"

namespace demo::rhi {

class CommandBuffer;

struct AcquireResult
{
  enum class Status
  {
    success,
    suboptimal,
    outOfDate,
    notReady,  // Image not available yet from a non-blocking acquire.
  };

  TextureHandle texture{};
  uint32_t      imageIndex{0};
  Status        status{Status::success};
  SubmitWaitPoint waitPoint{};
  SubmitSignalPoint signalPoint{};
};

struct PresentResult
{
  enum class Status
  {
    success,
    suboptimal,
    outOfDate,
  };

  Status status{Status::success};
};

class Swapchain
{
public:
  virtual ~Swapchain() = default;

  virtual AcquireResult acquireNextImage()           = 0;
  // Backends that require a final drawable copy can append it to the frame
  // command buffer before submission. Direct-present backends keep the no-op.
  virtual void          encodePresent(CommandBuffer& /*commandBuffer*/) {}
  virtual PresentResult present()                    = 0;
  // Releases backend swapchain resources; called by the render layer at shutdown.
  virtual void          deinit() {}
  // Present-control knobs; backends without support inherit the no-op defaults.
  virtual void          setVSync(bool /*vSync*/) {}
  virtual void          setFullscreen(bool /*enabled*/, void* /*platformHandle*/) {}
  // Human-readable negotiated present mode (debug/UI display only).
  virtual const char*   getPresentModeName() const { return "Unknown"; }
  virtual void          requestRebuild()             = 0;
  virtual bool          needsRebuild() const         = 0;
  virtual void          rebuild()                    = 0;
  virtual TextureHandle     currentTexture() const       = 0;
  virtual TextureViewHandle textureView(uint32_t) const { return {}; }
  virtual Extent2D      getExtent() const            = 0;
  virtual uint32_t      getMaxFramesInFlight() const = 0;
  virtual uint32_t      getRequestedImageCount() const = 0;
  // Returns the negotiated swapchain format as a portable TextureFormat.
  // D3D12/Metal stubs inherit this default and return undefined until the backend overrides.
  virtual TextureFormat getFormat() const { return TextureFormat::undefined; }

  // --- Frame generation (MetalFX on Metal; no-op elsewhere) ------------------
  // When enabled the backend interpolates an extra frame between rendered frames
  // and owns dual presentation. Inputs are render-resolution depth/motion plus
  // camera/jitter metadata; color is the backend's final display-res frame.
  struct FrameGenerationDesc
  {
    TextureHandle depth{};
    TextureHandle motion{};
    float motionScaleX{0.0f};
    float motionScaleY{0.0f};
    float jitterX{0.0f};
    float jitterY{0.0f};
    float fovRadians{1.0f};
    float nearZ{0.1f};
    float farZ{1000.0f};
    float aspect{1.0f};
  };
  virtual void setFrameGenerationEnabled(bool /*enabled*/) {}
  virtual void setFrameGenerationInputs(const FrameGenerationDesc& /*desc*/) {}
  virtual bool frameGenerationActive() const { return false; }
  // FG UI overlay: when FG is active the render layer draws ImGui into this overlay
  // instead of the composition, so the UI is never interpolated; the present thread
  // alpha-blends it onto each drawable. Returns null handles when FG is inactive.
  virtual TextureHandle frameGenerationUiOverlayTexture() const { return {}; }
  virtual TextureViewHandle frameGenerationUiOverlayView() const { return {}; }
  // Native swapchain handles are backend-internal. Cast to VulkanSwapchain for
};

}  // namespace demo::rhi
