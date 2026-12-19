#include <cstdio>
#include <cstdlib>
#include "RTGITracePass.h"
#include "../rt/RTPipeline.h"
#include "../rt/intro/IntroHybridPipeline.h"

#include "../ArgumentTables.h"
#include "../DDGIConfig.h"
#include "../RenderDevice.h"
#include "../scene/GPUGeometryMaterialDB.h"
#include "../rt/AccelerationStructureManager.h"
#include "../rt/RadianceCache.h"
#include "../rt/RTHybridTelemetry.h"
#include "../rt/RayScheduler.h"
#include "../rt/intro/SHaRCRenderer.h"
#include "../../common/logger.h"
#include "../../shaders/shader_io.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <glm/gtc/type_ptr.hpp>
#include <span>

namespace demo
{
	namespace
	{
		// Matches RTGIParams in shaders/rt_hit_shading.slang (256 bytes, 16B aligned).
		struct alignas(16) RTGIParamsCBV
		{
			float viewProjection[16]{};
			float inverseViewProjection[16]{};
			float cameraPosition[4]{};
			float sunDirection[4]{};
			float sunColor[4]{};
			float extentAndInvExtent[4]{};
			float params0[4]{};
			float params1[4]{};
			float prevViewProjection[16]{};
			float params2[4]{};
			float params3[4]{};
			float params4[4]{};
			// Unified indirect (T027): x/y = diffuse/specular rays per pixel.
			float params5[4]{};
		};
		static_assert(sizeof(RTGIParamsCBV) == 352u);
	} // namespace

	RTGITracePass::RTGITracePass(Bindings bindings)
		: m_bindings(std::move(bindings))
	{
	}

	PassNode::HandleSlice<PassResourceDependency> RTGITracePass::getDependencies() const
	{
		static const std::array<PassResourceDependency, 2> dependencies = {
			PassResourceDependency::texture(kPassGBuffer1Handle, ResourceAccess::read, rhi::StageFlags::compute, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).required(),
			PassResourceDependency::texture(kPassSceneDepthHandle, ResourceAccess::read, rhi::StageFlags::compute, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).required(),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	bool RTGITracePass::shouldRecord(const PassContext& context) const
	{
		return context.commandBuffer && context.params && context.params->frameTargets
			&& context.params->cameraUniforms && m_rtSchedule && m_rtSchedule->contains(RTFeatureId::GlobalIllumination);
	}

	void RTGITracePass::execute(const PassContext& context) const
	{
		const RTGITraceView& view = m_bindings.view;
		if (view.asManager == nullptr || view.config == nullptr
			|| view.geometryMaterialDB == nullptr || view.telemetry == nullptr
			|| view.radianceCache == nullptr || view.rayScheduler == nullptr
			|| view.renderDevice == nullptr
			|| context.commandBuffer == nullptr || context.params == nullptr
			|| context.transientAllocator == nullptr
			|| m_rtSchedule == nullptr
			|| !m_rtSchedule->contains(RTFeatureId::GlobalIllumination))
		{
			return;
		}

		// Furnace mode comes from the schedule, not from a renderer predicate (contract C-F-2).
		const bool furnaceEnabled = m_rtSchedule->furnaceMode != RTFurnaceMode::Off;

		const GPUDrivenFrameTargets* frameTargets = context.params->frameTargets;
		const AccelerationStructureManager& asManager = *view.asManager;
		if (frameTargets == nullptr || context.params->cameraUniforms == nullptr || !asManager.isValid())
		{
			return;
		}
		const rhi::Extent2D extent = frameTargets->surface.sceneDepthExtent;
		if (extent.width == 0u || extent.height == 0u)
		{
			return;
		}

		const rhi::Extent2D traceExtent = view.traceExtent;
		const uint32_t outputWidth = traceExtent.width != 0u ? traceExtent.width : extent.width;
		const uint32_t outputHeight = traceExtent.height != 0u ? traceExtent.height : extent.height;

		const shaderio::CameraUniforms& camera = *context.params->cameraUniforms;
		const glm::mat4 inverseViewProjection = glm::inverse(camera.viewProjection);
		const glm::vec3 sunDirection = glm::normalize(-context.params->lightSettings.direction);
		// One-shot log of the effective sun so the reference renderer's light can be compared
		// numerically instead of assumed. MGIP_SUN_LOG=1.
		static const bool logSun = std::getenv("MGIP_SUN_LOG") != nullptr;
		if (logSun)
		{
			static bool logged = false;
			if (!logged)
			{
				logged = true;
				std::fprintf(stderr,
					"[suncontract] to-light=(%.4f, %.4f, %.4f) from-light.config=(%.4f, %.4f, %.4f) "
					"color=(%.3f, %.3f, %.3f) intensity=%.3f\n",
					sunDirection.x, sunDirection.y, sunDirection.z,
					context.params->lightSettings.direction.x,
					context.params->lightSettings.direction.y,
					context.params->lightSettings.direction.z,
					context.params->lightSettings.color.r,
					context.params->lightSettings.color.g,
					context.params->lightSettings.color.b,
					context.params->lightSettings.shadowDistance);
			}
		}
		const DDGIConfig& rtgiConfig = *view.config;

		rhi::TextureViewHandle envView = view.environmentView;
		rhi::BufferHandle instanceBuffer = view.instanceBuffer;

		RTGIParamsCBV params{};
		std::memcpy(params.viewProjection, glm::value_ptr(camera.viewProjection), sizeof(params.viewProjection));
		std::memcpy(params.inverseViewProjection, glm::value_ptr(inverseViewProjection), sizeof(params.inverseViewProjection));
		params.cameraPosition[0] = camera.cameraPosition.x;
		params.cameraPosition[1] = camera.cameraPosition.y;
		params.cameraPosition[2] = camera.cameraPosition.z;
		params.cameraPosition[3] = 1.0f;
		params.sunDirection[0] = sunDirection.x;
		params.sunDirection[1] = sunDirection.y;
		params.sunDirection[2] = sunDirection.z;
		params.sunDirection[3] = 1.0f;
		params.sunColor[0] = context.params->lightSettings.color.r;
		params.sunColor[1] = context.params->lightSettings.color.g;
		params.sunColor[2] = context.params->lightSettings.color.b;
		params.sunColor[3] = 1.0f;
		const float w = static_cast<float>(outputWidth);
		const float h = static_cast<float>(outputHeight);
		params.extentAndInvExtent[0] = w;
		params.extentAndInvExtent[1] = h;
		params.extentAndInvExtent[2] = w > 0.0f ? 1.0f / w : 0.0f;
		params.extentAndInvExtent[3] = h > 0.0f ? 1.0f / h : 0.0f;
		params.params0[0] = rtgiConfig.rtgiMaxDistance;
		params.params0[1] = static_cast<float>(rtgiConfig.rtgiRaysPerPixel);
		// Intensity is applied exactly once (rtgi_trace.slang:149) - verified by grep, no second
		// multiplication on the consumer side. MGIP_RTGI_INTENSITY exists to measure the response
		// curve of the whole pipeline against the linear reference.
		static const float intensityOverride = [] {
			const char* v = std::getenv("MGIP_RTGI_INTENSITY");
			return v != nullptr ? static_cast<float>(std::atof(v)) : 0.0f;
		}();
		params.params0[2] = intensityOverride > 0.0f ? intensityOverride : rtgiConfig.rtgiIntensity;
		params.params0[3] = static_cast<float>(static_cast<uint32_t>(context.frameNumber));
		params.params1[0] = rtgiConfig.rtgiNormalBias;
		params.params1[1] = rtgiConfig.rtgiNormalBias;
		params.params1[2] = rtgiConfig.rtgiEnvironmentIntensity;
		// params1.w carries the path-trace vertex count consumed by the diffuse kernel.
		// 1..8 so MGIP_RTGI_BOUNCES can actually probe the transport depth; the shipped presets still
		// use 4 (render/DDGIConfig.h). The previous 1..4 clamp silently ignored deeper test values.
		params.params1[3] = static_cast<float>(std::clamp(rtgiConfig.rtgiBounceCount, 1u, 8u));
		std::memcpy(params.prevViewProjection, glm::value_ptr(camera.prevViewProjection), sizeof(params.prevViewProjection));
		params.params2[0] = static_cast<float>(view.rtgiInstanceCount);
		// Diagnostic mask (E4): bit1 = direct candidates, bit2 = secondary hits, bit4 = SHaRC training.
		// Unset = all on (shipping behaviour).
		const char* localMaskEnv = std::getenv("MGIP_LOCAL_LIGHTS_MASK");
		const uint32_t localMask = localMaskEnv != nullptr
			? static_cast<uint32_t>(std::strtoul(localMaskEnv, nullptr, 10)) : 0xFFFFFFFFu;
		params.params2[1] = (localMask & 2u) != 0u
			? static_cast<float>(view.activePointLightCount) : 0.0f;
		params.params2[2] = (localMask & 2u) != 0u
			? static_cast<float>(view.activeSpotLightCount) : 0.0f;
		params.params2[3] = static_cast<float>(rtgiConfig.rtgiMaxLocalLights);
		uint32_t flags = (rtgiConfig.rtgiLocalLights ? 2u : 0u)
			| (rtgiConfig.rtgiEmissive ? 4u : 0u)
			| (rtgiConfig.rtgiSunShadow ? 8u : 0u)
			| (rtgiConfig.rtgiBounceCount > 1u && !furnaceEnabled ? 16u : 0u)
			// Sky NEE at every vertex so extra bounces add light instead of only attenuating.
			| (furnaceEnabled ? 0u : 32u)
			// Sun diagnostic written by the trace kernel. Deliberately a separate switch from
			// MGIP_RTGI_DEBUG: the diagnostic lands in the raw GI target, so it must be *displayed*
			// with MGIP_RTGI_DEBUG=1 while being *produced* by MGIP_RTGI_SUNDIAG=1. Conflating the
			// two made three earlier runs analyse the ordinary render instead of the diagnostic.
			| (std::getenv("MGIP_RTGI_SUNDIAG") != nullptr ? 64u : 0u)
			// Sun NEE at secondary hits, on by default; MGIP_HIT_SUN_NEE=0 ablates it (diagnostic).
			| ((std::getenv("MGIP_HIT_SUN_NEE") != nullptr
			    && std::string(std::getenv("MGIP_HIT_SUN_NEE")) == "0") ? 0u : 512u);
		// The multi-bounce feedback samples last frame's HDR scene colour at the hit
		// point. `isTAAHistoryValid()` also requires the TAA blend to be enabled, which is
		// false whenever MetalFX temporal upscaling or automation runs the resolve in
		// pass-through mode -- even though that resolve still *writes* the history. Gate on
		// "the history has been written at least once" instead, and rely on the per-tap
		// depth comparison to reject stale reprojections.
		if (rtgiConfig.rtgiMultiBounce
			&& view.taaHistoryWrittenThisFrame
			&& !frameTargets->temporal.sceneColorHistoryReadView.isNull()
			&& !view.prevDepthView.isNull())
		{
			flags |= 1u;
		}
		params.params3[0] = rtgiConfig.rtgiReflectionRoughnessCutoff;
		// Multi-scatter energy compensation. Physically this is the light lost when a path is
		// truncated before it has bounced enough times; it matters most at moderate albedo, which is
		// what this scene is made of. MGIP_RTGI_ENERGY lets it be calibrated by measurement instead
		// of taste (an A/B over 1.0 / 1.2 / 1.4 against the Cycles reference).
		static const float energyOverride = [] {
			const char* v = std::getenv("MGIP_RTGI_ENERGY");
			return v != nullptr ? static_cast<float>(std::atof(v)) : 0.0f;
		}();
		// The white furnace is a pure estimator identity: a uniform field must integrate to exactly
		// PI. Multi-scatter compensation is a model applied on top and would scale that identity
		// (default 1.5 turned E into 1.5*PI and failed the gate), so it is forced to 1 in furnace runs.
		params.params3[1] = furnaceEnabled
			? 1.0f
			: (energyOverride > 0.0f ? energyOverride : rtgiConfig.rtgiMultiBounceIntensity);
		params.params3[2] = static_cast<float>(flags);
		// params3.w is unused by both kernels; the diffuse kernel reads it as the world-space
		// radiance cache cell size (0 disables the cache).
		static const bool cacheForcedOff = [] {
			const char* v = std::getenv("MGIP_RTGI_CACHE");
			return v != nullptr && std::strcmp(v, "0") == 0;
		}();
		params.params3[3] = (rtgiConfig.radianceCacheEnabled && !cacheForcedOff)
			? rtgiConfig.radianceCacheCellSize
			: 0.0f;
		const float projA = camera.projection[2][2];
		const float projB = camera.projection[2][3];
		const GPUGeometryMaterialDB& geomMatDB = *view.geometryMaterialDB;
		const auto bindlessTexViews = geomMatDB.getBindlessTextureViews();
		params.params4[0] = std::abs(projA + 1.0f) > 1e-5f ? std::abs(projB / (projA + 1.0f)) : 0.1f;
		// params4.y: 0 = no texture sampling, 1 = textured hit shading, 2/3 = forced furnace
		// albedo (white / tinted) which also disables texture sampling so the check is exact.
		// MGIP_RTGI_ALBEDO=<0..2> forces the hit albedo outside furnace mode, so the sun identity can
		// be measured on a known albedo with the environment switched off (the equivalent of the
		// Cycles white-plane calibration, on our side).
		static const uint32_t albedoOverrideEnv = [] {
			const char* v = std::getenv("MGIP_RTGI_ALBEDO");
			return v != nullptr ? static_cast<uint32_t>(std::atoi(v)) : 0u;
		}();
		const uint32_t albedoOverride =
			furnaceEnabled ? (m_bindings.furnaceAlbedoOverride ? m_bindings.furnaceAlbedoOverride() : 0u)
			               : albedoOverrideEnv;
		params.params4[1] = albedoOverride >= 1u
			? static_cast<float>(albedoOverride + 1u)
			: ((!geomMatDB.getMaterialBuffer().isNull() && !bindlessTexViews.empty()) ? 1.0f : 0.0f);
		params.params4[2] = static_cast<float>(bindlessTexViews.size());
		// Diagnostic (MGIP_ALBEDO_TRACE=1): where the hit-lane albedo actually comes from. Secondary
		// hits read inst.baseColor unless this pass binds a material buffer AND texture views, and the
		// effective albedo of the lane can be measured with MGIP_RTGI_ALBEDO=1 (see verification.md).
		static const bool albedoTrace = std::getenv("MGIP_ALBEDO_TRACE") != nullptr;
		if (albedoTrace)
		{
			std::fprintf(stderr,
			             "[AlbedoTrace] rtgi frame=%llu texViews=%zu materialBufferNull=%d params4.y=%.1f\n",
			             static_cast<unsigned long long>(context.frameNumber), bindlessTexViews.size(),
			             geomMatDB.getMaterialBuffer().isNull() ? 1 : 0, params.params4[1]);
		}
		// Radiance cache tag: an entry is valid only when written by the previous frame.
		params.params4[3] = (rtgiConfig.radianceCacheEnabled && !cacheForcedOff)
			? static_cast<float>(static_cast<uint32_t>(context.frameNumber) ^ 1u) : -1.0f;
		// Unified indirect (T027): one path per lobe. A stochastic single-lobe variant would go in
		// params5.z/w once the reconstruction carries per-lobe sample counts (T034).
		params.params5[0] = static_cast<float>(std::max(rtgiConfig.rtgiRaysPerPixel, 1u));
		params.params5[1] = static_cast<float>(std::max(rtgiConfig.rtgiReflectionRaysPerPixel, 1u));
		// Diagnostic (MGIP_REFL_RAYS): raise the specular-lane ray budget to test whether a reflection
		// parity gap is sampling variance or a systematic weight.
		if (const char* reflRays = std::getenv("MGIP_REFL_RAYS"))
		{
			params.params5[1] = static_cast<float>(std::max(1, std::atoi(reflRays)));
		}
		// P0-2: area-light NEE over the emissive-instance list (0 disables it, keeping hit emission).
		params.params5[2] = static_cast<float>(geomMatDB.getEmissiveLightCount());
		if (std::getenv("MGIP_EMITTER_TRACE") != nullptr)
		{
			static float loggedCount = -1.0f;
			if (loggedCount != params.params5[2])
			{
				loggedCount = params.params5[2];
				LOGI("[EmitterTrace] rtgi params5.z(emitterCount)=%.0f bufferBound=%d",
				     params.params5[2], geomMatDB.getEmissiveLightBuffer().isNull() ? 0 : 1);
			}
		}
		// Diagnostic: MGIP_SHARC_GAIN scales the cached radiance, to measure whether the cache
		// under-reads uniformly against tracing.
		if (const char* gainEnv = std::getenv("MGIP_SHARC_GAIN"); gainEnv != nullptr)
		{
			params.params5[3] = std::strtof(gainEnv, nullptr);
		}
		else
		{
			params.params5[3] = 0.0f;
		}

		if (furnaceEnabled && !(m_bindings.furnaceNormalMode && m_bindings.furnaceNormalMode()))
		{
			envView = m_bindings.furnaceEnvironmentView
				? m_bindings.furnaceEnvironmentView() : envView;
			params.sunDirection[3] = 0.0f;
			params.params1[2] = 1.0f;
			params.params0[2] = 1.0f;
			params.params3[2] = 0.0f;
			// The radiance cache would inject reconstructed energy into the closed furnace and
			// break the exact E = PI check, and the furnace is a 1-vertex path by definition.
			params.params3[3] = 0.0f;
			params.params4[3] = -1.0f;
			params.params1[3] = 1.0f;
			// Texture sampling is already disabled by the albedo override encoding below.
			if (m_bindings.furnaceHitMode && m_bindings.furnaceHitMode())
			{
				instanceBuffer = m_bindings.furnaceWhiteInstanceBuffer
					? m_bindings.furnaceWhiteInstanceBuffer() : instanceBuffer;
				params.params0[0] = 30.0f;
			}
			else
			{
				params.params0[0] = 0.05f;
				// All-miss furnace: no hit is ever shaded, so hit shading is irrelevant, but the
				// kernel encodes the surface mask in .a as the mean hit distance when hit shading is
				// on (params4.y > 0.5). With 0.05 m rays that distance is ~0.01 and the readback
				// (which treats .a <= 0.5 as sky) saw an empty frame. Disabling hit shading keeps
				// .a = 1 on every shaded pixel, which is the estimator identity being measured.
				params.params4[1] = 0.0f;
			}
		}

		// T035: snapshot the cumulative GPU counters before this frame's dispatches. The copy runs
		// first, so a mapped slot holds totals through the previous frame; the telemetry ring only
		// maps it once the frame ring has completed that submission.
		view.telemetry->recordCopy(*context.commandBuffer, context.frameNumber);

		context.commandBuffer->beginEvent("RTGITracePass");
		asManager.bindResidency(*context.commandBuffer);

		// Step 5+: the cache was trained and resolved by SHaRCUpdatePass / SHaRCResolvePass
		// (registered immediately before this pass). Here we only bind its buffers and tell the
		// kernels to prefer it over the legacy voxel cache.
		rhi::BufferHandle cacheReadBuffer =
			view.radianceCache->getReadBuffer(static_cast<uint32_t>(context.frameNumber));
		rhi::BufferHandle sharcHashBuffer{};
		if (view.sharcActive && view.sharcRenderer != nullptr)
		{
			SHaRCRenderer& sharc = *view.sharcRenderer;
			if (sharc.isReady() && !sharc.getResolvedBuffer().isNull()
			    && !sharc.getHashEntriesBuffer().isNull())
			{
				cacheReadBuffer = sharc.getResolvedBuffer();
				sharcHashBuffer = sharc.getHashEntriesBuffer();
				flags |= 256u; // kRTGIFlagUseSharc
				params.params3[2] = static_cast<float>(flags);
			}
		}

		const RayScheduler& rayScheduler = *view.rayScheduler;
		const auto dispatchKernel = [&](uint32_t variantIndex,
		                                PipelineHandle pipeline,
		                                rhi::TextureViewHandle outputView,
		                                const RTGIParamsCBV& cbv,
		                                rhi::BufferHandle indirectArgsBuffer)
		{
			const TransientAllocator::Allocation cbvAlloc =
				context.transientAllocator->allocate(sizeof(RTGIParamsCBV), 256u);
			if (cbvAlloc.cpuPtr == nullptr)
			{
				return false;
			}
			std::memcpy(cbvAlloc.cpuPtr, &cbv, sizeof(RTGIParamsCBV));
			context.transientAllocator->flushAllocation(cbvAlloc, sizeof(RTGIParamsCBV));

			RTGITraceArgumentInputs inputs{};
			inputs.frameIndex = context.frameIndex;
			inputs.variantIndex = variantIndex;
			inputs.environmentView = envView;
			inputs.gbufferPackedView = frameTargets->surface.gbufferViews[1];
			inputs.sceneDepthView = frameTargets->surface.sceneDepthView;
			inputs.instanceShadingBuffer = instanceBuffer;
			inputs.gbuffer0View = frameTargets->surface.gbufferViews[0];
			inputs.vertexArenaBuffer = view.geometryVertexArena;
			inputs.indexArenaBuffer = view.geometryIndexArena;
			inputs.pointLightBuffer = view.pointLightBuffer;
			inputs.spotLightBuffer = view.spotLightBuffer;
			inputs.prevHDRView = frameTargets->temporal.sceneColorHistoryReadView;
			inputs.tlas = asManager.getTLAS();
			inputs.prevDepthView = view.prevDepthView;
			inputs.materialBuffer = geomMatDB.getMaterialBuffer();
			inputs.activeReflectionTilesBuffer = rayScheduler.getActiveTileBuffer();
			inputs.radianceCacheReadBuffer = cacheReadBuffer;
			inputs.radianceCacheWriteBuffer =
				view.radianceCache->getWriteBuffer(static_cast<uint32_t>(context.frameNumber));
			inputs.sharcHashEntriesBuffer = sharcHashBuffer;
			inputs.bindlessMaterialTextures = bindlessTexViews;
			inputs.outputView = outputView;
			inputs.specularOutputView = !view.reflectionRawView.isNull()
				? view.reflectionRawView : outputView;
			inputs.linearSampler = view.linearRepeatSampler;
			inputs.cbvBuffer = context.transientAllocator->getBufferHandle();
			inputs.cbvOffset = cbvAlloc.offset;
			inputs.cbvSize = sizeof(RTGIParamsCBV);
			const RTGITraceTables tables =
				m_bindings.acquireArgumentTables ? m_bindings.acquireArgumentTables(inputs) : RTGITraceTables{};
			if (tables.srv.isNull() || tables.uav.isNull() || tables.sampler.isNull() || tables.cbv.isNull())
			{
				return false;
			}
			rhi::ComputeEncoder* enc = context.commandBuffer->beginComputePass();
			enc->setPipeline(pipeline);
			enc->setArgumentTable(0, tables.srv);
			enc->setArgumentTable(1, tables.uav);
			enc->setArgumentTable(2, tables.sampler);
			enc->setArgumentTable(3, tables.cbv);
			if (!indirectArgsBuffer.isNull())
			{
				enc->dispatchIndirect(rhi::DispatchIndirectDesc{
					.argsBuffer = indirectArgsBuffer,
					.offset = 0u,
				});
			}
			else
			{
				enc->dispatch(rhi::DispatchDesc{
					.groupCountX = (outputWidth + 7u) / 8u,
					.groupCountY = (outputHeight + 7u) / 8u,
					.groupCountZ = 1u,
				});
			}
			context.commandBuffer->endEncoding();
			return true;
		};

		// Step 6: one pass traces both lobes (T027). The legacy two-dispatch path stays for every
		// other step so a regression in the unified kernel cannot silently change Steps 1-5.
		const bool unifiedIndirect =
			m_introSchedule != nullptr
			&& m_introSchedule->mode == IntroMode::Realtime
			&& m_introSchedule->runs(IntroPass::UnifiedIndirect)
			&& !view.introIndirectPipeline.isNull()
			&& !view.reflectionRawView.isNull();
		if (unifiedIndirect)
		{
			const bool compare = !sharcHashBuffer.isNull() && view.sharcPairViewRequested;
			if (compare)
				params.params3[2] = static_cast<float>(flags | SHARC_PAIR_TRACE_FLAG);
			context.commandBuffer->beginEvent("IntroIndirectPT");
			const bool dispatched = dispatchKernel(0u, view.introIndirectPipeline, view.outputView,
			               params, {});
			if (compare && dispatched)
			{
				view.telemetry->markSharcPairs(context.frameNumber, outputWidth, outputHeight);
				context.commandBuffer->barrier(rhi::StageFlags::compute, rhi::StageFlags::compute, rhi::HazardFlags::bufferWrites);
			}
			context.commandBuffer->endEvent();
		}
		else
		{
			dispatchKernel(0u, view.rtgiPipeline, view.outputView, params, {});
		}

		// The reflection kernel also runs in furnace mode: with a uniform furnace every surface emits
		// exactly 1.0, so the traced specular radiance has an analytic expected value of 1.0 and the
		// lane can be validated instead of compared image-to-image.
		if (!unifiedIndirect && rtgiConfig.rtgiReflectionsEnabled
			&& !view.rtReflectionPipeline.isNull()
			&& !view.reflectionRawView.isNull())
		{
			RTGIParamsCBV reflParams = params;
			reflParams.params0[1] = static_cast<float>(rtgiConfig.rtgiReflectionRaysPerPixel);
			// Keep the same intensity scale as diffuse RTGI so rough specular matches diffuse GI energy.
			reflParams.params0[2] = params.params0[2];
			reflParams.params3[0] = rtgiConfig.rtgiReflectionRoughnessCutoff;
			// 1.B Pure HWRT Reflection: 8x8 Tile Classify + Stream Compaction -> dispatchIndirect
			// (skips sky and rough tiles above roughnessCutoff completely).
			const bool classified = rayScheduler.classifyReflectionTiles(
				*view.renderDevice,
				context,
				rhi::Extent2D{outputWidth, outputHeight},
				rtgiConfig.rtgiReflectionRoughnessCutoff,
				frameTargets->surface.gbufferViews[0],
				frameTargets->surface.sceneDepthView,
				view.reflectionRawView);
			// Encode indirect tile-dispatch in params3.z (bit 128) so params4.w keeps the
			// radiance-cache frame tag intact for rtQueryRadianceCache inside the reflection kernel.
			const uint32_t reflFlags = flags | (classified ? 128u : 0u);
			reflParams.params3[2] = static_cast<float>(reflFlags);
			dispatchKernel(1u,
			               view.rtReflectionPipeline,
			               view.reflectionRawView,
			               reflParams,
			               classified ? rayScheduler.getIndirectArgsBuffer() : rhi::BufferHandle{});
		}

		context.commandBuffer->barrier(rhi::StageFlags::compute,
		                               rhi::StageFlags::compute | rhi::StageFlags::fragmentShader,
		                               rhi::HazardFlags::textureWrites);
		if (furnaceEnabled && m_bindings.maybeRecordFurnaceReadback)
		{
			m_bindings.maybeRecordFurnaceReadback(*context.commandBuffer, context.frameNumber);
		}

		context.commandBuffer->endEvent();
	}
} // namespace demo
