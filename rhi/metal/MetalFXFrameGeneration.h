#pragma once

// MetalFX frame generation (Metal 4 / macOS+iOS 26). A dedicated present thread
// interpolates an extra frame between each pair of rendered frames and presents
// both (interpolated, then real) with sub-frame pacing, doubling the display
// rate. This is a Metal-backend component; the render layer drives it through a
// backend-agnostic hook and never touches the native objects directly.

#include <Metal/Metal.hpp>
#include <Metal/MTL4CommandQueue.hpp>
#include <Metal/MTL4CommandAllocator.hpp>
#include <Metal/MTL4CommandBuffer.hpp>
#include <Metal/MTL4Compiler.hpp>
#include <MetalFX/MetalFX.hpp>
#include <QuartzCore/CAMetalLayer.hpp>

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

namespace demo::rhi::metal
{
class MetalFXFrameGeneration
{
public:
  static constexpr uint32_t kNumBuffers = 3;

  MetalFXFrameGeneration() = default;
  ~MetalFXFrameGeneration();

  MetalFXFrameGeneration(const MetalFXFrameGeneration&) = delete;
  MetalFXFrameGeneration& operator=(const MetalFXFrameGeneration&) = delete;

  bool init(MTL::Device* device, MTL4::Compiler* compiler, CA::MetalLayer* layer,
            float minPresentDuration);
  void shutdown();

  [[nodiscard]] bool supported() const noexcept { return m_supported; }

  void resize(uint32_t width, uint32_t height);

  // The display-resolution back buffer the final (post-processed) frame is copied
  // into before present. Triple-buffered.
  [[nodiscard]] MTL::Texture* backBuffer() const noexcept;

  // Screen-space UI overlay (RGBA8, display-res, triple-buffered). The render layer
  // draws ImGui into this instead of the composition when FG is active, so the UI
  // is never interpolated; the present thread alpha-blends it onto each drawable.
  [[nodiscard]] MTL::Texture* uiOverlay() const noexcept;
  [[nodiscard]] MTL::Texture* uiOverlayAt(uint32_t index) const noexcept;
  [[nodiscard]] uint32_t currentBufferIndex() const noexcept;

  // Copy the final (post-processed) frame into the current back buffer on the
  // render command buffer, before encodeInterpolation.
  void encodeBackBufferCopy(MTL4::CommandBuffer* commandBuffer, MTL::Texture* source);

  // Encode the interpolation of the current back buffer against the previous one.
  // depth/motion are render-resolution; color is the display-res back buffer.
  void encodeInterpolation(MTL4::CommandBuffer* commandBuffer,
                           MTL::Texture* depth, MTL::Texture* motion,
                           float motionScaleX, float motionScaleY,
                           float jitterX, float jitterY,
                           float fovRadians, float nearZ, float farZ, float aspect);

  // Hand the frame to the present thread (dual presentation). Called from the
  // render thread after the frame's GPU work is committed.
  void present();
  void drainPendingPresents();

  // The render queue signals this event after committing the frame (interpolation
  // included); the present thread waits on it before copying the interpolated frame.
  [[nodiscard]] MTL::SharedEvent* frameEvent() const noexcept { return m_frameEvent; }
  [[nodiscard]] uint64_t advanceFrameSignal() noexcept { return ++m_frameEventValue; }

private:
  void presentThreadFunction();
  void pacingThreadFunction();
  void ensureInterpolator(uint32_t inputWidth, uint32_t inputHeight,
                          MTL::PixelFormat depthFormat = MTL::PixelFormatDepth32Float);
  void releaseTargets();
  void copyTexture(MTL4::CommandBuffer* commandBuffer, MTL::Texture* dest,
                   MTL::Texture* src);
  void copyBlend(MTL4::CommandBuffer* commandBuffer, MTL::Texture* drawable,
                 MTL::Texture* src, MTL::Texture* overlay);

  bool m_supported{false};
  MTL::Device* m_device{nullptr};
  MTL4::Compiler* m_compiler{nullptr};
  CA::MetalLayer* m_layer{nullptr};
  MTL4FX::FrameInterpolator* m_interpolator{nullptr};
  MTL4::CommandQueue* m_presentQueue{nullptr};
  MTL4::CommandAllocator* m_presentAllocator{nullptr};
  MTL::SharedEvent* m_frameEvent{nullptr};
  MTL::SharedEvent* m_paceEvent{nullptr};
  MTL::SharedEvent* m_paceEvent2{nullptr};
  uint64_t m_frameEventValue{0};

  MTL::Texture* m_backBuffers[kNumBuffers]{nullptr, nullptr, nullptr};
  MTL::Texture* m_interpolationOutputs[kNumBuffers]{nullptr, nullptr, nullptr};
  MTL::Texture* m_copySources[kNumBuffers]{nullptr, nullptr, nullptr};
  MTL::Texture* m_uiOverlays[kNumBuffers]{nullptr, nullptr, nullptr};
  MTL::RenderPipelineState* m_copyPipeline{nullptr};
  MTL::ComputePipelineState* m_uiBlendPipeline{nullptr};
  MTL4::ArgumentTable* m_uiBlendArgTable{nullptr};
  MTL::Library* m_copyLibrary{nullptr};
  MTL::ResidencySet* m_fgResidencySet{nullptr};

  uint32_t m_width{0};
  uint32_t m_height{0};
  uint32_t m_inputWidth{0};
  uint32_t m_inputHeight{0};
  MTL::PixelFormat m_depthFormat{MTL::PixelFormatDepth32Float};
  uint32_t m_bufferIndex{0};
  float m_minDuration{0.0f};

  std::thread m_presentThread;
  std::thread m_pacingThread;
  std::mutex m_mutex;
  std::condition_variable m_scheduleCV;
  std::condition_variable m_threadCV;
  std::condition_variable m_pacingCV;
  int32_t m_numQueued{0};
  int32_t m_framesInFlight{0};
  uint32_t m_paceCount{0};
  bool m_presentsPending{false};
  int m_timerQueue{-1};
};
} // namespace demo::rhi::metal