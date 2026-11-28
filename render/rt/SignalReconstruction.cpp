#include "SignalReconstruction.h"

#include "../ArgumentTables.h"
#include "../EmbeddedShaderLibrary.h"
#include "../ShaderInterop.h"
#include "../../shaders/shader_io.h"
#ifdef USE_SLANG
#include "_autogen/rtgi_spatial.slang.h"
#include "_autogen/rtgi_temporal.slang.h"
#endif

#include <algorithm>
#include <array>
#include <span>

namespace demo
{
	namespace
	{
		bool createComputeShaderPipeline(RenderDevice& renderDevice,
		                                 std::span<const uint32_t> words,
		                                 const char* entryPoint,
		                                 rhi::ArgumentLayoutHandle layout,
		                                 uint32_t rootConstantBytes,
		                                 uint32_t specializationVariant,
		                                 const char* debugName,
		                                 rhi::ShaderLibraryHandle& outLib,
		                                 PipelineHandle& outPipeline)
		{
			rhi::Device& device = renderDevice.getRHIDevice();
			outLib = loadEmbeddedSpirvLibrary(device, words.data(), words.size_bytes(), debugName);
			if (outLib.isNull())
			{
				return false;
			}
			const std::array<rhi::ArgumentLayoutHandle, 1> layouts{{layout}};
			const std::array<rhi::RootBindingDesc, 1> roots{{
				{
					.slot = kPrimaryRootConstantsSlot,
					.kind = rhi::RootBindingKind::constants,
					.visibility = rhi::ShaderStage::compute,
					.size = rootConstantBytes,
					.alignment = alignof(shaderio::GPUDrivenAOPushConstants),
				},
			}};
			const rhi::PipelineBindingSchemaStorage schema{layouts, roots};
			outPipeline = device.createComputePipeline(rhi::ComputePipelineDesc{
				.shaderStage = {
					.stage = rhi::ShaderStage::compute,
					.library = outLib,
					.entryPoint = entryPoint,
				},
				.bindingSchema = schema.view(),
				.threadgroupSize = {8u, 8u, 1u},
				.specializationVariant = specializationVariant,
			});
			return !outPipeline.isNull();
		}
	} // namespace

	bool SignalReconstruction::initialize(RenderDevice& renderDevice)
	{
		shutdown(renderDevice);

		const std::array<ArgumentLayoutEntry, 10> temporalEntries{{
			{0, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{1, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{2, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{3, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{4, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{5, rhi::ShaderStage::compute, rhi::BindlessResourceType::uniformBuffer, 1},
			{6, rhi::ShaderStage::compute, rhi::BindlessResourceType::storageTexture, 1},
			{7, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{8, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{9, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
		}};
		m_temporalLayout = renderDevice.createArgumentLayout(ArgumentLayoutDesc{
			.entries = temporalEntries.data(),
			.entryCount = static_cast<uint32_t>(temporalEntries.size()),
		});

		const std::array<ArgumentLayoutEntry, 5> spatialEntries{{
			{0, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{1, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{2, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{3, rhi::ShaderStage::compute, rhi::BindlessResourceType::storageTexture, 1},
			{4, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
		}};
		m_spatialLayout = renderDevice.createArgumentLayout(ArgumentLayoutDesc{
			.entries = spatialEntries.data(),
			.entryCount = static_cast<uint32_t>(spatialEntries.size()),
		});
		for (uint32_t f = 0; f < kFrameSlots; ++f)
		{
			for (uint32_t i = 0; i < kTemporalPoolPerFrame; ++i)
			{
				m_temporalTables[f][i] = renderDevice.createPersistentArgumentTable(
					m_temporalLayout, "signal-recon-temporal");
			}
			for (uint32_t i = 0; i < kSpatialPoolPerFrame; ++i)
			{
				m_spatialTables[f][i] = renderDevice.createPersistentArgumentTable(
					m_spatialLayout, "signal-recon-spatial");
			}
		}
		m_lastPoolFrameNumber = ~0ull;
		m_temporalPoolCursor = 0u;
		m_spatialPoolCursor = 0u;

#ifdef USE_SLANG
		createComputeShaderPipeline(
			renderDevice, rtgi_temporal_slang,
			"kernelRTGITemporal", m_temporalLayout,
			sizeof(shaderio::GPUDrivenAOPushConstants), 0x6306u,
			"signal-recon-temporal", m_temporalShaderLib, m_temporalPipeline);
		createComputeShaderPipeline(
			renderDevice, rtgi_spatial_slang,
			"kernelRTGISpatial", m_spatialLayout,
			sizeof(shaderio::GPUDrivenAOPushConstants), 0x6307u,
			"signal-recon-spatial", m_spatialShaderLib, m_spatialPipeline);
#endif
		return isReady();
	}

	void SignalReconstruction::ensureScratchExtent(RenderDevice& renderDevice, rhi::Extent2D extent)
	{
		if (extent.width == 0u || extent.height == 0u)
		{
			return;
		}
		if (m_scratchExtent.width == extent.width && m_scratchExtent.height == extent.height
			&& !m_scratchImages[0].isNull())
		{
			return;
		}
		destroyScratch(renderDevice);
		rhi::Device& device = renderDevice.getRHIDevice();
		for (uint32_t i = 0; i < 2u; ++i)
		{
			m_scratchImages[i] = device.createTexture(rhi::TextureDesc{
				.dimension = rhi::TextureDimension::e2D,
				.format = rhi::TextureFormat::rgba16Sfloat,
				.usage = rhi::TextureUsageFlags::storage | rhi::TextureUsageFlags::sampled
					| rhi::TextureUsageFlags::transferSrc | rhi::TextureUsageFlags::transferDst,
				.extent = {extent.width, extent.height, 1u},
				.mipLevels = 1u,
				.arrayLayers = 1u,
				.debugName = i == 0u ? "SignalReconScratch0" : "SignalReconScratch1",
			});
			if (!m_scratchImages[i].isNull())
			{
				m_scratchViews[i] = device.createTextureView(rhi::TextureViewCreateDesc{
					.image = m_scratchImages[i],
					.format = rhi::TextureFormat::rgba16Sfloat,
					.viewType = rhi::ImageViewType::e2D,
					.aspect = rhi::TextureAspect::color,
					.levelCount = 1u,
					.layerCount = 1u,
					.debugName = i == 0u ? "SignalReconScratch0View" : "SignalReconScratch1View",
				});
			}
		}
		m_scratchExtent = extent;
	}

	void SignalReconstruction::destroyScratch(RenderDevice& renderDevice)
	{
		rhi::Device& device = renderDevice.getRHIDevice();
		for (uint32_t i = 0; i < 2u; ++i)
		{
			if (!m_scratchViews[i].isNull()) device.destroyTextureView(m_scratchViews[i]);
			if (!m_scratchImages[i].isNull()) device.destroyTexture(m_scratchImages[i]);
			m_scratchViews[i] = {};
			m_scratchImages[i] = {};
		}
		m_scratchExtent = {};
	}

	void SignalReconstruction::shutdown(RenderDevice& renderDevice)
	{
		destroyScratch(renderDevice);
		rhi::Device& device = renderDevice.getRHIDevice();
		if (!m_temporalPipeline.isNull()) device.destroyPipeline(m_temporalPipeline);
		if (!m_spatialPipeline.isNull()) device.destroyPipeline(m_spatialPipeline);
		if (!m_temporalShaderLib.isNull()) device.destroyShaderLibrary(m_temporalShaderLib);
		if (!m_spatialShaderLib.isNull()) device.destroyShaderLibrary(m_spatialShaderLib);
		m_temporalPipeline = {};
		m_spatialPipeline = {};
		m_temporalShaderLib = {};
		m_spatialShaderLib = {};
		for (uint32_t f = 0; f < kFrameSlots; ++f)
		{
			for (uint32_t i = 0; i < kTemporalPoolPerFrame; ++i)
			{
				if (!m_temporalTables[f][i].isNull()) renderDevice.destroyArgumentTable(m_temporalTables[f][i]);
				m_temporalTables[f][i] = {};
			}
			for (uint32_t i = 0; i < kSpatialPoolPerFrame; ++i)
			{
				if (!m_spatialTables[f][i].isNull()) renderDevice.destroyArgumentTable(m_spatialTables[f][i]);
				m_spatialTables[f][i] = {};
			}
		}
		if (!m_temporalLayout.isNull()) device.destroyArgumentLayout(m_temporalLayout);
		if (!m_spatialLayout.isNull()) device.destroyArgumentLayout(m_spatialLayout);
		m_temporalLayout = {};
		m_spatialLayout = {};
	}

	void SignalReconstruction::execute(RenderDevice& renderDevice, const PassContext& context,
	                                   const DenoiseRequest& req) const
	{
		if (context.commandBuffer == nullptr || req.extent.width == 0u || req.extent.height == 0u
			|| req.rawView.isNull() || req.resolvedView.isNull()
			|| req.depthView.isNull() || req.gbuffer0View.isNull() || req.gbuffer1View.isNull())
		{
			return;
		}
		const uint32_t gx = (req.extent.width + 7u) / 8u;
		const uint32_t gy = (req.extent.height + 7u) / 8u;
		if (m_lastPoolFrameNumber != context.frameNumber)
		{
			m_lastPoolFrameNumber = context.frameNumber;
			m_temporalPoolCursor = 0u;
			m_spatialPoolCursor = 0u;
		}
		const uint32_t frameSlot = context.frameIndex % kFrameSlots;

		// Stage 1: Temporal accumulation (surface motion vector or parallax reflection).
		rhi::TextureViewHandle spatialSource = req.rawView;
		rhi::TextureHandle spatialSourceImage = req.rawImage;
		if (req.temporalEnabled && !m_temporalPipeline.isNull() && !m_temporalLayout.isNull()
			&& !req.historyReadView.isNull() && !req.historyWriteView.isNull()
			&& !req.velocityView.isNull() && !req.prevDepthView.isNull()
			&& !req.prevNormalView.isNull() && !req.cameraBuffer.isNull())
		{
			const std::array<rhi::ArgumentWrite, 10> writes{{
				{.binding = 0, .type = rhi::ArgumentType::sampledTexture, .textureView = req.rawView,
				 .accessIntent = rhi::ArgumentAccessIntent::readWrite},
				{.binding = 1, .type = rhi::ArgumentType::sampledTexture, .textureView = req.historyReadView,
				 .accessIntent = rhi::ArgumentAccessIntent::readWrite},
				{.binding = 2, .type = rhi::ArgumentType::sampledTexture, .textureView = req.depthView},
				{.binding = 3, .type = rhi::ArgumentType::sampledTexture, .textureView = req.gbuffer1View},
				{.binding = 4, .type = rhi::ArgumentType::sampledTexture, .textureView = req.prevDepthView,
				 .accessIntent = rhi::ArgumentAccessIntent::readWrite},
				{.binding = 5, .type = rhi::ArgumentType::uniformBuffer, .buffer = req.cameraBuffer,
				 .offset = req.cameraOffset, .size = sizeof(shaderio::CameraUniforms)},
				{.binding = 6, .type = rhi::ArgumentType::storageTexture, .textureView = req.historyWriteView},
				{.binding = 7, .type = rhi::ArgumentType::sampledTexture, .textureView = req.velocityView},
				{.binding = 8, .type = rhi::ArgumentType::sampledTexture, .textureView = req.prevNormalView,
				 .accessIntent = rhi::ArgumentAccessIntent::readWrite},
				{.binding = 9, .type = rhi::ArgumentType::sampledTexture, .textureView = req.gbuffer0View},
			}};
			const rhi::ArgumentTableHandle table =
				(m_temporalPoolCursor < kTemporalPoolPerFrame)
					? m_temporalTables[frameSlot][m_temporalPoolCursor++]
					: rhi::ArgumentTableHandle{};
			if (!table.isNull())
			{
				renderDevice.getRHIDevice().updateArgumentTable(table, writes);
				const float signalMode =
					(req.kind == SignalKind::SpecularReflection) ? 1.0f : 0.0f;
				const shaderio::GPUDrivenAOPushConstants push{
					.params0 = glm::vec4(static_cast<float>(req.extent.width),
					                     static_cast<float>(req.extent.height),
					                     static_cast<float>(std::max(1u, req.maxHistoryFrames)),
					                     signalMode),
					.params1 = glm::vec4(req.varianceClampSigma, 0.0f, 0.0f, 0.0f),
				};
				rhi::ComputeEncoder* enc = context.commandBuffer->beginComputePass();
				enc->setPipeline(m_temporalPipeline);
				enc->setArgumentTable(0, table);
				enc->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{&push, 1}));
				enc->dispatch(rhi::DispatchDesc{gx, gy, 1u});
				context.commandBuffer->endEncoding();
				context.commandBuffer->barrier(rhi::StageFlags::compute, rhi::StageFlags::compute,
				                               rhi::HazardFlags::textureWrites);
				spatialSource = req.historyWriteView;
				spatialSourceImage = req.historyWriteImage;
			}
		}

		// Stage 2: Multi-iteration A-Trous spatial filter (or bypass blit).
		if (req.spatialEnabled && !m_spatialPipeline.isNull() && !m_spatialLayout.isNull()
			&& !m_scratchViews[0].isNull() && !m_scratchViews[1].isNull())
		{
			const uint32_t iterations = std::clamp(req.spatialIterations, 1u, 5u);
			rhi::TextureViewHandle source = spatialSource;
			for (uint32_t i = 0; i < iterations; ++i)
			{
				const bool last = (i == iterations - 1u);
				const rhi::TextureViewHandle dest = last ? req.resolvedView : m_scratchViews[i % 2u];
				const std::array<rhi::ArgumentWrite, 5> writes{{
					{.binding = 0, .type = rhi::ArgumentType::sampledTexture, .textureView = source,
					 .accessIntent = rhi::ArgumentAccessIntent::readWrite},
					{.binding = 1, .type = rhi::ArgumentType::sampledTexture, .textureView = req.depthView},
					{.binding = 2, .type = rhi::ArgumentType::sampledTexture, .textureView = req.gbuffer1View},
					{.binding = 3, .type = rhi::ArgumentType::storageTexture, .textureView = dest},
					{.binding = 4, .type = rhi::ArgumentType::sampledTexture, .textureView = req.gbuffer0View},
				}};
				const rhi::ArgumentTableHandle table =
					(m_spatialPoolCursor < kSpatialPoolPerFrame)
						? m_spatialTables[frameSlot][m_spatialPoolCursor++]
						: rhi::ArgumentTableHandle{};
				if (table.isNull())
				{
					break;
				}
				renderDevice.getRHIDevice().updateArgumentTable(table, writes);
				const shaderio::GPUDrivenAOPushConstants push{
					.params0 = glm::vec4(static_cast<float>(req.extent.width),
					                     static_cast<float>(req.extent.height),
					                     static_cast<float>(1u << i),
					                     0.0f),
					.params1 = glm::vec4(req.depthEdgeScale, req.normalEdgePower,
					                     req.luminanceEdgeScale, req.roughnessEdgeWeight),
				};
				rhi::ComputeEncoder* enc = context.commandBuffer->beginComputePass();
				enc->setPipeline(m_spatialPipeline);
				enc->setArgumentTable(0, table);
				enc->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{&push, 1}));
				enc->dispatch(rhi::DispatchDesc{gx, gy, 1u});
				context.commandBuffer->endEncoding();
				context.commandBuffer->barrier(rhi::StageFlags::compute, rhi::StageFlags::compute,
				                               rhi::HazardFlags::textureWrites);
				source = dest;
			}
		}
		else if (!spatialSourceImage.isNull() && !req.resolvedImage.isNull())
		{
			rhi::ComputeEncoder* enc = context.commandBuffer->beginComputePass();
			rhi::TextureBlitDesc blit{};
			blit.srcTexture = spatialSourceImage;
			blit.dstTexture = req.resolvedImage;
			blit.aspect = rhi::TextureAspect::color;
			blit.srcOffsets[1] = {static_cast<int32_t>(req.extent.width),
			                      static_cast<int32_t>(req.extent.height), 1};
			blit.dstOffsets[1] = {static_cast<int32_t>(req.extent.width),
			                      static_cast<int32_t>(req.extent.height), 1};
			enc->blitTexture(blit);
			context.commandBuffer->endEncoding();
			context.commandBuffer->barrier(rhi::StageFlags::compute, rhi::StageFlags::compute,
			                               rhi::HazardFlags::textureWrites);
		}
	}
} // namespace demo
