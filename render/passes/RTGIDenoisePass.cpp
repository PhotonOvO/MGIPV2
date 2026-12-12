#include "RTGIDenoisePass.h"

#include <cstdlib>
#include "../rt/RTPipeline.h"

#include "../GPUDrivenRenderer.h"
#include "../PassBindings.h"
#include "../rt/SignalReconstruction.h"

#include <array>

namespace demo
{
	RTGIDenoisePass::RTGIDenoisePass(GPUDrivenRenderer* renderer)
		: m_renderer(renderer)
	{
	}

	PassNode::HandleSlice<PassResourceDependency> RTGIDenoisePass::getDependencies() const
	{
		static const std::array<PassResourceDependency, 4> dependencies = {
			PassResourceDependency::texture(kPassSceneDepthHandle, ResourceAccess::read, rhi::ShaderStage::compute,
			                                rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassGBuffer0Handle, ResourceAccess::read, rhi::ShaderStage::compute,
			                                rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassGBuffer1Handle, ResourceAccess::read, rhi::ShaderStage::compute,
			                                rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassVelocityHandle, ResourceAccess::read, rhi::ShaderStage::compute,
			                                rhi::ResourceState::ShaderRead),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	void RTGIDenoisePass::execute(const PassContext& context) const
	{
		if (m_renderer == nullptr || context.commandBuffer == nullptr || context.params == nullptr
			|| context.transientAllocator == nullptr
			|| context.rtSchedule == nullptr
			|| !context.rtSchedule->contains(RTFeatureId::GlobalIllumination)
			|| context.passBindings == nullptr)
		{
			return;
		}

		const bool furnaceEnabled = context.rtSchedule->furnaceMode != RTFurnaceMode::Off;
		const GPUDrivenFrameTargets* frameTargets = context.params->frameTargets;
		if (frameTargets == nullptr || frameTargets->surface.sceneDepthView.isNull())
		{
			return;
		}

		context.commandBuffer->beginEvent("RTGIDenoisePass");

		const demo::DDGIConfig& cfg = m_renderer->getDDGIConfig();
		const rhi::Extent2D extent = m_renderer->getRTGITraceExtent();
		// A314: binding environment comes from the frame, not from renderer getters.
		const uint32_t readIdx = static_cast<uint32_t>(context.passBindings->temporalFrameCounter & 1u);
		const uint32_t writeIdx = readIdx ^ 1u;
		const auto& surfaceHistory = m_renderer->getTemporalSurfaceHistory();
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
		base.prevDepthView = surfaceHistory.getPrevDepthView();
		base.prevNormalView = surfaceHistory.getPrevNormalView();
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
		const uint64_t lightKey = m_renderer->getLightContentKey();
		base.resetHistory = (lightKey != m_previousLightKey);
		m_previousLightKey = lightKey;

		// 1. Diffuse RTGI (ReBLUR fast/slow dual-history anti-lag + variance-guided tangent-plane A-Trous;
		// furnace mode disables variance clamp & anti-lag so white-furnace integration stays exact).
		{
			const bool furnaceActive = furnaceEnabled;
			SignalReconstruction::DenoiseRequest req = base;
			req.kind = SignalReconstruction::SignalKind::DiffuseGI;
			req.rawView = m_renderer->getRTGIView();
			req.rawImage = m_renderer->getRTGIDiffuseRawImage();
			req.historyReadView = m_renderer->getRTGIHistoryView(readIdx);
			req.historyWriteView = m_renderer->getRTGIHistoryView(writeIdx);
			req.historyWriteImage = m_renderer->getRTGIHistoryImage(writeIdx);
			req.resolvedView = m_renderer->getRTGIDiffuseResolvedView();
			req.resolvedImage = m_renderer->getRTGIDiffuseResolvedImage();
			req.varianceClampSigma = furnaceActive ? 0.0f : 2.0f;
			req.antiLagStrength = furnaceActive ? 0.0f : 1.0f;
			req.rawHasHitDistance = !furnaceActive;
			req.variancePhiL = furnaceActive ? 0.0f : 4.0f;
			req.hitDistAdaptiveStrength = furnaceActive ? 0.0f : 1.0f;
			req.roughnessEdgeWeight = 0.0f;
			m_renderer->getSignalReconstruction().execute(m_renderer->getRenderDevice(), context, req);
		}

		// 2. Specular RT Reflection (parallax-aware reprojection + fast/slow anti-lag +
		// roughness/hit-distance-adaptive A-Trous).
		if (cfg.rtgiReflectionsEnabled && !m_renderer->getRTReflectionRawView().isNull())
		{
			SignalReconstruction::DenoiseRequest req = base;
			req.kind = SignalReconstruction::SignalKind::SpecularReflection;
			req.rawView = m_renderer->getRTReflectionRawView();
			req.rawImage = m_renderer->getRTReflectionRawImage();
			req.historyReadView = m_renderer->getRTReflectionHistoryView(readIdx);
			req.historyWriteView = m_renderer->getRTReflectionHistoryView(writeIdx);
			req.historyWriteImage = m_renderer->getRTReflectionHistoryImage(writeIdx);
			req.resolvedView = m_renderer->getRTReflectionResolvedView();
			req.resolvedImage = m_renderer->getRTReflectionResolvedImage();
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
			m_renderer->getSignalReconstruction().execute(m_renderer->getRenderDevice(), context, req);
		}

		context.commandBuffer->endEvent();
	}
} // namespace demo
