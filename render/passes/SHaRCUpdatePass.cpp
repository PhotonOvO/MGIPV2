#include "SHaRCUpdatePass.h"

#include "../GPUDrivenRenderer.h"
#include "../rt/AccelerationStructureManager.h"
#include "../rt/intro/SHaRCRenderer.h"

#include <array>
#include <cstring>
#include <glm/glm.hpp>
#include <glm/gtc/type_ptr.hpp>

namespace demo
{
	SHaRCUpdatePass::SHaRCUpdatePass(GPUDrivenRenderer* renderer)
		: m_renderer(renderer)
	{
	}

	PassNode::HandleSlice<PassResourceDependency> SHaRCUpdatePass::getDependencies() const
	{
		static const std::array<PassResourceDependency, 2> dependencies = {
			PassResourceDependency::texture(kPassGBuffer1Handle, ResourceAccess::read,
			                                rhi::ShaderStage::compute, rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassSceneDepthHandle, ResourceAccess::read,
			                                rhi::ShaderStage::compute, rhi::ResourceState::ShaderRead),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	void SHaRCUpdatePass::execute(const PassContext& context) const
	{
		if (m_renderer == nullptr || context.commandBuffer == nullptr || context.params == nullptr
		    || context.transientAllocator == nullptr
		    || context.params->frameTargets == nullptr
		    || context.params->cameraUniforms == nullptr
		    || !m_renderer->isSHaRCActive())
		{
			return;
		}
		SHaRCRenderer& sharc = m_renderer->getSHaRCRenderer();
		// Resources are created at the frame boundary; recording must never allocate GPU objects.
		if (!sharc.isReady())
		{
			return;
		}
		const AccelerationStructureManager& asManager = m_renderer->getASManager();
		if (!asManager.isValid())
		{
			return;
		}
		const GPUDrivenFrameTargets* frameTargets = context.params->frameTargets;
		const rhi::Extent2D extent = frameTargets->surface.sceneDepthExtent;
		if (extent.width == 0u || extent.height == 0u)
		{
			return;
		}

		// T035: snapshot the cumulative counters before this frame's RT dispatches. The call is
		// idempotent per frame, so RTGITracePass's own call is a no-op on cache-enabled frames and
		// the only capture point on frames without SHaRC.
		m_renderer->getHybridTelemetry().recordCopy(*context.commandBuffer, context.frameNumber);

		const shaderio::CameraUniforms& camera = *context.params->cameraUniforms;
		const glm::mat4 inverseViewProjection = glm::inverse(camera.viewProjection);
		const glm::vec3 sunDirection = glm::normalize(-context.params->lightSettings.direction);
		const DDGIConfig& rtgiConfig = m_renderer->getDDGIConfig();

		rhi::TextureViewHandle envView = m_renderer->getIBLEnvironmentView();
		if (m_renderer->isRTGIFurnaceEnabled() && !m_renderer->isRTGIFurnaceNormalMode())
		{
			envView = m_renderer->getRTGIFurnaceEnvironmentView();
		}

		SHaRCRenderer::UpdateInputs inputs{};
		inputs.fullExtent = extent;
		std::memcpy(inputs.inverseViewProjection, glm::value_ptr(inverseViewProjection),
		            sizeof(inputs.inverseViewProjection));
		inputs.cameraPosition[0] = camera.cameraPosition.x;
		inputs.cameraPosition[1] = camera.cameraPosition.y;
		inputs.cameraPosition[2] = camera.cameraPosition.z;
		inputs.sunToLight[0] = sunDirection.x;
		inputs.sunToLight[1] = sunDirection.y;
		inputs.sunToLight[2] = sunDirection.z;
		inputs.sunIntensity = 1.0f;
		inputs.sunColor[0] = context.params->lightSettings.color.r;
		inputs.sunColor[1] = context.params->lightSettings.color.g;
		inputs.sunColor[2] = context.params->lightSettings.color.b;
		inputs.environmentIntensity = rtgiConfig.rtgiEnvironmentIntensity;
		inputs.environmentView = envView;
		inputs.depthView = frameTargets->surface.sceneDepthView;
		inputs.gbuffer0View = frameTargets->surface.gbufferViews[0];
		inputs.gbuffer1View = frameTargets->surface.gbufferViews[1];
		inputs.linearSampler = m_renderer->getLinearRepeatSampler();
		// Local analytic lights: the training pass and the reference tracer must see the same list so
		// cache voxels and reference pixels converge to the same radiometry (FR-003).
		inputs.pointLightBuffer = m_renderer->getRTGIPointLightBuffer(context.frameIndex);
		inputs.spotLightBuffer = m_renderer->getRTGISpotLightBuffer(context.frameIndex);
		inputs.emissiveLightBuffer = m_renderer->getEmissiveLightBuffer();
		inputs.emissiveLightCount = m_renderer->getEmissiveLightCount();
		// Diagnostic mask (E4): bit4 gates the cache's local-light training input.
		const char* sharcMaskEnv = std::getenv("MGIP_LOCAL_LIGHTS_MASK");
		const bool sharcLocalOn = sharcMaskEnv == nullptr
			|| (static_cast<uint32_t>(std::strtoul(sharcMaskEnv, nullptr, 10)) & 4u) != 0u;
		inputs.pointLightCount = sharcLocalOn ? m_renderer->getActivePointLightCount() : 0u;
		inputs.spotLightCount = sharcLocalOn ? m_renderer->getActiveSpotLightCount() : 0u;

		sharc.recordUpdate(m_renderer->getRenderDevice(), context, asManager,
		                   m_renderer->getGeometryMaterialDB(), inputs);
	}
} // namespace demo
