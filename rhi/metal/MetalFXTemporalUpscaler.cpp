#include "MetalFXTemporalUpscaler.h"

#include <Metal/MTL4Compiler.hpp>

namespace demo::rhi::metal
{
MetalFXTemporalUpscaler::~MetalFXTemporalUpscaler()
{
  shutdown();
}

bool MetalFXTemporalUpscaler::init(MTL::Device* device, MTL4::Compiler* compiler)
{
  shutdown();
  if(device == nullptr || compiler == nullptr)
    return false;
  if(!MTLFX::TemporalScalerDescriptor::supportsMetal4FX(device))
    return false;
  m_device = device;
  m_device->retain();
  // Borrowed: the compiler is owned by MetalDevice and outlives this component.
  m_compiler = compiler;
  m_supported = true;
  return true;
}

void MetalFXTemporalUpscaler::shutdown()
{
  releaseOutput();
  if(m_scaler != nullptr)
  {
    m_scaler->release();
    m_scaler = nullptr;
  }
  if(m_device != nullptr)
  {
    m_device->release();
    m_device = nullptr;
  }
  m_compiler = nullptr;
  m_supported = false;
  m_inputWidth = m_inputHeight = m_outputWidth = m_outputHeight = 0;
}

void MetalFXTemporalUpscaler::releaseOutput()
{
  if(m_output != nullptr)
  {
    m_output->release();
    m_output = nullptr;
  }
}

void MetalFXTemporalUpscaler::resize(uint32_t inputWidth, uint32_t inputHeight,
                                     uint32_t outputWidth, uint32_t outputHeight,
                                     bool depthReversed,
                                     MTL::PixelFormat depthFormat)
{
  if(!m_supported || inputWidth == 0 || inputHeight == 0 ||
     outputWidth == 0 || outputHeight == 0)
    return;
  if(depthFormat == MTL::PixelFormatInvalid)
    depthFormat = MTL::PixelFormatDepth32Float;
  if(inputWidth == m_inputWidth && inputHeight == m_inputHeight &&
     outputWidth == m_outputWidth && outputHeight == m_outputHeight &&
     depthReversed == m_depthReversed && depthFormat == m_depthFormat &&
     m_scaler != nullptr)
    return;

  if(m_scaler != nullptr)
  {
    m_scaler->release();
    m_scaler = nullptr;
  }
  releaseOutput();

  auto* desc = MTLFX::TemporalScalerDescriptor::alloc()->init();
  desc->setInputWidth(inputWidth);
  desc->setInputHeight(inputHeight);
  desc->setOutputWidth(outputWidth);
  desc->setOutputHeight(outputHeight);
  desc->setColorTextureFormat(MTL::PixelFormatRGBA16Float);
  desc->setDepthTextureFormat(depthFormat);
  desc->setMotionTextureFormat(MTL::PixelFormatRG16Float);
  desc->setOutputTextureFormat(MTL::PixelFormatRGBA16Float);
  m_scaler = desc->newTemporalScaler(m_device, m_compiler);
  desc->release();
  if(m_scaler == nullptr)
    return;

  m_scaler->setDepthReversed(depthReversed);
  m_scaler->setInputContentWidth(inputWidth);
  m_scaler->setInputContentHeight(inputHeight);
  // The engine velocity texture stores (currentUv - previousUv) in framebuffer UV
  // (Y-down). To reproduce the validated RTRDemo MetalFX pixel motion (NDC
  // prev-cur delta scaled by +0.5*extent), the equivalent UV scale is (-W, +H):
  // X negates, Y keeps sign because the NDC Y-up -> framebuffer Y-down flip is
  // already absorbed by the UV velocity's Y direction.
  m_scaler->setMotionVectorScaleX(-static_cast<float>(inputWidth));
  m_scaler->setMotionVectorScaleY(static_cast<float>(inputHeight));

  // MetalFX writes the output via internal compute, so ShaderWrite is required
  // (missing it silently yields a black image).
  auto* texDesc = MTL::TextureDescriptor::texture2DDescriptor(
    MTL::PixelFormatRGBA16Float, outputWidth, outputHeight, /*mipmapped*/ false);
  texDesc->setUsage(MTL::TextureUsageShaderRead | MTL::TextureUsageShaderWrite |
                    MTL::TextureUsageRenderTarget);
  texDesc->setStorageMode(MTL::StorageModePrivate);
  m_output = m_device->newTexture(texDesc);
  texDesc->release();

  m_inputWidth = inputWidth;
  m_inputHeight = inputHeight;
  m_outputWidth = outputWidth;
  m_outputHeight = outputHeight;
  m_depthReversed = depthReversed;
  m_depthFormat = depthFormat;
}

void MetalFXTemporalUpscaler::encode(MTL4::CommandBuffer* commandBuffer,
                                     MTL::Texture* color, MTL::Texture* depth,
                                     MTL::Texture* motion,
                                     float jitterX, float jitterY, bool resetHistory,
                                     MTL::Texture* externalOutput)
{
  MTL::Texture* output = externalOutput != nullptr ? externalOutput : m_output;
  if(m_scaler == nullptr || output == nullptr || commandBuffer == nullptr ||
     color == nullptr || depth == nullptr || motion == nullptr)
    return;
  // Metal 4 does not track hazards, and the RHI defers its pass barriers to the
  // next RHI encoder, which starts only after this native encode. Without a
  // producer barrier here MetalFX can overlap the passes that write color/depth/
  // motion and read a partially written, differently jittered input.
  MTL4::ComputeCommandEncoder* barrierEncoder = commandBuffer->computeCommandEncoder();
  if(barrierEncoder != nullptr)
  {
    barrierEncoder->barrierAfterStages(MTL::StageAll, MTL::StageAll,
                                       MTL4::VisibilityOptionDevice);
    barrierEncoder->endEncoding();
  }
  m_scaler->setColorTexture(color);
  m_scaler->setDepthTexture(depth);
  m_scaler->setMotionTexture(motion);
  m_scaler->setOutputTexture(output);
  m_scaler->setJitterOffsetX(jitterX);
  m_scaler->setJitterOffsetY(jitterY);
  m_scaler->setReset(resetHistory);
  m_scaler->encodeToCommandBuffer(commandBuffer);
}
} // namespace demo::rhi::metal