#include "SHaRCUpdatePass.h"

#include <array>
#include <cstdlib>
#include <cstring>
#include <glm/glm.hpp>
#include <glm/gtc/type_ptr.hpp>

#include "../DDGIConfig.h"
#include "../RenderDevice.h"
#include "../rt/AccelerationStructureManager.h"
#include "../rt/RTHybridTelemetry.h"
#include "../rt/intro/SHaRCRenderer.h"
#include "../scene/GPUGeometryMaterialDB.h"

namespace demo
{
	SHaRCUpdatePass::SHaRCUpdatePass(Bindings bindings)
		: m_bindings(std::move(bindings))
	{
	}

	PassNode::HandleSlice<PassResourceDependency> SHaRCUpdatePass::getDependencies() const
	{
		static const std::array<PassResourceDependency, 2> dependencies = {
			PassResourceDependency::texture(kPassGBuffer1Handle, ResourceAccess::read,
			                                rhi::StageFlags::compute, rhi::HazardFlags::textureWrites, rhi::ResourceState::ShaderRead).required(),
			PassResourceDependency::texture(kPassSceneDepthHandle, ResourceAccess::read,
			                                rhi::StageFlags::compute, rhi::HazardFlags::textureWrites, rhi::ResourceState::ShaderRead).required(),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	void SHaRCUpdatePass::execute(const PassContext& context) const
	{
		const SHaRCUpdateView& view = m_bindings.view;
		if (view.sharcRenderer == nullptr || view.asManager == nullptr
		    || view.geometryMaterialDB == nullptr || view.telemetry == nullptr
		    || view.config == nullptr || view.renderDevice == nullptr
		    || context.commandBuffer == nullptr || context.params == nullptr
		    || context.transientAllocator == nullptr
		    || context.params->frameTargets == nullptr
		    || context.params->cameraUniforms == nullptr
		    || !view.sharcActive)
		{
			return;
		}
		SHaRCRenderer& sharc = *view.sharcRenderer;
		// Resources are created at the frame boundary; recording must never allocate GPU objects.
		if (!sharc.isReady())
		{
			return;
		}
		const AccelerationStructureManager& asManager = *view.asManager;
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
		view.telemetry->recordCopy(*context.commandBuffer, context.frameNumber);

		const shaderio::CameraUniforms& camera = *context.params->cameraUniforms;
		const glm::mat4 inverseViewProjection = glm::inverse(camera.viewProjection);
		const glm::vec3 sunDirection = glm::normalize(-context.params->lightSettings.direction);
		const DDGIConfig& rtgiConfig = *view.config;

		rhi::TextureViewHandle envView = view.iblEnvironmentView;
		if (view.furnaceEnabled && !view.furnaceNormalMode && m_bindings.furnaceEnvironmentView)
		{
			envView = m_bindings.furnaceEnvironmentView();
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
		inputs.linearSampler = view.linearRepeatSampler;
		// Local analytic lights: the training pass and the reference tracer must see the same list so
		// cache voxels and reference pixels converge to the same radiometry (FR-003).
		inputs.pointLightBuffer = view.pointLightBuffer;
		inputs.spotLightBuffer = view.spotLightBuffer;
		inputs.emissiveLightBuffer = view.emissiveLightBuffer;
		inputs.emissiveLightCount = view.emissiveLightCount;
		// Diagnostic mask (E4): bit4 gates the cache's local-light training input.
		const char* sharcMaskEnv = std::getenv("MGIP_LOCAL_LIGHTS_MASK");
		const bool sharcLocalOn = sharcMaskEnv == nullptr
			|| (static_cast<uint32_t>(std::strtoul(sharcMaskEnv, nullptr, 10)) & 4u) != 0u;
		inputs.pointLightCount = sharcLocalOn ? view.activePointLightCount : 0u;
		inputs.spotLightCount = sharcLocalOn ? view.activeSpotLightCount : 0u;

		sharc.recordUpdate(*view.renderDevice, context, asManager,
		                   *view.geometryMaterialDB, inputs);
	}
} // namespace demo
