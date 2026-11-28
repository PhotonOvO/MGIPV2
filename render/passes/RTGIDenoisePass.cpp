#include "RTGIDenoisePass.h"

#include "../ArgumentTables.h"
#include "../GPUDrivenRenderer.h"
#include "../../shaders/shader_io.h"

#include <algorithm>
#include <array>
#include <span>

namespace demo
{
	RTGIDenoisePass::RTGIDenoisePass(GPUDrivenRenderer* renderer)
		: m_renderer(renderer)
	{
	}

	PassNode::HandleSlice<PassResourceDependency> RTGIDenoisePass::getDependencies() const
	{
		// The raw targets are renderer-private storage outputs of RTGITracePass (no pass
		// handle); depth/normals are sampled inputs. The trailing barrier in the trace
		// pass plus the local barriers here cover the write->read hazards.
		static const std::array<PassResourceDependency, 2> dependencies = {
			PassResourceDependency::texture(kPassSceneDepthHandle, ResourceAccess::read, rhi::ShaderStage::compute,
			                                rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassGBuffer1Handle, ResourceAccess::read, rhi::ShaderStage::compute,
			                                rhi::ResourceState::ShaderRead),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	void RTGIDenoisePass::denoiseTarget(const PassContext& context, rhi::TextureViewHandle rawView,
	                                    rhi::TextureViewHandle historyRead, rhi::TextureViewHandle historyWrite,
	                                    rhi::TextureViewHandle resolvedView, rhi::TextureHandle rawImage,
	                                    rhi::TextureHandle historyWriteImage, rhi::TextureHandle resolvedImage) const
	{
		const demo::DDGIConfig& cfg = m_renderer->getDDGIConfig();
		const rhi::Extent2D extent = m_renderer->getRTGITraceExtent();
		const GPUDrivenSceneView* sceneView = context.params->gpuDrivenSceneView;
		if (extent.width == 0u || extent.height == 0u || sceneView == nullptr || rawView.isNull()
			|| resolvedView.isNull())
		{
			return;
		}
		const uint32_t gx = (extent.width + 7u) / 8u;
		const uint32_t gy = (extent.height + 7u) / 8u;
		const rhi::BufferHandle cameraBuffer = context.transientAllocator->getBufferHandle();
		const uint32_t cameraOffset = context.cameraAlloc.offset;

		// T4.1 temporal accumulation: raw + history[read] -> history[write].
		rhi::TextureViewHandle spatialSource = rawView;
		rhi::TextureHandle spatialSourceImage = rawImage;
		if (cfg.rtgiTemporalEnabled && !m_renderer->getRTGITemporalPipelineHandle().isNull()
			&& context.cameraAllocValid && !cameraBuffer.isNull())
		{
			const rhi::ArgumentTableHandle table = m_renderer->acquireRTGITemporalTable(
				rawView, historyRead, sceneView->sceneDepthView, sceneView->gbufferViews[1],
				m_renderer->getRTGIPrevDepthView(), historyWrite, cameraBuffer, cameraOffset);
			if (!table.isNull())
			{
				const shaderio::GPUDrivenAOPushConstants push{
					.params0 = glm::vec4(static_cast<float>(extent.width), static_cast<float>(extent.height),
					                     static_cast<float>(std::max(1u, cfg.rtgiHistoryMaxFrames)), 0.0f),
					.params1 = glm::vec4(0.0f),
				};
				rhi::ComputeEncoder* enc = context.commandBuffer->beginComputePass();
				enc->setPipeline(m_renderer->getRTGITemporalPipelineHandle());
				enc->setArgumentTable(0, table);
				enc->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{&push, 1}));
				enc->dispatch(rhi::DispatchDesc{gx, gy, 1u});
				context.commandBuffer->endEncoding();
				context.commandBuffer->barrier(rhi::StageFlags::compute, rhi::StageFlags::compute,
				                               rhi::HazardFlags::textureWrites);
				spatialSource = historyWrite;
				spatialSourceImage = historyWriteImage;
			}
		}

		if (cfg.rtgiSpatialEnabled && !m_renderer->getRTGISpatialPipelineHandle().isNull())
		{
			// T4.2 a-trous: ping-pong scratch, final iteration writes the resolved target.
			const uint32_t iterations = std::clamp(cfg.rtgiSpatialIterations, 1u, 5u);
			rhi::TextureViewHandle source = spatialSource;
			for (uint32_t i = 0; i < iterations; ++i)
			{
				const bool last = (i == iterations - 1u);
				const rhi::TextureViewHandle dest =
					last ? resolvedView : m_renderer->getRTGIDenoiseTempView(i % 2u);
				const rhi::ArgumentTableHandle table = m_renderer->acquireRTGISpatialTable(
					source, sceneView->sceneDepthView, sceneView->gbufferViews[1], dest);
				if (table.isNull())
				{
					break;
				}
				const shaderio::GPUDrivenAOPushConstants push{
					.params0 = glm::vec4(static_cast<float>(extent.width), static_cast<float>(extent.height),
					                     static_cast<float>(1u << i), 0.0f),
					.params1 = glm::vec4(500.0f, 64.0f, 5.0f, 0.0f),
				};
				rhi::ComputeEncoder* enc = context.commandBuffer->beginComputePass();
				enc->setPipeline(m_renderer->getRTGISpatialPipelineHandle());
				enc->setArgumentTable(0, table);
				enc->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{&push, 1}));
				enc->dispatch(rhi::DispatchDesc{gx, gy, 1u});
				context.commandBuffer->endEncoding();
				context.commandBuffer->barrier(rhi::StageFlags::compute, rhi::StageFlags::compute,
				                               rhi::HazardFlags::textureWrites);
				source = dest;
			}
		}
		else
		{
			// T4.3 bypass: copy the (temporal or raw) source straight to resolved.
			rhi::ComputeEncoder* enc = context.commandBuffer->beginComputePass();
			rhi::TextureBlitDesc blit{};
			blit.srcTexture = spatialSourceImage;
			blit.dstTexture = resolvedImage;
			blit.aspect = rhi::TextureAspect::color;
			blit.srcOffsets[1] = {static_cast<int32_t>(extent.width), static_cast<int32_t>(extent.height), 1};
			blit.dstOffsets[1] = {static_cast<int32_t>(extent.width), static_cast<int32_t>(extent.height), 1};
			enc->blitTexture(blit);
			context.commandBuffer->endEncoding();
			context.commandBuffer->barrier(rhi::StageFlags::compute, rhi::StageFlags::compute,
			                               rhi::HazardFlags::textureWrites);
		}
	}

	void RTGIDenoisePass::execute(const PassContext& context) const
	{
		if (m_renderer == nullptr || context.commandBuffer == nullptr || context.params == nullptr
			|| context.transientAllocator == nullptr || !m_renderer->isRTGIEnabled())
		{
			return;
		}
		const GPUDrivenSceneView* sceneView = context.params->gpuDrivenSceneView;
		if (sceneView == nullptr || sceneView->sceneDepthView.isNull())
		{
			return;
		}

		context.commandBuffer->beginEvent("RTGIDenoisePass");

		const uint32_t readIdx = static_cast<uint32_t>(m_renderer->getTemporalFrameCounter() & 1u);
		const uint32_t writeIdx = readIdx ^ 1u;

		denoiseTarget(context, m_renderer->getRTGIView(),
		              m_renderer->getRTGIHistoryView(readIdx), m_renderer->getRTGIHistoryView(writeIdx),
		              m_renderer->getRTGIDiffuseResolvedView(), m_renderer->getRTGIDiffuseRawImage(),
		              m_renderer->getRTGIHistoryImage(writeIdx), m_renderer->getRTGIDiffuseResolvedImage());

		if (m_renderer->getDDGIConfig().rtgiReflectionsEnabled && !m_renderer->getRTReflectionRawView().isNull())
		{
			denoiseTarget(context, m_renderer->getRTReflectionRawView(),
			              m_renderer->getRTReflectionHistoryView(readIdx),
			              m_renderer->getRTReflectionHistoryView(writeIdx),
			              m_renderer->getRTReflectionResolvedView(), m_renderer->getRTReflectionRawImage(),
			              m_renderer->getRTReflectionHistoryImage(writeIdx),
			              m_renderer->getRTReflectionResolvedImage());
		}

		// Snapshot current depth into prev-depth for NEXT frame's temporal reprojection.
		// Runs after the temporal pass has read the old prev-depth.
		if (!m_renderer->getRTGIPrevDepthPipelineHandle().isNull()
			&& !m_renderer->getRTGIPrevDepthTable(context.frameIndex).isNull())
		{
			const rhi::Extent2D extent = sceneView->sceneDepthExtent;
			const shaderio::GPUDrivenAOPushConstants push{
				.params0 = glm::vec4(static_cast<float>(extent.width), static_cast<float>(extent.height), 0.0f, 0.0f),
				.params1 = glm::vec4(0.0f),
			};
			rhi::ComputeEncoder* enc = context.commandBuffer->beginComputePass();
			enc->setPipeline(m_renderer->getRTGIPrevDepthPipelineHandle());
			enc->setArgumentTable(0, m_renderer->getRTGIPrevDepthTable(context.frameIndex));
			enc->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{&push, 1}));
			enc->dispatch(rhi::DispatchDesc{(extent.width + 7u) / 8u, (extent.height + 7u) / 8u, 1u});
			context.commandBuffer->endEncoding();
		}

		context.commandBuffer->barrier(rhi::StageFlags::compute,
		                               rhi::StageFlags::compute | rhi::StageFlags::fragmentShader,
		                               rhi::HazardFlags::textureWrites);
		context.commandBuffer->endEvent();
	}
} // namespace demo