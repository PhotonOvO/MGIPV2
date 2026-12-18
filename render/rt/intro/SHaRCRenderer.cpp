#include "SHaRCRenderer.h"

#include <cstdlib>

#include "../../ArgumentTables.h"
#include "../../EmbeddedShaderLibrary.h"
#include "../../Pass.h"
#include "../../RenderDevice.h"
#include "../../TransientAllocator.h"
#include "../AccelerationStructureManager.h"
#include "../../scene/GPUGeometryMaterialDB.h"
#include "../../../rhi/RHICommandBuffer.h"
#include "../../../rhi/RHIDevice.h"
#include "../../../rhi/RHIEncoder.h"
#include "../../../rhi/RHIPipeline.h"
#include "../../../common/logger.h"

#ifdef USE_SLANG
#include "_autogen/intro_sharc_resolve.slang.h"
#endif
#if defined(DEMO_HAS_INTRO_SHARC_KERNEL) && DEMO_HAS_INTRO_SHARC_KERNEL
#include "_autogen/intro_sharc_update.metallib.h"
#endif

#include <algorithm>
#include <array>
#include <cstring>
#include <glm/glm.hpp>
#include <span>
#include <vector>

namespace demo
{
	namespace
	{
		struct alignas(16) SharcParamsCBV
		{
			float inverseViewProjection[16]{};
			float cameraPosAndScale[4]{};
			float sunDirAndIntensity[4]{};
			float sunColorAndTexCount[4]{};
			float extentAndParams[4]{};
			float cacheParams[4]{};
			// T008/FR-003: point/spot light counts so the training pass runs the same local-light NEE
			// estimator as the reference tracer. MUST match SharcParams in intro_sharc_common.slang.
			float localLightCounts[4]{};
		};
		static_assert(sizeof(SharcParamsCBV) == 160u);

		struct alignas(16) SharcResolvePush
		{
			float params0[4]{};
		};
		static_assert(sizeof(SharcResolvePush) == 16u);
	} // namespace

	bool SHaRCRenderer::init(RenderDevice& renderDevice, rhi::BufferHandle telemetryBuffer)
	{
		if (m_ready)
		{
			return true;
		}
#if defined(USE_SLANG) && defined(DEMO_HAS_INTRO_SHARC_KERNEL) && DEMO_HAS_INTRO_SHARC_KERNEL
		if (!renderDevice.hasRHIDevice() || telemetryBuffer.isNull())
		{
			return false;
		}
		m_telemetryBuffer = telemetryBuffer;
		rhi::Device& device = renderDevice.getRHIDevice();

		const uint64_t cap = m_state.capacity;
		m_hashEntriesBuffer = device.createBuffer(rhi::BufferDesc{
			.size = cap * sizeof(uint32_t),
			.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::transferDst,
			.memoryUsage = rhi::MemoryUsage::gpuOnly,
			.debugName = "SHaRC.HashEntries",
		});
		m_accumulationBuffer = device.createBuffer(rhi::BufferDesc{
			.size = cap * sizeof(uint32_t) * 4u,
			.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::transferDst,
			.memoryUsage = rhi::MemoryUsage::gpuOnly,
			.debugName = "SHaRC.Accumulation",
		});
		m_resolvedBuffer = device.createBuffer(rhi::BufferDesc{
			.size = cap * sizeof(float) * 4u,
			.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::transferDst,
			.memoryUsage = rhi::MemoryUsage::gpuOnly,
			.debugName = "SHaRC.Resolved",
		});
		m_statsBuffer = device.createBuffer(rhi::BufferDesc{
			.size = sizeof(uint32_t) * 4u,
			.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::transferDst
				| rhi::BufferUsageFlags::transferSrc,
			.memoryUsage = rhi::MemoryUsage::gpuOnly,
			.debugName = "SHaRC.Stats",
		});
		if (m_hashEntriesBuffer.isNull() || m_accumulationBuffer.isNull()
		    || m_resolvedBuffer.isNull() || m_statsBuffer.isNull())
		{
			shutdown(renderDevice);
			return false;
		}

		// Update pipeline (MSC 4-table RT kernel: SRV 528, UAV 4, SMP 2, CBV b0)
		const std::array<rhi::ArgumentBinding, 13> srvBindings{{
			{0,  rhi::ArgumentType::accelerationStructure, rhi::ShaderStage::compute, 1},
			{1,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
			{2,  rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute, 1},
			{3,  rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute, 1},
			{4,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
			{5,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
			{6,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
			{7,  rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute, 1},
			{8,  rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute, 1},
			// t9/t10 = point/spot lights sampled by the local-light NEE term (T008/FR-003).
			{9,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
			{10, rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
			// t11 = emissive instances for area-light NEE during training (P0-2).
			{11, rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
			{16, rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute,
			 GPUGeometryMaterialDB::kMaxBindlessMaterialTextures, true},
		}};
		const std::array<rhi::ArgumentBinding, 4> uavBindings{{
			{0, rhi::ArgumentType::storageBuffer, rhi::ShaderStage::compute, 1},
			{1, rhi::ArgumentType::storageBuffer, rhi::ShaderStage::compute, 1},
			{2, rhi::ArgumentType::storageBuffer, rhi::ShaderStage::compute, 1},
			// u3 = T035 telemetry (eviction counter).
			{3, rhi::ArgumentType::storageBuffer, rhi::ShaderStage::compute, 1},
		}};
		const std::array<rhi::ArgumentBinding, 1> smpBindings{{
			{0, rhi::ArgumentType::sampler, rhi::ShaderStage::compute, 1},
		}};

		m_updateSrvLayout = device.createArgumentLayout({.bindings = srvBindings, .debugName = "SHaRC.Update.SRV"});
		m_updateUavLayout = device.createArgumentLayout({.bindings = uavBindings, .debugName = "SHaRC.Update.UAV"});
		m_updateSmpLayout = device.createArgumentLayout({.bindings = smpBindings, .debugName = "SHaRC.Update.SMP"});
		if (m_updateSrvLayout.isNull() || m_updateUavLayout.isNull() || m_updateSmpLayout.isNull())
		{
			shutdown(renderDevice);
			return false;
		}

		for (uint32_t i = 0u; i < kFrameSlots; ++i)
		{
			m_updateSrvTables[i] = createOwnedTable(renderDevice.getRHIDevice(), m_updateSrvLayout, "sharc-upd-srv");
			m_updateUavTables[i] = createOwnedTable(renderDevice.getRHIDevice(), m_updateUavLayout, "sharc-upd-uav");
			m_updateSmpTables[i] = createOwnedTable(renderDevice.getRHIDevice(), m_updateSmpLayout, "sharc-upd-smp");
			if (m_updateSrvTables[i].isNull() || m_updateUavTables[i].isNull()
			    || m_updateSmpTables[i].isNull())
			{
				shutdown(renderDevice);
				return false;
			}
			const std::array<rhi::ArgumentWrite, 4> uavWrites{{
				{.binding = 0, .type = rhi::ArgumentType::storageBuffer, .buffer = m_hashEntriesBuffer},
				{.binding = 1, .type = rhi::ArgumentType::storageBuffer, .buffer = m_accumulationBuffer},
				{.binding = 2, .type = rhi::ArgumentType::storageBuffer, .buffer = m_resolvedBuffer},
				{.binding = 3, .type = rhi::ArgumentType::storageBuffer, .buffer = m_telemetryBuffer},
			}};
			device.updateArgumentTable(m_updateUavTables[i], uavWrites);
		}

		const std::array<rhi::ArgumentLayoutHandle, 3> updateLayouts{
			m_updateSrvLayout, m_updateUavLayout, m_updateSmpLayout};
		const std::array<rhi::RootBindingDesc, 1> updateRoots{{
			rhi::RootBindingDesc{
				.slot = kPrimaryRootConstantsSlot,
				.kind = rhi::RootBindingKind::constants,
				.visibility = rhi::ShaderStage::compute,
				.size = sizeof(SharcParamsCBV),
				.alignment = 4u,
			},
		}};
		const rhi::PipelineBindingSchemaStorage updateSchema{updateLayouts, updateRoots};
		m_updateShaderLib = device.createShaderLibrary(rhi::ShaderLibraryDesc{
			.format = rhi::ShaderIRFormat::metalLibrary,
			.data = std::as_bytes(std::span{intro_sharc_update_metallib,
			                                std::size(intro_sharc_update_metallib)}),
			.debugName = "SHaRC.Update.Lib",
		});
		if (m_updateShaderLib.isNull())
		{
			shutdown(renderDevice);
			return false;
		}
		m_updatePipeline = device.createComputePipeline(rhi::ComputePipelineDesc{
			.shaderStage = {.stage = rhi::ShaderStage::compute,
			                .library = m_updateShaderLib,
			                .entryPoint = "CS_SharcUpdate"},
			.bindingSchema = updateSchema.view(),
			.threadgroupSize = {8u, 8u, 1u},
			.specializationVariant = 0x7025u,
			.bindingABI = rhi::ComputeBindingABI::mscRootSignature,
		});
		if (m_updatePipeline.isNull())
		{
			shutdown(renderDevice);
			return false;
		}

		// Resolve pipeline (portable Slang compute shader)
		const std::array<rhi::ArgumentBinding, 5> resolveBindings{{
			{0, rhi::ArgumentType::storageBuffer, rhi::ShaderStage::compute, 1},
			{1, rhi::ArgumentType::storageBuffer, rhi::ShaderStage::compute, 1},
			{2, rhi::ArgumentType::storageBuffer, rhi::ShaderStage::compute, 1},
			{3, rhi::ArgumentType::storageBuffer, rhi::ShaderStage::compute, 1},
			{4, rhi::ArgumentType::storageBuffer, rhi::ShaderStage::compute, 1},
		}};
		m_resolveLayout = device.createArgumentLayout({.bindings = resolveBindings, .debugName = "SHaRC.Resolve.Layout"});
		if (m_resolveLayout.isNull())
		{
			shutdown(renderDevice);
			return false;
		}
		m_resolveTable = createOwnedTable(renderDevice.getRHIDevice(), m_resolveLayout, "sharc-resolve");
		if (m_resolveTable.isNull())
		{
			shutdown(renderDevice);
			return false;
		}
		// The telemetry block is bound at pipeline creation time; a null handle would leave the
		// table invalid, so the cache refuses to initialize until telemetry exists (the renderer
		// creates both at the same frame boundary).
		const std::array<rhi::ArgumentWrite, 5> resolveWrites{{
			{.binding = 0, .type = rhi::ArgumentType::storageBuffer, .buffer = m_hashEntriesBuffer},
			{.binding = 1, .type = rhi::ArgumentType::storageBuffer, .buffer = m_accumulationBuffer},
			{.binding = 2, .type = rhi::ArgumentType::storageBuffer, .buffer = m_resolvedBuffer},
			{.binding = 3, .type = rhi::ArgumentType::storageBuffer, .buffer = m_statsBuffer},
			{.binding = 4, .type = rhi::ArgumentType::storageBuffer, .buffer = m_telemetryBuffer},
		}};
		device.updateArgumentTable(m_resolveTable, resolveWrites);

		const std::array<rhi::ArgumentLayoutHandle, 1> resolveLayouts{{m_resolveLayout}};
		const std::array<rhi::RootBindingDesc, 1> resolveRoots{{
			rhi::RootBindingDesc{
				.slot = kPrimaryRootConstantsSlot,
				.kind = rhi::RootBindingKind::constants,
				.visibility = rhi::ShaderStage::compute,
				.size = sizeof(SharcResolvePush),
				.alignment = 4u,
			},
		}};
		const rhi::PipelineBindingSchemaStorage resolveSchema{resolveLayouts, resolveRoots};
		const rhi::ShaderLibraryHandle resolveLib = loadEmbeddedSpirvLibrary(
			device, intro_sharc_resolve_slang, "CS_SharcResolve");
		if (resolveLib.isNull())
		{
			shutdown(renderDevice);
			return false;
		}
		m_resolvePipeline = device.createComputePipeline(rhi::ComputePipelineDesc{
			.shaderStage = {.stage = rhi::ShaderStage::compute,
			                .library = resolveLib,
			                .entryPoint = "CS_SharcResolve"},
			.bindingSchema = resolveSchema.view(),
			.threadgroupSize = {256u, 1u, 1u},
			.specializationVariant = 0x7026u,
		});
		device.destroyShaderLibrary(resolveLib);
		if (m_resolvePipeline.isNull())
		{
			shutdown(renderDevice);
			return false;
		}

		m_buffersCleared = false;
		m_state.initialized = true;
		m_ready = true;
		LOGI("[SHaRC] initialized (capacity=%u, downscale=%ux, bounces=%u, accum=%u, stale=%u)",
		     m_state.capacity, m_state.downscaleFactor, m_state.maxBounces,
		     m_state.accumulationFrameNum, m_state.staleFrameNum);
		return true;
#else
		(void)renderDevice;
		(void)telemetryBuffer;
		return false;
#endif
	}

	void SHaRCRenderer::shutdown(RenderDevice& renderDevice)
	{
		m_ready = false;
		m_buffersCleared = false;
		m_state.initialized = false;
		if (!renderDevice.hasRHIDevice())
		{
			m_hashEntriesBuffer = {};
			m_accumulationBuffer = {};
			m_resolvedBuffer = {};
			m_statsBuffer = {};
			m_updatePipeline = {};
			m_updateShaderLib = {};
			m_resolvePipeline = {};
			return;
		}
		rhi::Device& device = renderDevice.getRHIDevice();
		auto destroyBuf = [&](rhi::BufferHandle& h) { if (!h.isNull()) { device.destroyBuffer(h); h = {}; } };
		auto destroyPipe = [&](rhi::PipelineHandle& h) { if (!h.isNull()) { device.destroyPipeline(h); h = {}; } };
		auto destroyLayout = [&](rhi::ArgumentLayoutHandle& h) { if (!h.isNull()) { device.destroyArgumentLayout(h); h = {}; } };
		auto destroyTable = [&](rhi::ArgumentTableHandle& h) { if (!h.isNull()) { renderDevice.getRHIDevice().destroyArgumentTable(h); h = {}; } };

		destroyPipe(m_updatePipeline);
		destroyPipe(m_resolvePipeline);
		if (!m_updateShaderLib.isNull()) { device.destroyShaderLibrary(m_updateShaderLib); m_updateShaderLib = {}; }
		for (auto& t : m_updateSrvTables) destroyTable(t);
		for (auto& t : m_updateUavTables) destroyTable(t);
		for (auto& t : m_updateSmpTables) destroyTable(t);
		destroyTable(m_resolveTable);
		destroyLayout(m_updateSrvLayout);
		destroyLayout(m_updateUavLayout);
		destroyLayout(m_updateSmpLayout);
		destroyLayout(m_resolveLayout);
		destroyBuf(m_hashEntriesBuffer);
		destroyBuf(m_accumulationBuffer);
		destroyBuf(m_resolvedBuffer);
		destroyBuf(m_statsBuffer);
		m_telemetryBuffer = {};
	}

	void SHaRCRenderer::recordUpdate(RenderDevice& renderDevice,
	                                 const PassContext& context,
	                                 const AccelerationStructureManager& asManager,
	                                 const GPUGeometryMaterialDB& geomMatDB,
	                                 const UpdateInputs& inputs)
	{
		if (!m_ready || context.commandBuffer == nullptr || context.transientAllocator == nullptr
		    || !asManager.isValid() || inputs.fullExtent.width == 0u || inputs.fullExtent.height == 0u
		    || inputs.depthView.isNull() || inputs.gbuffer0View.isNull() || inputs.gbuffer1View.isNull()
		    || inputs.environmentView.isNull() || inputs.linearSampler.isNull())
		{
			return;
		}
		const rhi::BufferHandle instances = geomMatDB.getInstanceShadingBuffer();
		const rhi::BufferHandle vertexArena = geomMatDB.getVertexArena();
		const rhi::BufferHandle indexArena = geomMatDB.getIndexArena();
		if (instances.isNull() || vertexArena.isNull() || indexArena.isNull())
		{
			return;
		}

		// Zero-clear all SHaRC GPU buffers on first use so hash/accum/resolved start clean.
		if (!m_buffersCleared)
		{
			rhi::ComputeEncoder* clearEnc = context.commandBuffer->beginComputePass();
			clearEnc->fillBuffer(m_hashEntriesBuffer, 0u, 0u, 0u);
			clearEnc->fillBuffer(m_accumulationBuffer, 0u, 0u, 0u);
			clearEnc->fillBuffer(m_resolvedBuffer, 0u, 0u, 0u);
			clearEnc->fillBuffer(m_statsBuffer, 0u, 0u, 0u);
			context.commandBuffer->endEncoding();
			context.commandBuffer->barrier(rhi::StageFlags::transfer, rhi::StageFlags::compute,
			                               rhi::HazardFlags::bufferWrites);
			m_buffersCleared = true;
		}

		const rhi::BufferHandle materialBuffer = geomMatDB.getMaterialBuffer();
		const auto bindlessTexViews = geomMatDB.getBindlessTextureViews();
		const uint32_t texLimit = (!materialBuffer.isNull() && !bindlessTexViews.empty())
			? static_cast<uint32_t>(std::min<size_t>(
				bindlessTexViews.size(), GPUGeometryMaterialDB::kMaxBindlessMaterialTextures))
			: 0u;

		SharcParamsCBV params{};
		std::memcpy(params.inverseViewProjection, inputs.inverseViewProjection, sizeof(params.inverseViewProjection));
		params.cameraPosAndScale[0] = inputs.cameraPosition[0];
		params.cameraPosAndScale[1] = inputs.cameraPosition[1];
		params.cameraPosAndScale[2] = inputs.cameraPosition[2];
		params.cameraPosAndScale[3] = m_state.sceneScale;
		params.sunDirAndIntensity[0] = inputs.sunToLight[0];
		params.sunDirAndIntensity[1] = inputs.sunToLight[1];
		params.sunDirAndIntensity[2] = inputs.sunToLight[2];
		params.sunDirAndIntensity[3] = inputs.sunIntensity;
		params.sunColorAndTexCount[0] = inputs.sunColor[0];
		params.sunColorAndTexCount[1] = inputs.sunColor[1];
		params.sunColorAndTexCount[2] = inputs.sunColor[2];
		params.sunColorAndTexCount[3] = static_cast<float>(texLimit);
		params.extentAndParams[0] = static_cast<float>(inputs.fullExtent.width);
		params.extentAndParams[1] = static_cast<float>(inputs.fullExtent.height);
		params.extentAndParams[2] = static_cast<float>(m_state.downscaleFactor);
		params.extentAndParams[3] = static_cast<float>(static_cast<uint32_t>(context.frameNumber));
		params.cacheParams[0] = static_cast<float>(m_state.maxBounces);
		params.cacheParams[1] = static_cast<float>(m_state.accumulationFrameNum);
		params.cacheParams[2] = static_cast<float>(m_state.staleFrameNum);
		params.cacheParams[3] = inputs.environmentIntensity;
		params.localLightCounts[0] = static_cast<float>(inputs.pointLightCount);
		params.localLightCounts[1] = static_cast<float>(inputs.spotLightCount);
		params.localLightCounts[2] = static_cast<float>(inputs.emissiveLightCount);
		if (std::getenv("MGIP_EMITTER_TRACE") != nullptr)
		{
			static int logged = 0;
			if (logged < 2)
			{
				++logged;
				LOGI("[EmitterTrace] sharc update point=%.0f spot=%.0f emitters=%.0f bufBound=%d",
				     params.localLightCounts[0], params.localLightCounts[1],
				     params.localLightCounts[2], inputs.emissiveLightBuffer.isNull() ? 0 : 1);
			}
		}

		const TransientAllocator::Allocation cbvAlloc =
			context.transientAllocator->allocate(sizeof(SharcParamsCBV), 256u);
		if (cbvAlloc.cpuPtr == nullptr)
		{
			return;
		}
		std::memcpy(cbvAlloc.cpuPtr, &params, sizeof(SharcParamsCBV));
		context.transientAllocator->flushAllocation(cbvAlloc, sizeof(SharcParamsCBV));
		// Upload pass ABI: params are root constants (matching the reference PT kernel); the transient
		// copy exists only so setRootConstants can read a 256-byte-aligned source.
		SharcParamsCBV rootParams{};
		std::memcpy(&rootParams, cbvAlloc.cpuPtr, sizeof(SharcParamsCBV));

		const uint32_t slot = context.frameIndex % kFrameSlots;
		rhi::Device& device = renderDevice.getRHIDevice();

		std::vector<rhi::ArgumentWrite> srvWrites;
		srvWrites.reserve(9u + texLimit);
		srvWrites.push_back({.binding = 0, .type = rhi::ArgumentType::accelerationStructure,
		                     .accelerationStructure = asManager.getTLAS()});
		srvWrites.push_back({.binding = 1, .type = rhi::ArgumentType::storageBuffer, .buffer = instances});
		srvWrites.push_back({.binding = 2, .type = rhi::ArgumentType::sampledTexture, .textureView = inputs.environmentView});
		srvWrites.push_back({.binding = 3, .type = rhi::ArgumentType::sampledTexture, .textureView = inputs.depthView});
		srvWrites.push_back({.binding = 4, .type = rhi::ArgumentType::storageBuffer, .buffer = vertexArena});
		srvWrites.push_back({.binding = 5, .type = rhi::ArgumentType::storageBuffer, .buffer = indexArena});
		if (!materialBuffer.isNull())
		{
			srvWrites.push_back({.binding = 6, .type = rhi::ArgumentType::storageBuffer, .buffer = materialBuffer});
		}
		srvWrites.push_back({.binding = 7, .type = rhi::ArgumentType::sampledTexture, .textureView = inputs.gbuffer0View});
		srvWrites.push_back({.binding = 8, .type = rhi::ArgumentType::sampledTexture, .textureView = inputs.gbuffer1View});
		if (!inputs.pointLightBuffer.isNull())
		{
			srvWrites.push_back({.binding = 9, .type = rhi::ArgumentType::storageBuffer,
			                     .buffer = inputs.pointLightBuffer});
		}
		if (!inputs.spotLightBuffer.isNull())
		{
			srvWrites.push_back({.binding = 10, .type = rhi::ArgumentType::storageBuffer,
			                     .buffer = inputs.spotLightBuffer});
		}
		if (!inputs.emissiveLightBuffer.isNull())
		{
			srvWrites.push_back({.binding = 11, .type = rhi::ArgumentType::storageBuffer,
			                     .buffer = inputs.emissiveLightBuffer});
		}
		for (uint32_t i = 0u; i < texLimit; ++i)
		{
			if (!bindlessTexViews[i].isNull())
			{
				srvWrites.push_back({.binding = 16u, .arrayElement = i,
				                     .type = rhi::ArgumentType::sampledTexture,
				                     .textureView = bindlessTexViews[i]});
			}
		}

		const std::array<rhi::ArgumentWrite, 1> smpWrites{{
			{.binding = 0, .type = rhi::ArgumentType::sampler, .sampler = inputs.linearSampler},
		}};
		device.updateArgumentTable(m_updateSrvTables[slot], srvWrites);
		device.updateArgumentTable(m_updateSmpTables[slot], smpWrites);

		// Stage 1: CS_SharcUpdate (quarter-res deep bounce training)
		context.commandBuffer->beginEvent("SHaRCUpdate");
		asManager.bindResidency(*context.commandBuffer);
		const uint32_t ds = std::max(m_state.downscaleFactor, 1u);
		const uint32_t gridW = (inputs.fullExtent.width + ds - 1u) / ds;
		const uint32_t gridH = (inputs.fullExtent.height + ds - 1u) / ds;
		{
			rhi::ComputeEncoder* enc = context.commandBuffer->beginComputePass();
			enc->setPipeline(m_updatePipeline);
			enc->setArgumentTable(0, m_updateSrvTables[slot]);
			enc->setArgumentTable(1, m_updateUavTables[slot]);
			enc->setArgumentTable(2, m_updateSmpTables[slot]);
			enc->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{&rootParams, 1}));
			enc->dispatch(rhi::DispatchDesc{(gridW + 7u) / 8u, (gridH + 7u) / 8u, 1u});
			context.commandBuffer->endEncoding();
		}
		context.commandBuffer->barrier(rhi::StageFlags::compute, rhi::StageFlags::compute,
		                               rhi::HazardFlags::bufferWrites | rhi::HazardFlags::storageBufferReadWrite);
		context.commandBuffer->endEvent();
	}

	void SHaRCRenderer::recordResolve(RenderDevice& renderDevice, const PassContext& context, bool probeResolve)
	{
		if (!m_ready || context.commandBuffer == nullptr)
		{
			return;
		}
		// Stage 2: CS_SharcResolve (temporal blend + stale eviction + accum clear)
		context.commandBuffer->beginEvent("SHaRCResolve");
		SharcResolvePush resolvePush{};
		resolvePush.params0[0] = static_cast<float>(m_state.capacity);
		resolvePush.params0[1] = static_cast<float>(m_state.accumulationFrameNum);
		resolvePush.params0[2] = static_cast<float>(m_state.staleFrameNum);
		resolvePush.params0[3] = probeResolve ? 1.0f : 0.0f;
		{
			rhi::ComputeEncoder* enc = context.commandBuffer->beginComputePass();
			enc->setPipeline(m_resolvePipeline);
			enc->setArgumentTable(0, m_resolveTable);
			enc->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{&resolvePush, 1}));
			enc->dispatch(rhi::DispatchDesc{(m_state.capacity + 255u) / 256u, 1u, 1u});
			context.commandBuffer->endEncoding();
		}
		context.commandBuffer->barrier(rhi::StageFlags::compute,
		                               rhi::StageFlags::compute | rhi::StageFlags::fragmentShader,
		                               rhi::HazardFlags::bufferWrites | rhi::HazardFlags::storageBufferReadWrite);
		context.commandBuffer->endEvent();
	}
} // namespace demo
