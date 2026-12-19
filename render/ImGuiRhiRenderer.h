#pragma once

#include "ScreenOverlay.h"

namespace demo
{
  class ImGuiRhiRenderer final : public ScreenOverlay
  {
  public:
    void prepareUi(const RenderParams& params, const OverlayCallbacks& callbacks) const override;
    ImGuiRhiRenderer();
    ~ImGuiRhiRenderer() override;

    ImGuiRhiRenderer(const ImGuiRhiRenderer&) = delete;
    ImGuiRhiRenderer& operator=(const ImGuiRhiRenderer&) = delete;

    void init(const InitInfo& info) override;
    void shutdown() override;
    void newFrame() override;

    void render(
      rhi::CommandBuffer& commandBuffer,
      rhi::TextureHandle target,
      rhi::TextureViewHandle targetView,
      rhi::Extent2D targetExtent,
      uint32_t frameIndex,
      ImDrawData* prepared = nullptr) override;

    [[nodiscard]] bool isInitialized() const override;

    [[nodiscard]] TextureID registerTexture(
      rhi::TextureViewHandle view,
      rhi::ArgumentAccessIntent accessIntent = rhi::ArgumentAccessIntent::readWrite) override;
    void unregisterTexture(TextureID textureId) override;

  private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
  };
} // namespace demo
