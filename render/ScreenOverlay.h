#pragma once

#include "ImGuiRhiTypes.h"

#include "../rhi/RHICommandBuffer.h"
#include "../rhi/RHIDevice.h"

#include <cstdint>
#include <memory>

struct ImDrawData;

namespace demo
{
  struct RenderParams;
  struct OverlayCallbacks;

  class ScreenOverlay
  {
  public:
    using TextureID = uint64_t;

    struct InitInfo
    {
      rhi::Device* device{nullptr};
      rhi::TextureFormat swapchainFormat{rhi::TextureFormat::undefined};
      uint32_t frameCount{0};
      void* window{nullptr};
    };

    virtual ~ScreenOverlay() = default;
    virtual void prepareUi(const RenderParams& params, const OverlayCallbacks& callbacks) const = 0;
    virtual void init(const InitInfo& info) = 0;
    virtual void shutdown() = 0;
    virtual void newFrame() = 0;

    virtual void render(
      rhi::CommandBuffer& commandBuffer,
      rhi::TextureHandle target,
      rhi::TextureViewHandle targetView,
      rhi::Extent2D targetExtent,
      uint32_t frameIndex,
      ImDrawData* prepared = nullptr) = 0;

    [[nodiscard]] virtual bool isInitialized() const = 0;

    [[nodiscard]] virtual TextureID registerTexture(
      rhi::TextureViewHandle view,
      rhi::ArgumentAccessIntent accessIntent = rhi::ArgumentAccessIntent::readWrite) = 0;
    virtual void unregisterTexture(TextureID textureId) = 0;

  };
}
