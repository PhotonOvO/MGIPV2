#include "GPUDrivenTAAResolvePass.h"

#include "../ArgumentTables.h"
#include "../PassBindings.h"
#include "../RenderTypes.h"
#include "../../common/logger.h"
#include "../../rhi/RHIDevice.h"
#include "../../shaders/shader_io.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <span>

namespace demo
{
	GPUDrivenTAAResolvePass::GPUDrivenTAAResolvePass(Bindings bindings)
		: m_bindings(std::move(bindings))
	{
	}

	PassNode::HandleSlice<PassResourceDependency> GPUDrivenTAAResolvePass::getDependencies() const
	{
		static const std::array<PassResourceDependency, 5> dependencies = {
			PassResourceDependency::texture(kPassSceneColorHdrHandle, ResourceAccess::read, rhi::StageFlags::fragmentShader, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).required(),
			PassResourceDependency::texture(kPassSceneDepthHandle, ResourceAccess::read, rhi::StageFlags::fragmentShader, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).required(),
			PassResourceDependency::texture(kPassVelocityHandle, ResourceAccess::read, rhi::StageFlags::fragmentShader, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).required(),
			PassResourceDependency::texture(kPassSceneColorHistoryReadHandle, ResourceAccess::read,
			                                rhi::StageFlags::fragmentShader, rhi::HazardFlags::textureWrites, rhi::ResourceState::ShaderRead).required(false),
			PassResourceDependency::texture(kPassSceneColorHistoryWriteHandle, ResourceAccess::write,
			                                rhi::StageFlags::rasterColorOut, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ColorAttachment).required(),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	void GPUDrivenTAAResolvePass::maybeRecordTemporalDiff(const PassContext& context, rhi::TextureHandle output) const
	{
		const uint32_t target = context.params->debugOptions.temporalDiffFrame;
		if(target == 0u || m_diffStage >= 3u || output.isNull() || m_bindings.view.device == nullptr
			|| context.passBindings == nullptr)
			return;
		// A314: frame bindings, not renderer getters.
		const uint64_t counter = context.passBindings->temporalFrameCounter;
		const rhi::Extent2D ext = context.passBindings->displayExtent;
		if(ext.width == 0u || ext.height == 0u)
			return;
		const uint64_t texels = uint64_t(ext.width) * ext.height;
		const uint64_t bytes = texels * 8u; // rgba16float
		rhi::Device& device = *m_bindings.view.device;
		auto ensureBuf = [&](rhi::BufferHandle& b){
			if(b.isNull())
				b = device.createBuffer(rhi::BufferDesc{.size = bytes,
					.usage = rhi::BufferUsageFlags::transferDst,
					.memoryUsage = rhi::MemoryUsage::gpuToCpu, .debugName = "TemporalDiff"});
		};
		auto recordCopy = [&](rhi::BufferHandle buf){
			context.commandBuffer->barrier(rhi::StageFlags::compute | rhi::StageFlags::fragmentShader,
				rhi::StageFlags::transfer, rhi::HazardFlags::textureWrites);
			rhi::ComputeEncoder* copy = context.commandBuffer->beginComputePass();
			rhi::BufferTextureCopyDesc d{};
			d.buffer = buf; d.texture = output; d.width = ext.width; d.height = ext.height;
			copy->copyTextureToBuffer(d);
			context.commandBuffer->endEncoding();
		};
		if(m_diffStage == 0u)
		{
			if(counter != target) return;
			ensureBuf(m_diffBufA); if(m_diffBufA.isNull()) return;
			recordCopy(m_diffBufA); m_diffStage = 1u; return;
		}
		if(m_diffStage == 1u)
		{
			if(counter != target + 16u) return;
			ensureBuf(m_diffBufB); if(m_diffBufB.isNull()) return;
			recordCopy(m_diffBufB); m_diffStage = 2u; return;
		}
		if(counter < target + 18u) return;
		device.waitIdle();
		const auto* a = static_cast<const uint16_t*>(device.mapBuffer(m_diffBufA));
		const auto* b = static_cast<const uint16_t*>(device.mapBuffer(m_diffBufB));
		if(a == nullptr || b == nullptr){ m_diffStage = 3u; return; }
		const auto decodeHalf = [](uint16_t h) -> float {
			const uint32_t sign = (h >> 15) & 0x1u, exp = (h >> 10) & 0x1fu, mant = h & 0x3ffu;
			float v;
			if(exp == 0u) v = std::ldexp(static_cast<float>(mant), -24);
			else if(exp == 31u) v = mant != 0u ? NAN : INFINITY;
			else v = std::ldexp(static_cast<float>(mant + 1024u), static_cast<int>(exp) - 25);
			return sign != 0u ? -v : v;
		};
		double sum = 0.0; float maxd = 0.0f; uint64_t n = 0;
		for(uint64_t i = 0; i < texels; ++i)
		{
			for(uint32_t c = 0; c < 3u; ++c)
			{
				const float va = decodeHalf(a[i*4u+c]), vb = decodeHalf(b[i*4u+c]);
				const float d = std::fabs(va - vb);
				sum += d; if(d > maxd) maxd = d; ++n;
			}
		}
		const double mean = n != 0 ? sum / static_cast<double>(n) : 0.0;
		LOGI("[TEMPORAL-DIFF] frames %llu vs %llu (gap16, %ux%u): meanAbsDiff=%.5f  maxAbsDiff=%.4f  (HDR linear)",
			static_cast<unsigned long long>(target), static_cast<unsigned long long>(target+16),
			ext.width, ext.height, mean, maxd);
		device.unmapBuffer(m_diffBufA);
		device.unmapBuffer(m_diffBufB);
		m_diffStage = 3u;
	}

	bool GPUDrivenTAAResolvePass::shouldRecord(const PassContext& context) const
	{
		if (!context.commandBuffer || !context.params || !context.cameraAllocValid
			|| !context.transientAllocator || !context.passBindings || !context.params->frameTargets) return false;
		const auto& options = context.params->debugOptions;
		const auto& taa = m_bindings.view;
		if (taa.metalFxTemporalActive) return taa.device && !taa.sceneDepthImage.isNull();
		return options.enablePostProcessing && options.enableTAA && !taa.pipeline.isNull()
			&& !taa.inputArgumentTable.isNull() && !context.passBindings->lightingSceneArgumentTable.isNull();
	}

	void GPUDrivenTAAResolvePass::execute(const PassContext& context) const
	{
		if (context.commandBuffer == nullptr || context.params == nullptr
			|| context.transientAllocator == nullptr || !context.cameraAllocValid
			|| context.passBindings == nullptr)
		{
			return;
		}
		const PassBindings& bindings = *context.passBindings;
		const TAAResolveView& taa = m_bindings.view;

		const DebugPassOptions& options = context.params->debugOptions;
		const GPUDrivenFrameTargets* frameTargets = context.params->frameTargets;

		// MetalFX temporal upscaling replaces the internal TAA resolve: it reconstructs
		// the display-resolution image from render-res color+depth+motion and writes it
		// into the history texture the post chain already reads.
		if (taa.metalFxTemporalActive)
		{
			const rhi::Extent2D renderExtent = bindings.sceneExtent;
			const rhi::Extent2D displayExtent = bindings.displayExtent;
			if (taa.device != nullptr && frameTargets != nullptr && !frameTargets->surface.sceneColorHdrImage.isNull()
				&& !frameTargets->temporal.velocityImage.isNull()
				&& !frameTargets->temporal.sceneColorHistoryWriteImage.isNull()
				&& !taa.sceneDepthImage.isNull()
				&& renderExtent.width > 0u && renderExtent.height > 0u
				&& displayExtent.width > 0u && displayExtent.height > 0u)
			{
				rhi::Device::TemporalUpscaleDesc upscaleDesc{};
				upscaleDesc.color = frameTargets->surface.sceneColorHdrImage;
				upscaleDesc.depth = taa.sceneDepthImage;
				upscaleDesc.motion = frameTargets->temporal.velocityImage;
				upscaleDesc.output = frameTargets->temporal.sceneColorHistoryWriteImage;
				upscaleDesc.inputWidth = renderExtent.width;
				upscaleDesc.inputHeight = renderExtent.height;
				upscaleDesc.outputWidth = displayExtent.width;
				upscaleDesc.outputHeight = displayExtent.height;
				// Reversed-Z Metal projection has clip.w = -view.z, so adding jitterNdc to
				// projection[2][0/1] shifts content NDC by -jitterNdc. The content's
				// framebuffer pixel shift (what MetalFX's jitterOffset must equal) is:
				//   X: -jitterNdc.x * W/2  (no Y flip)  -> negate
				//   Y: +jitterNdc.y * H/2  (NDC->fb Y flip cancels the -) -> keep sign
				// currentJitterUv = jitterNdc * 0.5.
				upscaleDesc.jitterX = -taa.currentJitterUvX * static_cast<float>(renderExtent.width);
				upscaleDesc.jitterY = taa.currentJitterUvY * static_cast<float>(renderExtent.height);
				upscaleDesc.depthReversed = true;
				upscaleDesc.resetHistory = !taa.metalFxHistoryValid;
				context.commandBuffer->beginEvent("MetalFXTemporalUpscale");
				const rhi::TextureHandle upscaled =
					taa.device->encodeTemporalUpscale(*context.commandBuffer, upscaleDesc);
				context.commandBuffer->endEvent();
				if (!upscaled.isNull())
				{
					context.produced();
					if (m_bindings.onHistoryWritten)
					{
						m_bindings.onHistoryWritten();
					}
					if (m_bindings.setMetalFxHistoryValid)
					{
						m_bindings.setMetalFxHistoryValid(true);
					}
				}
			}
			if (context.recording != PassContext::Recording::produced) context.skip();
			maybeRecordTemporalDiff(context, frameTargets != nullptr ? frameTargets->temporal.sceneColorHistoryWriteImage : rhi::TextureHandle{});
			return;
		}

		const rhi::Extent2D renderExtent = bindings.sceneExtent;
		const rhi::Extent2D displayExtent = bindings.displayExtent;
		const PipelineHandle pipelineHandle = taa.pipeline;
		const rhi::ArgumentTableHandle inputTable = taa.inputArgumentTable;
		const rhi::ArgumentTableHandle sceneTable = bindings.lightingSceneArgumentTable;
		const bool taaWritesHistoryThisFrame = options.enablePostProcessing && options.enableTAA
			&& frameTargets != nullptr
			&& !frameTargets->surface.sceneColorHdrImage.isNull() && !frameTargets->surface.sceneColorHdrView.isNull()
			&& !frameTargets->temporal.velocityImage.isNull() && !frameTargets->temporal.velocityView.isNull()
			&& !frameTargets->temporal.sceneColorHistoryReadImage.isNull() && !frameTargets->temporal.sceneColorHistoryReadView.isNull()
			&& !frameTargets->temporal.sceneColorHistoryWriteImage.isNull() && !frameTargets->temporal.sceneColorHistoryWriteView.isNull()
			&& renderExtent.width > 0u && renderExtent.height > 0u
			&& displayExtent.width > 0u && displayExtent.height > 0u
			&& !pipelineHandle.isNull() && !inputTable.isNull() && !sceneTable.isNull();
		if (!taaWritesHistoryThisFrame)
		{
			context.skip();
			return;
		}

		context.commandBuffer->beginEvent("GPUDrivenTAAResolve");
		const rhi::RenderTargetDesc colorTarget{
			.texture = {},
			.view = frameTargets->temporal.sceneColorHistoryWriteView,
			.state = rhi::ResourceState::ColorAttachment,
			.loadOp = rhi::LoadOp::clear,
			.storeOp = rhi::StoreOp::store,
			.clearColor = {0.0f, 0.0f, 0.0f, 1.0f},
		};
		rhi::RenderEncoder* enc = context.commandBuffer->beginRenderPass(rhi::RenderPassDesc{
			.renderArea = {{0, 0}, displayExtent},
			.colorTargets = std::span{&colorTarget, 1},
			.depthTarget = nullptr,
		});
		enc->setViewport(rhi::Viewport{
			0.0f, 0.0f, static_cast<float>(displayExtent.width), static_cast<float>(displayExtent.height), 0.0f, 1.0f
		});
		enc->setScissor(rhi::Rect2D{{0, 0}, displayExtent});
		enc->setPipeline(pipelineHandle);
		enc->setArgumentTable(rhi::ShaderStage::fragment, shaderio::LSetTextures, inputTable);

		const TransientAllocator::Allocation& cameraAlloc = context.cameraAlloc;
		const shaderio::PostProcessUniforms postProcessUniforms{
			.params0 = glm::vec4(options.postExposure,
			                     options.bloomIntensity,
			                     options.bloomThreshold,
			                     options.enableBloom ? 1.0f : 0.0f),
			// params1.xy = render-res input texel; params1.zw = display-res history texel.
			.params1 = glm::vec4(1.0f / static_cast<float>(std::max(1u, renderExtent.width)),
			                     1.0f / static_cast<float>(std::max(1u, renderExtent.height)),
			                     1.0f / static_cast<float>(std::max(1u, displayExtent.width)),
			                     1.0f / static_cast<float>(std::max(1u, displayExtent.height))),
			// params2.xy = 当前帧 jitter（render-res 像素单位），filterInput 的 Lanczos 核中心
			.params2 = glm::vec4(taa.currentJitterUvX * static_cast<float>(renderExtent.width),
			                     taa.currentJitterUvY * static_cast<float>(renderExtent.height),
			                     0.0f, 0.0f),
			.params3 = glm::vec4(1.0f, 1.0f, 1.0f, 0.0f),
			// params4 = TAA 特性开关：filterInput / varianceBox / lottes / catmullRom
			.params4 = glm::vec4(options.taaFilterInput ? 1.0f : 0.0f,
			                     options.taaVarianceClip ? 1.0f : 0.0f,
			                     options.taaPreventFlicker ? 1.0f : 0.0f,
			                     options.taaCatmullRom ? 1.0f : 0.0f),
			.params5 = glm::vec4(1.0f,
			                     taa.taaHistoryValid ? 1.0f : 0.0f,
			                     std::clamp(options.taaBlendWeight, 0.0f, 0.98f),
			                     0.0f),
		};
		const TransientAllocator::Allocation postProcessAlloc =
			context.transientAllocator->allocate(sizeof(postProcessUniforms), 256);
		std::memcpy(postProcessAlloc.cpuPtr, &postProcessUniforms, sizeof(postProcessUniforms));
		context.transientAllocator->flushAllocation(postProcessAlloc, sizeof(postProcessUniforms));
		enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, {},
		                      cameraAlloc.offset, 0);
		enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, {},
		                      postProcessAlloc.offset, 0);
		enc->setArgumentTable(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, sceneTable);
		enc->draw(rhi::DrawDesc{.vertexCount = 3, .instanceCount = 1, .firstVertex = 0, .firstInstance = 0});
		if (m_bindings.onHistoryWritten)
		{
			m_bindings.onHistoryWritten();
		}

		context.commandBuffer->endEncoding();
		context.produced();
		context.commandBuffer->endEvent();
	}
} // namespace demo
