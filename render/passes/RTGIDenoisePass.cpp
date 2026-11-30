#include "RTGIDenoisePass.h"
#include "../rt/RTPipeline.h"

#include "../GPUDrivenRenderer.h"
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
			|| !context.rtSchedule->contains(RTFeatureId::GlobalIllumination))
		{
			return;
		}

		const bool furnaceEnabled = context.rtSchedule->furnaceMode != RTFurnaceMode::Off;
		const GPUDrivenSceneView* sceneView = context.params->gpuDrivenSceneView;
		if (sceneView == nullptr || sceneView->sceneDepthView.isNull())
		{
			return;
		}

		context.commandBuffer->beginEvent("RTGIDenoisePass");

		const demo::DDGIConfig& cfg = m_renderer->getDDGIConfig();
		const rhi::Extent2D extent = m_renderer->getRTGITraceExtent();
		const uint32_t readIdx = static_cast<uint32_t>(m_renderer->getTemporalFrameCounter() & 1u);
		const uint32_t writeIdx = readIdx ^ 1u;
		const auto& surfaceHistory = m_renderer->getTemporalSurfaceHistory();
		const rhi::BufferHandle cameraBuffer =
			context.cameraAllocValid ? context.transientAllocator->getBufferHandle() : rhi::BufferHandle{};

		SignalReconstruction::DenoiseRequest base{};
		base.extent = extent;
		base.historyReadIndex = readIdx;
		base.historyWriteIndex = writeIdx;
		base.depthView = sceneView->sceneDepthView;
		base.gbuffer0View = sceneView->gbufferViews[0];
		base.gbuffer1View = sceneView->gbufferViews[1];
		base.velocityView = sceneView->velocityView;
		base.prevDepthView = surfaceHistory.getPrevDepthView();
		base.prevNormalView = surfaceHistory.getPrevNormalView();
		base.cameraBuffer = cameraBuffer;
		base.cameraOffset = context.cameraAlloc.offset;
		base.temporalEnabled = cfg.rtgiTemporalEnabled;
		base.spatialEnabled = cfg.rtgiSpatialEnabled;
		base.maxHistoryFrames = cfg.rtgiHistoryMaxFrames;
		base.fastHistoryMaxFrames = 3u;
		base.spatialIterations = cfg.rtgiSpatialIterations;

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
			m_renderer->getSignalReconstruction().execute(m_renderer->getRenderDevice(), context, req);
		}

		context.commandBuffer->endEvent();
	}
} // namespace demo
