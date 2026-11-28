#include "RTGITracePass.h"

#include "../ArgumentTables.h"
#include "../GPUDrivenRenderer.h"
#include "../../shaders/shader_io.h"

#include <array>
#include <cmath>
#include <cstring>
#include <glm/gtc/type_ptr.hpp>

namespace demo
{
	RTGITracePass::RTGITracePass(GPUDrivenRenderer* renderer)
		: m_renderer(renderer)
	{
	}

	PassNode::HandleSlice<PassResourceDependency> RTGITracePass::getDependencies() const
	{
		// The trace samples gbuffer1 (oct normal) and scene depth through the GRS
		// descriptor table; declare them as compute ShaderRead so PassExecutor puts
		// them in the sampled layout before the dispatch (mirrors GPUDrivenSSRPass).
		// The irradiance output is renderer-private (no pass handle) and is covered
		// by the trailing compute barrier.
		static const std::array<PassResourceDependency, 2> dependencies = {
			PassResourceDependency::texture(kPassGBuffer1Handle, ResourceAccess::read, rhi::ShaderStage::compute,
			                                rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassSceneDepthHandle, ResourceAccess::read, rhi::ShaderStage::compute,
			                                rhi::ResourceState::ShaderRead),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	void RTGITracePass::execute(const PassContext& context) const
	{
		if (m_renderer == nullptr || context.commandBuffer == nullptr || context.params == nullptr
			|| context.transientAllocator == nullptr || !m_renderer->isRTGIEnabled())
		{
			return;
		}

		const GPUDrivenSceneView* sceneView = context.params->gpuDrivenSceneView;
		if (sceneView == nullptr || context.params->cameraUniforms == nullptr)
		{
			return;
		}
		const rhi::Extent2D extent = sceneView->sceneDepthExtent;
		if (extent.width == 0u || extent.height == 0u)
		{
			return;
		}

		context.commandBuffer->beginEvent("RTGITracePass");

		// Pure RT GI: trace hemisphere rays against the scene TLAS; the deferred
		// lighting pass reads the resulting screen-space irradiance.
		rhi::ComputeEncoder* rtgiEncoder = context.commandBuffer->beginComputePass();
		rhi::Device::RTGIRayQueryTraceDesc rtgiDesc{};
		rtgiDesc.pipeline = m_renderer->getRTGIPipelineHandle();
		rtgiDesc.environment = m_renderer->getIBLEnvironmentView();
		rtgiDesc.gbufferPacked = sceneView->gbufferViews[1];
		rtgiDesc.instanceShading = m_renderer->getRTGIInstanceBuffer();
		rtgiDesc.sceneDepth = sceneView->sceneDepthView;
		rtgiDesc.output = m_renderer->getRTGIView();
		rtgiDesc.linearSampler = m_renderer->getLinearClampSampler();
		rtgiDesc.slotIndex = context.frameIndex;
		const shaderio::CameraUniforms& camera = *context.params->cameraUniforms;
		const glm::mat4 inverseViewProjection = glm::inverse(camera.viewProjection);
		std::memcpy(rtgiDesc.viewProjection, glm::value_ptr(camera.viewProjection),
		            sizeof(rtgiDesc.viewProjection));
		std::memcpy(rtgiDesc.inverseViewProjection, glm::value_ptr(inverseViewProjection),
		            sizeof(rtgiDesc.inverseViewProjection));
		rtgiDesc.cameraPosition[0] = camera.cameraPosition.x;
		rtgiDesc.cameraPosition[1] = camera.cameraPosition.y;
		rtgiDesc.cameraPosition[2] = camera.cameraPosition.z;
		const glm::vec3 sunDirection = glm::normalize(-context.params->lightSettings.direction);
		rtgiDesc.sunDirection[0] = sunDirection.x;
		rtgiDesc.sunDirection[1] = sunDirection.y;
		rtgiDesc.sunDirection[2] = sunDirection.z;
		rtgiDesc.sunIntensity = 1.0f;
		rtgiDesc.sunColor[0] = context.params->lightSettings.color.r;
		rtgiDesc.sunColor[1] = context.params->lightSettings.color.g;
		rtgiDesc.sunColor[2] = context.params->lightSettings.color.b;
		const demo::DDGIConfig& rtgiConfig = m_renderer->getDDGIConfig();
		rtgiDesc.maxDistance = rtgiConfig.rtgiMaxDistance;
		rtgiDesc.raysPerPixel = rtgiConfig.rtgiRaysPerPixel;
		rtgiDesc.intensity = rtgiConfig.rtgiIntensity;
		// Monotonic serial (not the cycling ring slot) so the per-frame ray
		// seed keeps advancing instead of repeating every 2-3 frames.
		rtgiDesc.frameIndex = static_cast<uint32_t>(context.frameNumber);
		rtgiDesc.normalBias = rtgiConfig.rtgiNormalBias;
		rtgiDesc.hitBias = rtgiConfig.rtgiNormalBias;
		rtgiDesc.environmentIntensity = rtgiConfig.rtgiEnvironmentIntensity;
		// T1.3: diffuse kernel slot; extended CBV fields. The extra SRV resources
		// (gbuffer0/arenas/lights/prev-HDR/prev-depth) are bound by later tasks; the
		// diffuse kernel does not read them yet, so they stay unbound here.
		rtgiDesc.kernelIndex = 0;
		std::memcpy(rtgiDesc.prevViewProjection, glm::value_ptr(camera.prevViewProjection),
		            sizeof(rtgiDesc.prevViewProjection));
		rtgiDesc.instanceCount = m_renderer->getRTGIInstanceCount();
		rtgiDesc.resolutionScale = rtgiConfig.rtgiResolutionScale;
		// T2.1/T2.3: geometry arenas + gbuffer0 + local lights for hit shading.
		rtgiDesc.gbuffer0 = sceneView->gbufferViews[0];
		rtgiDesc.vertexArena = m_renderer->getMeshPool().getSharedVertexBufferRHIHandle();
		rtgiDesc.indexArena = m_renderer->getMeshPool().getSharedIndexBufferRHIHandle();
		rtgiDesc.pointLights = m_renderer->getRTGIPointLightBuffer(context.frameIndex);
		rtgiDesc.spotLights = m_renderer->getRTGISpotLightBuffer(context.frameIndex);
		rtgiDesc.pointLightCount = m_renderer->getActivePointLightCount();
		rtgiDesc.spotLightCount = m_renderer->getActiveSpotLightCount();
		rtgiDesc.maxLocalLights = rtgiConfig.rtgiMaxLocalLights;
		rtgiDesc.flags = (rtgiConfig.rtgiLocalLights ? 2u : 0u)
			| (rtgiConfig.rtgiEmissive ? 4u : 0u)
			| (rtgiConfig.rtgiSunShadow ? 8u : 0u); // localLights | emissive | sunShadow
		// T2.6: multi-bounce feedback = previous-frame HDR + prev-depth reprojection.
		rtgiDesc.prevHDR = sceneView->sceneColorHistoryReadView;
		rtgiDesc.prevDepth = m_renderer->getRTGIPrevDepthView();
		rtgiDesc.multiBounceIntensity = rtgiConfig.rtgiMultiBounceIntensity;
		if (rtgiConfig.rtgiMultiBounce && m_renderer->isTAAHistoryValid())
		{
			rtgiDesc.flags |= 1u; // multiBounce
		}
		// Reverse-Z near plane for prev-depth linearization (matches linearizeViewZ).
		const float projA = camera.projection[2][2];
		const float projB = camera.projection[2][3];
		rtgiDesc.feedbackNearPlane =
			std::abs(projA + 1.0f) > 1e-5f ? std::abs(projB / (projA + 1.0f)) : 0.1f;
		// Dispatch at the trace resolution (T1.2): the raw target may be half-res while
		// the depth/gbuffer inputs stay full-res (sampled by normalized uv).
		const rhi::Extent2D traceExtent = m_renderer->getRTGITraceExtent();
		rtgiDesc.outputWidth = traceExtent.width != 0u ? traceExtent.width : extent.width;
		rtgiDesc.outputHeight = traceExtent.height != 0u ? traceExtent.height : extent.height;
		// White-furnace energy check: uniform white sky (L=1), sun off, unit
		// intensity, and a near-zero ray length so every ray misses. The trace
		// must then output E = PI on every shaded pixel (T0.1 PI convention).
		if (m_renderer->isRTGIFurnaceEnabled() && !m_renderer->isRTGIFurnaceNormalMode())
		{
			rtgiDesc.environment = m_renderer->getRTGIFurnaceEnvironmentView();
			rtgiDesc.sunIntensity = 0.0f;
			rtgiDesc.environmentIntensity = 1.0f;
			rtgiDesc.intensity = 1.0f;
			rtgiDesc.flags = 0; // isolate the sky term; no sun/local/emissive energy
			if (m_renderer->isRTGIFurnaceHitMode())
			{
				// Let rays hit real geometry with a controlled instance albedo: white
				// (1) must reproduce the white sky (E=PI); gray (0.5) must pull E below
				// PI, proving hits occur and the albedo is actually applied.
				rtgiDesc.instanceShading = m_renderer->getRTGIFurnaceWhiteInstanceBuffer();
				rtgiDesc.maxDistance = 30.0f;
			}
			else
			{
				// Near-zero ray length forces every ray to miss (unoccluded case).
				rtgiDesc.maxDistance = 0.05f;
			}
		}
		// No hardware-RT path (non-Metal backend / no TLAS) leaves RTGI inert.
		(void)m_renderer->encodeRTGI(*context.commandBuffer, *rtgiEncoder, rtgiDesc);
		context.commandBuffer->endEncoding();

		// T3.1: RT reflection dispatch (kernelIndex=1) after the diffuse trace. Skipped
		// for the diffuse-only furnace modes so they stay isolated.
		if (rtgiConfig.rtgiReflectionsEnabled && !m_renderer->getRTReflectionPipelineHandle().isNull()
			&& !m_renderer->getRTReflectionRawView().isNull()
			&& (!m_renderer->isRTGIFurnaceEnabled() || m_renderer->isRTGIFurnaceNormalMode()))
		{
			rhi::Device::RTGIRayQueryTraceDesc reflDesc = rtgiDesc;
			reflDesc.pipeline = m_renderer->getRTReflectionPipelineHandle();
			reflDesc.output = m_renderer->getRTReflectionRawView();
			reflDesc.kernelIndex = 1;
			reflDesc.raysPerPixel = rtgiConfig.rtgiReflectionRaysPerPixel;
			reflDesc.intensity = 1.0f;
			reflDesc.reflectionRoughnessCutoff = rtgiConfig.rtgiReflectionRoughnessCutoff;
			rhi::ComputeEncoder* reflEncoder = context.commandBuffer->beginComputePass();
			(void)m_renderer->encodeRTGI(*context.commandBuffer, *reflEncoder, reflDesc);
			context.commandBuffer->endEncoding();
		}

		context.commandBuffer->barrier(rhi::StageFlags::compute,
		                               rhi::StageFlags::compute | rhi::StageFlags::fragmentShader,
		                               rhi::HazardFlags::textureWrites);
		if (m_renderer->isRTGIFurnaceEnabled())
		{
			m_renderer->maybeRecordRTGIFurnaceReadback(*context.commandBuffer, context.frameNumber);
		}

		context.commandBuffer->endEvent();
	}
} // namespace demo