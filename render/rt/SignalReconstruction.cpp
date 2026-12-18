#include "SignalReconstruction.h"

#include <cstdio>
#include <cstdlib>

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
					.alignment = alignof(shaderio::SignalReconPushConstants),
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

		// Private Metal textures carry undefined bytes unless cleared, and an uninitialized
		// fp16 pattern (0xFFFF) reads back as NaN. A single NaN entering a temporal history
		// poisons the signal for every later frame, so every target starts explicitly black.
		void clearTargetToBlack(
			const std::function<void(std::function<void(rhi::CommandBuffer&)>)>& executeUpload,
			rhi::TextureHandle image, rhi::TextureAspect aspect)
		{
			if (executeUpload == nullptr || image.isNull())
			{
				return;
			}
			executeUpload([image, aspect](rhi::CommandBuffer& cmdBuffer)
			{
				const rhi::TextureSubresourceRange range{
					.aspect = aspect,
					.baseMipLevel = 0,
					.levelCount = 1,
					.baseArrayLayer = 0,
					.layerCount = 1,
				};
				const rhi::TextureBarrier barrier{
					.texture = image,
					.before = rhi::ResourceState::Undefined,
					.after = rhi::ResourceState::General,
					.range = range,
				};
				cmdBuffer.resourceBarrier(std::span{&barrier, 1}, {});
				cmdBuffer.clearColorTexture(
					image, range, rhi::ClearColorValue{0.0f, 0.0f, 0.0f, 0.0f});
				const rhi::TextureBarrier wawBarrier{
					.texture = image,
					.before = rhi::ResourceState::General,
					.after = rhi::ResourceState::General,
					.range = range,
				};
				cmdBuffer.resourceBarrier(std::span{&wawBarrier, 1}, {});
			});
		}

		void createRGBA16Target(rhi::Device& device, rhi::Extent2D extent, const char* name,
		                        rhi::TextureHandle& outImage, rhi::TextureViewHandle& outView)
		{
			outImage = device.createTexture(rhi::TextureDesc{
				.dimension = rhi::TextureDimension::e2D,
				.format = rhi::TextureFormat::rgba16Sfloat,
				.usage = rhi::TextureUsageFlags::storage | rhi::TextureUsageFlags::sampled
					| rhi::TextureUsageFlags::transferSrc | rhi::TextureUsageFlags::transferDst,
				.extent = {extent.width, extent.height, 1u},
				.mipLevels = 1u,
				.arrayLayers = 1u,
				.debugName = name,
			});
			if (!outImage.isNull())
			{
				outView = device.createTextureView(rhi::TextureViewCreateDesc{
					.image = outImage,
					.format = rhi::TextureFormat::rgba16Sfloat,
					.viewType = rhi::ImageViewType::e2D,
					.aspect = rhi::TextureAspect::color,
					.levelCount = 1u,
					.layerCount = 1u,
					.debugName = name,
				});
			}
		}
	} // namespace

	bool SignalReconstruction::initialize(RenderDevice& renderDevice)
	{
		shutdown(renderDevice);

		const std::array<ArgumentLayoutEntry, 12> temporalEntries{{
			{0,  rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{1,  rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{2,  rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{3,  rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{4,  rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{5,  rhi::ShaderStage::compute, rhi::BindlessResourceType::uniformBuffer, 1},
			{6,  rhi::ShaderStage::compute, rhi::BindlessResourceType::storageTexture, 1},
			{7,  rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{8,  rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{9,  rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{10, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{11, rhi::ShaderStage::compute, rhi::BindlessResourceType::storageTexture, 1},
		}};
		m_temporalLayout = createOwnedLayout(renderDevice.getRHIDevice(), ArgumentLayoutDesc{
			.entries = temporalEntries.data(),
			.entryCount = static_cast<uint32_t>(temporalEntries.size()),
		});

		const std::array<ArgumentLayoutEntry, 7> spatialEntries{{
			{0, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{1, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{2, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{3, rhi::ShaderStage::compute, rhi::BindlessResourceType::storageTexture, 1},
			{4, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{5, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{6, rhi::ShaderStage::compute, rhi::BindlessResourceType::uniformBuffer, 1},
		}};
		m_spatialLayout = createOwnedLayout(renderDevice.getRHIDevice(), ArgumentLayoutDesc{
			.entries = spatialEntries.data(),
			.entryCount = static_cast<uint32_t>(spatialEntries.size()),
		});

		for (uint32_t f = 0; f < kFrameSlots; ++f)
		{
			for (uint32_t i = 0; i < kTemporalPoolPerFrame; ++i)
			{
				m_temporalTables[f][i] = createOwnedTable(renderDevice.getRHIDevice(),
					m_temporalLayout, "signal-recon-temporal");
			}
			for (uint32_t i = 0; i < kSpatialPoolPerFrame; ++i)
			{
				m_spatialTables[f][i] = createOwnedTable(renderDevice.getRHIDevice(),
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
			sizeof(shaderio::SignalReconPushConstants), 0x6306u,
			"signal-recon-temporal", m_temporalShaderLib, m_temporalPipeline);
		createComputeShaderPipeline(
			renderDevice, rtgi_spatial_slang,
			"kernelRTGISpatial", m_spatialLayout,
			sizeof(shaderio::SignalReconPushConstants), 0x6307u,
			"signal-recon-spatial", m_spatialShaderLib, m_spatialPipeline);
#endif
		return isReady();
	}

	void SignalReconstruction::ensureAuxPair(
		RenderDevice& renderDevice, SignalKind kind, rhi::Extent2D extent,
		const std::function<void(std::function<void(rhi::CommandBuffer&)>)>& executeUpload)
	{
		const uint32_t idx = static_cast<uint32_t>(kind);
		if (idx >= kSignalCount || extent.width == 0u || extent.height == 0u)
			return;
		AuxHistoryPair& pair = m_auxHistories[idx];
		if (pair.extent.width == extent.width && pair.extent.height == extent.height
			&& !pair.images[0].isNull())
		{
			return;
		}
		rhi::Device& device = renderDevice.getRHIDevice();
		for (uint32_t i = 0; i < 2u; ++i)
		{
			if (!pair.views[i].isNull()) device.destroyTextureView(pair.views[i]);
			if (!pair.images[i].isNull()) device.destroyTexture(pair.images[i]);
			pair.views[i] = {};
			pair.images[i] = {};
			createRGBA16Target(device, extent, i == 0u ? "SignalReconAux0" : "SignalReconAux1",
			                   pair.images[i], pair.views[i]);
			clearTargetToBlack(executeUpload, pair.images[i], rhi::TextureAspect::color);
		}
		pair.extent = extent;
	}

	void SignalReconstruction::ensureScratchExtent(
		RenderDevice& renderDevice, rhi::Extent2D fullExtent, rhi::Extent2D rtgiExtent,
		const std::function<void(std::function<void(rhi::CommandBuffer&)>)>& executeUpload)
	{
		if (fullExtent.width == 0u || fullExtent.height == 0u)
		{
			return;
		}
		const rhi::Extent2D traceExt = (rtgiExtent.width > 0u && rtgiExtent.height > 0u) ? rtgiExtent : fullExtent;
		if (m_scratchExtent.width != fullExtent.width || m_scratchExtent.height != fullExtent.height
			|| m_scratchImages[0].isNull())
		{
			rhi::Device& device = renderDevice.getRHIDevice();
			for (uint32_t i = 0; i < 2u; ++i)
			{
				if (!m_scratchViews[i].isNull()) device.destroyTextureView(m_scratchViews[i]);
				if (!m_scratchImages[i].isNull()) device.destroyTexture(m_scratchImages[i]);
				m_scratchViews[i] = {};
				m_scratchImages[i] = {};
				createRGBA16Target(device, fullExtent, i == 0u ? "SignalReconScratch0" : "SignalReconScratch1",
				                   m_scratchImages[i], m_scratchViews[i]);
				clearTargetToBlack(executeUpload, m_scratchImages[i], rhi::TextureAspect::color);
			}
			m_scratchExtent = fullExtent;
		}
		ensureAuxPair(renderDevice, SignalKind::DiffuseGI, traceExt, executeUpload);
		ensureAuxPair(renderDevice, SignalKind::SpecularReflection, traceExt, executeUpload);
		ensureAuxPair(renderDevice, SignalKind::DirectDiffuse, fullExtent, executeUpload);
		ensureAuxPair(renderDevice, SignalKind::DirectSpecular, fullExtent, executeUpload);
		ensureAuxPair(renderDevice, SignalKind::AmbientOcclusion, fullExtent, executeUpload);
	}

	void SignalReconstruction::destroyScratchAndAux(RenderDevice& renderDevice)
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
		for (uint32_t k = 0; k < kSignalCount; ++k)
		{
			for (uint32_t i = 0; i < 2u; ++i)
			{
				if (!m_auxHistories[k].views[i].isNull()) device.destroyTextureView(m_auxHistories[k].views[i]);
				if (!m_auxHistories[k].images[i].isNull()) device.destroyTexture(m_auxHistories[k].images[i]);
				m_auxHistories[k].views[i] = {};
				m_auxHistories[k].images[i] = {};
			}
			m_auxHistories[k].extent = {};
		}
	}

	void SignalReconstruction::shutdown(RenderDevice& renderDevice)
	{
		destroyScratchAndAux(renderDevice);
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
				if (!m_temporalTables[f][i].isNull()) renderDevice.getRHIDevice().destroyArgumentTable(m_temporalTables[f][i]);
				m_temporalTables[f][i] = {};
			}
			for (uint32_t i = 0; i < kSpatialPoolPerFrame; ++i)
			{
				if (!m_spatialTables[f][i].isNull()) renderDevice.getRHIDevice().destroyArgumentTable(m_spatialTables[f][i]);
				m_spatialTables[f][i] = {};
			}
		}
		if (!m_temporalLayout.isNull()) renderDevice.getRHIDevice().destroyArgumentLayout(m_temporalLayout);
		if (!m_spatialLayout.isNull()) renderDevice.getRHIDevice().destroyArgumentLayout(m_spatialLayout);
		m_temporalLayout = {};
		m_spatialLayout = {};
	}

	bool SignalReconstruction::execute(RenderDevice& renderDevice, const PassContext& context,
	                                   const DenoiseRequest& req) const
	{
		const uint32_t kindIdx = static_cast<uint32_t>(req.kind);
		if (context.commandBuffer == nullptr || kindIdx >= kSignalCount
			|| req.extent.width == 0u || req.extent.height == 0u
			|| req.rawView.isNull() || req.resolvedView.isNull()
			|| req.depthView.isNull() || req.gbuffer0View.isNull() || req.gbuffer1View.isNull())
		{
			return false;
		}
		bool historyWritten = false;
		const uint32_t gx = (req.extent.width + 7u) / 8u;
		const uint32_t gy = (req.extent.height + 7u) / 8u;
		if (m_lastPoolFrameNumber != context.frameNumber)
		{
			m_lastPoolFrameNumber = context.frameNumber;
			m_temporalPoolCursor = 0u;
			m_spatialPoolCursor = 0u;
		}
		const uint32_t frameSlot = context.frameIndex % kFrameSlots;
		const uint32_t readIdx = req.historyReadIndex & 1u;
		const uint32_t writeIdx = req.historyWriteIndex & 1u;
		const rhi::TextureViewHandle auxReadView = m_auxHistories[kindIdx].views[readIdx];
		const rhi::TextureViewHandle auxWriteView = m_auxHistories[kindIdx].views[writeIdx];

		// Stage 1: ReBLUR Fast/Slow Dual-History Temporal Accumulation + Moment/HitDist tracking.
		rhi::TextureViewHandle spatialSource = req.rawView;
		rhi::TextureHandle spatialSourceImage = req.rawImage;
		if (req.temporalEnabled && !m_temporalPipeline.isNull() && !m_temporalLayout.isNull()
			&& !req.historyReadView.isNull() && !req.historyWriteView.isNull()
			&& !auxReadView.isNull() && !auxWriteView.isNull()
			&& !req.velocityView.isNull() && !req.prevDepthView.isNull()
			&& !req.prevNormalView.isNull() && !req.cameraBuffer.isNull())
		{
			const std::array<rhi::ArgumentWrite, 12> writes{{
				{.binding = 0,  .type = rhi::ArgumentType::sampledTexture, .textureView = req.rawView,
				 .accessIntent = rhi::ArgumentAccessIntent::readWrite},
				{.binding = 1,  .type = rhi::ArgumentType::sampledTexture, .textureView = req.historyReadView,
				 .accessIntent = rhi::ArgumentAccessIntent::readWrite},
				{.binding = 2,  .type = rhi::ArgumentType::sampledTexture, .textureView = req.depthView},
				{.binding = 3,  .type = rhi::ArgumentType::sampledTexture, .textureView = req.gbuffer1View},
				{.binding = 4,  .type = rhi::ArgumentType::sampledTexture, .textureView = req.prevDepthView,
				 .accessIntent = rhi::ArgumentAccessIntent::readWrite},
				{.binding = 5,  .type = rhi::ArgumentType::uniformBuffer, .buffer = req.cameraBuffer,
				 .offset = req.cameraOffset, .size = sizeof(shaderio::CameraUniforms)},
				{.binding = 6,  .type = rhi::ArgumentType::storageTexture, .textureView = req.historyWriteView},
				{.binding = 7,  .type = rhi::ArgumentType::sampledTexture, .textureView = req.velocityView},
				{.binding = 8,  .type = rhi::ArgumentType::sampledTexture, .textureView = req.prevNormalView,
				 .accessIntent = rhi::ArgumentAccessIntent::readWrite},
				{.binding = 9,  .type = rhi::ArgumentType::sampledTexture, .textureView = req.gbuffer0View},
				{.binding = 10, .type = rhi::ArgumentType::sampledTexture, .textureView = auxReadView,
				 .accessIntent = rhi::ArgumentAccessIntent::readWrite},
				{.binding = 11, .type = rhi::ArgumentType::storageTexture, .textureView = auxWriteView},
			}};
			const rhi::ArgumentTableHandle table =
				(m_temporalPoolCursor < kTemporalPoolPerFrame)
					? m_temporalTables[frameSlot][m_temporalPoolCursor++]
					: rhi::ArgumentTableHandle{};
			if (!table.isNull())
			{
				renderDevice.getRHIDevice().updateArgumentTable(table, writes);
				const shaderio::SignalReconPushConstants push{
					.params0 = glm::vec4(static_cast<float>(req.extent.width),
					                     static_cast<float>(req.extent.height),
					                     static_cast<float>(std::max(1u, req.maxHistoryFrames)),
					                     static_cast<float>(kindIdx)),
					.params1 = glm::vec4(req.varianceClampSigma,
					                     req.antiLagStrength,
					                     static_cast<float>(std::max(1u, req.fastHistoryMaxFrames)),
					                     req.rawHasHitDistance ? 1.0f : 0.0f),
					.params2 = glm::vec4(req.sunTanAngularRadius, 0.0f,
					                     std::clamp(req.depthTolerance, 0.01f, 0.15f),
					                     req.resetHistory ? 1.0f : 0.0f),
				};
				rhi::ComputeEncoder* enc = context.commandBuffer->beginComputePass();
				enc->setPipeline(m_temporalPipeline);
				enc->setArgumentTable(0, table);
				enc->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{&push, 1}));
				enc->dispatch(rhi::DispatchDesc{gx, gy, 1u});
				context.commandBuffer->endEncoding();
				context.commandBuffer->barrier(rhi::StageFlags::compute, rhi::StageFlags::compute,
				                               rhi::HazardFlags::textureWrites);
				historyWritten = true;
				spatialSource = req.historyWriteView;
				spatialSourceImage = req.historyWriteImage;
				static const bool traceHistory = std::getenv("MGIP_RTGI_HISTORY_TRACE") != nullptr;
				if (traceHistory)
				{
					std::fprintf(stderr, "[SignalHistory] frame=%llu marker=%s kind=%u extent=%ux%u reset_push=%u read=%u write=%u\n",
						static_cast<unsigned long long>(context.frameNumber),
						context.params ? context.params->automationDebugMarker.c_str() : "",
						kindIdx, req.extent.width, req.extent.height, req.resetHistory ? 1u : 0u, readIdx, writeIdx);
				}
			}
		}

		// Stage 2: Variance-Guided, Tangent-Plane, Hit-Dist/Penumbra-Adaptive A-Trous.
		if (req.spatialEnabled && !m_spatialPipeline.isNull() && !m_spatialLayout.isNull()
			&& !m_scratchViews[0].isNull() && !m_scratchViews[1].isNull()
			&& !auxWriteView.isNull() && !req.cameraBuffer.isNull())
		{
			const uint32_t iterations = std::clamp(req.spatialIterations, 1u, 5u);
			rhi::TextureViewHandle source = spatialSource;
			for (uint32_t i = 0; i < iterations; ++i)
			{
				const bool last = (i == iterations - 1u);
				const rhi::TextureViewHandle dest = last ? req.resolvedView : m_scratchViews[i % 2u];
				const std::array<rhi::ArgumentWrite, 7> writes{{
					{.binding = 0, .type = rhi::ArgumentType::sampledTexture, .textureView = source,
					 .accessIntent = rhi::ArgumentAccessIntent::readWrite},
					{.binding = 1, .type = rhi::ArgumentType::sampledTexture, .textureView = req.depthView},
					{.binding = 2, .type = rhi::ArgumentType::sampledTexture, .textureView = req.gbuffer1View},
					{.binding = 3, .type = rhi::ArgumentType::storageTexture, .textureView = dest},
					{.binding = 4, .type = rhi::ArgumentType::sampledTexture, .textureView = req.gbuffer0View},
					{.binding = 5, .type = rhi::ArgumentType::sampledTexture, .textureView = auxWriteView,
					 .accessIntent = rhi::ArgumentAccessIntent::readWrite},
					{.binding = 6, .type = rhi::ArgumentType::uniformBuffer, .buffer = req.cameraBuffer,
					 .offset = req.cameraOffset, .size = sizeof(shaderio::CameraUniforms)},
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
				const shaderio::SignalReconPushConstants push{
					.params0 = glm::vec4(static_cast<float>(req.extent.width),
					                     static_cast<float>(req.extent.height),
					                     static_cast<float>(1u << i),
					                     static_cast<float>(kindIdx)),
					.params1 = glm::vec4(req.planeDistScale, req.normalEdgePower,
					                     req.variancePhiL, req.roughnessEdgeWeight),
					.params2 = glm::vec4(req.hitDistAdaptiveStrength, req.sunTanAngularRadius,
					                     std::clamp(req.depthTolerance, 0.01f, 0.15f), 0.0f),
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
		return historyWritten;
	}
} // namespace demo
