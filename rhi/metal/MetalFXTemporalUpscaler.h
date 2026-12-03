#pragma once

// MetalFX temporal upscaling (Metal 4 / macOS+iOS 26). Renders the scene at a
// reduced input resolution and reconstructs the display-resolution image using
// color + depth + motion vectors + sub-pixel jitter. This is a Metal-backend
// component: the render layer drives it through a backend-agnostic hook and
// never touches the native MetalFX objects directly.

#include <Metal/Metal.hpp>
#include <Metal/MTL4Compiler.hpp>
#include <MetalFX/MetalFX.hpp>
#include <cstdint>

namespace demo::rhi::metal
{
class MetalFXTemporalUpscaler
{
public:
  MetalFXTemporalUpscaler() = default;
  ~MetalFXTemporalUpscaler();

  MetalFXTemporalUpscaler(const MetalFXTemporalUpscaler&) = delete;
  MetalFXTemporalUpscaler& operator=(const MetalFXTemporalUpscaler&) = delete;

  // Returns false when the device does not support Metal 4 MetalFX.
  bool init(MTL::Device* device, MTL4::Compiler* compiler);
  void shutdown();

  [[nodiscard]] bool supported() const noexcept { return m_supported; }

  // (Re)create the scaler and the display-resolution output texture. No-op when
  // the dimensions and depth format are unchanged. Zero dimensions are ignored (pre-layout).
  void resize(uint32_t inputWidth, uint32_t inputHeight,
              uint32_t outputWidth, uint32_t outputHeight,
              bool depthReversed,
              MTL::PixelFormat depthFormat = MTL::PixelFormatDepth32Float);

  // Encode one temporal-upscale pass onto the frame's Metal 4 command buffer.
  // color/depth/motion are input-resolution textures; jitter is the raw Halton
  // offset in pixel space (-0.5..0.5). The result lands in outputTexture().
  void encode(MTL4::CommandBuffer* commandBuffer,
              MTL::Texture* color, MTL::Texture* depth, MTL::Texture* motion,
              float jitterX, float jitterY, bool resetHistory,
              MTL::Texture* externalOutput = nullptr);

  [[nodiscard]] MTL::Texture* outputTexture() const noexcept { return m_output; }
  [[nodiscard]] uint32_t inputWidth() const noexcept { return m_inputWidth; }
  [[nodiscard]] uint32_t inputHeight() const noexcept { return m_inputHeight; }
  [[nodiscard]] uint32_t outputWidth() const noexcept { return m_outputWidth; }
  [[nodiscard]] uint32_t outputHeight() const noexcept { return m_outputHeight; }

private:
  void releaseOutput();

  bool m_supported{false};
  MTL::Device* m_device{nullptr};
  MTL4::Compiler* m_compiler{nullptr};
  MTL4FX::TemporalScaler* m_scaler{nullptr};
  MTL::Texture* m_output{nullptr};
  uint32_t m_inputWidth{0};
  uint32_t m_inputHeight{0};
  uint32_t m_outputWidth{0};
  uint32_t m_outputHeight{0};
  bool m_depthReversed{true};
  MTL::PixelFormat m_depthFormat{MTL::PixelFormatDepth32Float};
};
} // namespace demo::rhi::metal