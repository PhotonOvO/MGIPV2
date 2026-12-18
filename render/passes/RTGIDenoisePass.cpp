#include "RTGIDenoisePass.h"

#include <algorithm>
#include <array>
#include <cstdlib>

#include "../DDGIConfig.h"
#include "../rt/RTPipeline.h"
#include "../rt/SignalReconstruction.h"

namespace demo
{
	RTGIDenoisePass::RTGIDenoisePass(Bindings bindings)
		: m_bindings(std::move(bindings))
	{
	}

	PassNode::HandleSlice<PassResourceDependency> RTGIDenoisePass::getDependencies() const
	{
		static const std::array<PassResourceDependency, 4> dependencies = {
			PassResourceDependency::texture(kPassSceneDepthHandle, ResourceAccess::read, rhi::StageFlags::compute, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).required(),
			PassResourceDependency::texture(kPassGBuffer0Handle, ResourceAccess::read, rhi::StageFlags::compute, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).required(),
			PassResourceDependency::texture(kPassGBuffer1Handle, ResourceAccess::read, rhi::StageFlags::compute, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).required(),
			PassResourceDependency::texture(kPassVelocityHandle, ResourceAccess::read, rhi::StageFlags::compute, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).required(),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	bool RTGIDenoisePass::shouldRecord(const PassContext& context) const
	{
		return context.commandBuffer && context.params && context.params->frameTargets
			&& context.passBindings && context.transientAllocator && m_rtSchedule
			&& m_rtSchedule->contains(RTFeatureId::GlobalIllumination);
	}

	void RTGIDenoisePass::execute(const PassContext& context) const
	{
		const RTGIDenoiseView& view = m_bindings.view;
		if (view.config == nullptr || view.signalReconstruction == nullptr || view.renderDevice == nullptr
			|| context.commandBuffer == nullptr || context.params == nullptr
			|| context.transientAllocator == nullptr
			|| m_rtSchedule == nullptr
			|| !m_rtSchedule->contains(RTFeatureId::GlobalIllumination)
			|| context.passBindings == nullptr)
		{
			return;
		}

		const bool furnaceEnabled = m_rtSchedule->furnaceMode != RTFurnaceMode::Off;
		const GPUDrivenFrameTargets* frameTargets = context.params->frameTargets;
		if (frameTargets == nullptr || frameTargets->surface.sceneDepthView.isNull())
		{
			return;
		}

		context.commandBuffer->beginEvent("RTGIDenoisePass");

		const demo::DDGIConfig& cfg = *view.config;
		const rhi::Extent2D extent = view.traceExtent;
		// A314: binding environment comes from the frame, not from renderer getters.
		const uint32_t readIdx = static_cast<uint32_t>(context.passBindings->temporalFrameCounter & 1u);
		const uint32_t writeIdx = readIdx ^ 1u;
		const rhi::BufferHandle cameraBuffer =
			context.cameraAllocValid ? context.transientAllocator->getBufferHandle() : rhi::BufferHandle{};

		SignalReconstruction::DenoiseRequest base{};
		base.extent = extent;
		base.historyReadIndex = readIdx;
		base.historyWriteIndex = writeIdx;
		base.depthView = frameTargets->surface.sceneDepthView;
		base.gbuffer0View = frameTargets->surface.gbufferViews[0];
		base.gbuffer1View = frameTargets->surface.gbufferViews[1];
		base.velocityView = frameTargets->temporal.velocityView;
		base.prevDepthView = view.prevDepthView;
		base.prevNormalView = view.prevNormalView;
		base.cameraBuffer = cameraBuffer;
		base.cameraOffset = context.cameraAlloc.offset;
		base.temporalEnabled = cfg.rtgiTemporalEnabled;
		base.spatialEnabled = cfg.rtgiSpatialEnabled;
		base.maxHistoryFrames = cfg.rtgiHistoryMaxFrames;
		base.fastHistoryMaxFrames = 3u;
		base.spatialIterations = cfg.rtgiSpatialIterations;
		// Drop the signal histories when the light set changes. Without this a switched-off emitter kept
		// glowing for tens of frames because the denoiser blended stale history across the event
		// (measured: +50% over the converged off state 44 frames after switch-off; see
		// verification.md, RTGI quality item 1 bullet 4).
		const uint64_t lightKey = view.lightContentKey;
		base.resetHistory = lightKey != view.previous.lightKey;
		DenoiseHistoryWrites writes{.lightKey = lightKey};

		// 1. Diffuse RTGI (ReBLUR fast/slow dual-history anti-lag + variance-guided tangent-plane A-Trous;
		// furnace mode disables variance clamp & anti-lag so white-furnace integration stays exact).
		{
			const bool furnaceActive = furnaceEnabled;
			SignalReconstruction::DenoiseRequest req = base;
			req.kind = SignalReconstruction::SignalKind::DiffuseGI;
			req.resetHistory |= !view.previous.diffuse;
			req.rawView = view.diffuseRawView;
			req.rawImage = view.diffuseRawImage;
			req.historyReadView = view.diffuseHistoryViews[readIdx];
			req.historyWriteView = view.diffuseHistoryViews[writeIdx];
			req.historyWriteImage = view.diffuseHistoryImages[writeIdx];
			req.resolvedView = view.diffuseResolvedView;
			req.resolvedImage = view.diffuseResolvedImage;
			req.varianceClampSigma = furnaceActive ? 0.0f : 2.0f;
			req.antiLagStrength = furnaceActive ? 0.0f : 1.0f;
			req.rawHasHitDistance = !furnaceActive;
			req.variancePhiL = furnaceActive ? 0.0f : 4.0f;
			req.hitDistAdaptiveStrength = furnaceActive ? 0.0f : 1.0f;
			req.roughnessEdgeWeight = 0.0f;
			writes.diffuse = view.signalReconstruction->execute(*view.renderDevice, context, req);
		}

		// 2. Specular RT Reflection (parallax-aware reprojection + fast/slow anti-lag +
		// roughness/hit-distance-adaptive A-Trous).
		if (cfg.rtgiReflectionsEnabled && !view.reflectionRawView.isNull())
		{
			SignalReconstruction::DenoiseRequest req = base;
			req.kind = SignalReconstruction::SignalKind::SpecularReflection;
			req.resetHistory |= !view.previous.reflection;
			req.rawView = view.reflectionRawView;
			req.rawImage = view.reflectionRawImage;
			req.historyReadView = view.reflectionHistoryViews[readIdx];
			req.historyWriteView = view.reflectionHistoryViews[writeIdx];
			req.historyWriteImage = view.reflectionHistoryImages[writeIdx];
			req.resolvedView = view.reflectionResolvedView;
			req.resolvedImage = view.reflectionResolvedImage;
			req.varianceClampSigma = 2.0f;
			req.antiLagStrength = 1.0f;
			req.rawHasHitDistance = true;
			req.variancePhiL = 3.0f;
			req.hitDistAdaptiveStrength = 1.0f;
			req.roughnessEdgeWeight = 12.0f;
			// 2 a-trous iterations, not the diffuse signal's 3. Measured at full trace resolution on the
			// mirror ROI against the converged reference (detail = mean |dL/dx| / mean L): 1 iteration
			// 0.1721 (noisier than the reference's 0.1568), **2 -> 0.1493 (closest)**, 3 -> 0.1392
			// (over-smoothed), with mean and p99 identical (+3.3%, 0.106 vs 0.1014) so this is a pure
			// noise/detail trade, not a bias. The diffuse signal keeps 3.
			req.spatialIterations = 2u;
			// Diagnostics (env-gated, no shipping effect): A/B the reflection reconstruction knobs on a
			// surface whose neighbours are decorrelated (a mirror reflects content that changes fast across
			// pixels while depth/normal/roughness stay constant), to separate "kernel too wide" from
			// "neighbourhood clamp eats the peaks" instead of guessing.
			if (const char* v = std::getenv("MGIP_REFL_ITERS")) req.spatialIterations = static_cast<uint32_t>(std::max(1, std::atoi(v)));
			if (const char* v = std::getenv("MGIP_REFL_CLAMP")) req.varianceClampSigma = static_cast<float>(std::atof(v));
			if (const char* v = std::getenv("MGIP_REFL_ANTILAG")) req.antiLagStrength = static_cast<float>(std::atof(v));
			if (const char* v = std::getenv("MGIP_REFL_HITDIST")) req.hitDistAdaptiveStrength = static_cast<float>(std::atof(v));
			if (const char* v = std::getenv("MGIP_REFL_ROUGH")) req.roughnessEdgeWeight = static_cast<float>(std::atof(v));
			writes.reflection = view.signalReconstruction->execute(*view.renderDevice, context, req);
		}

		if (writes.diffuse || writes.reflection) context.produced();
		if (view.recorded) *view.recorded = writes;
		context.commandBuffer->endEvent();
	}
} // namespace demo
