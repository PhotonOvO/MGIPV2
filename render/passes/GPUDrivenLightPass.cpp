#include "GPUDrivenLightPass.h"

#include "../ArgumentTables.h"

#include "../GPUDrivenRenderer.h"
#include "../PassExecutor.h"
#include "../../shaders/shader_io.h"

#include <array>
#include <cstring>
#include <glm/gtc/type_ptr.hpp>

namespace demo
{
	GPUDrivenLightPass::GPUDrivenLightPass(GPUDrivenRenderer* renderer)
		: m_renderer(renderer)
	{
	}

	PassNode::HandleSlice<PassResourceDependency> GPUDrivenLightPass::getDependencies() const
	{
		static const std::array<PassResourceDependency, 11> dependencies = {
			PassResourceDependency::texture(kPassGBuffer0Handle, ResourceAccess::read, rhi::ShaderStage::fragment,
			                                rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassGBuffer1Handle, ResourceAccess::read, rhi::ShaderStage::fragment,
			                                rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassGBuffer2Handle, ResourceAccess::read, rhi::ShaderStage::fragment,
			                                rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassSceneDepthHandle, ResourceAccess::read, rhi::ShaderStage::fragment,
			                                rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassCSMShadowHandle, ResourceAccess::read, rhi::ShaderStage::fragment,
			                                rhi::ResourceState::ShaderRead),
			PassResourceDependency::buffer(kPassPointLightBufferHandle, ResourceAccess::read,
			                               rhi::ShaderStage::fragment),
			PassResourceDependency::buffer(kPassPointLightCoarseBoundsHandle, ResourceAccess::read,
			                               rhi::ShaderStage::fragment),
			PassResourceDependency::buffer(kPassLightCoarseCullingUniformHandle, ResourceAccess::read,
			                               rhi::ShaderStage::fragment),
			// Screen-space AO/SSR outputs arrive here from their compute passes in General; the
			// lighting texture array binds them as sampled images, which requires ShaderRead.
			PassResourceDependency::texture(kPassAODenoisedHandle, ResourceAccess::read,
			                                rhi::ShaderStage::fragment, rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassSSRDenoisedHandle, ResourceAccess::read,
			                                rhi::ShaderStage::fragment, rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassSceneColorHdrHandle, ResourceAccess::write,
			                                rhi::StageFlags::rasterColorOut, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ColorAttachment),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	void GPUDrivenLightPass::execute(const PassContext& context) const
	{
		if (m_renderer == nullptr || context.commandBuffer == nullptr || context.executor == nullptr
			|| context.transientAllocator == nullptr)
		{
			return;
		}

		context.commandBuffer->beginEvent("GPUDrivenLightPass");

		const GPUDrivenSceneView* sceneView = context.params != nullptr ? context.params->gpuDrivenSceneView : nullptr;
		if (sceneView == nullptr || sceneView->sceneColorHdrView.isNull())
		{
			context.commandBuffer->endEvent();
			return;
		}

		rhi::TextureViewHandle outputViewHandle = sceneView->sceneColorHdrView;
		const rhi::Extent2D extent = sceneView->sceneDepthExtent;
		if (outputViewHandle.isNull())
		{
			context.commandBuffer->endEvent();
			return;
		}

		rhi::RenderTargetDesc colorTarget{
			.texture = {},
			.view = outputViewHandle,
			.state = rhi::ResourceState::ColorAttachment,
			.loadOp = rhi::LoadOp::clear,
			.storeOp = rhi::StoreOp::store,
			.clearColor = {0.0f, 0.0f, 0.0f, 1.0f},
		};

		const rhi::RenderPassDesc passDesc{
			.renderArea = {{0, 0}, extent},
			.colorTargets = std::span{&colorTarget, 1},
			.depthTarget = nullptr,
		};
		// Pure RT GI: trace hemisphere rays against the scene TLAS before the
		// deferred lighting pass reads the resulting screen-space irradiance.
		if (m_renderer->isRTGIEnabled() && context.params != nullptr &&
			context.params->cameraUniforms != nullptr)
		{
			rhi::ComputeEncoder* rtgiEncoder = context.commandBuffer->beginComputePass();
			rhi::Device::RTGIRayQueryTraceDesc rtgiDesc{};
			rtgiDesc.pipeline = m_renderer->getRTGIPipelineHandle();
			rtgiDesc.environment = m_renderer->getIBLEnvironmentView();
			rtgiDesc.gbufferPacked = sceneView->gbufferViews[1];
			rtgiDesc.instanceShading = m_renderer->getRTGIInstanceBuffer();
			rtgiDesc.sceneDepth = sceneView->sceneDepthView;
			rtgiDesc.drawData = m_renderer->getRTGIDrawDataBuffer(context.frameIndex);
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
			rtgiDesc.frameIndex = static_cast<uint32_t>(context.frameIndex);
			rtgiDesc.normalBias = rtgiConfig.rtgiNormalBias;
			rtgiDesc.hitBias = rtgiConfig.rtgiNormalBias;
			rtgiDesc.environmentIntensity = rtgiConfig.rtgiEnvironmentIntensity;
			rtgiDesc.outputWidth = extent.width;
			rtgiDesc.outputHeight = extent.height;
			// No hardware-RT path (non-Metal backend / no TLAS) leaves RTGI inert.
			(void)m_renderer->encodeRTGI(*context.commandBuffer, *rtgiEncoder, rtgiDesc);
			context.commandBuffer->endEncoding();
			context.commandBuffer->barrier(rhi::StageFlags::compute, rhi::StageFlags::fragmentShader,
			                               rhi::HazardFlags::textureWrites);
		}

		rhi::RenderEncoder* enc = context.commandBuffer->beginRenderPass(passDesc);
		enc->setViewport(rhi::Viewport{
			0.0f, 0.0f, static_cast<float>(extent.width), static_cast<float>(extent.height), 0.0f, 1.0f
		});
		enc->setScissor(rhi::Rect2D{{0, 0}, extent});

		const PipelineHandle lightPipeline = m_renderer->getGPUDrivenLightHdrPipelineHandle();
		if (lightPipeline.isNull())
		{
			context.commandBuffer->endEncoding();
			context.commandBuffer->endEvent();
			return;
		}

		enc->setPipeline(lightPipeline);
		// This pass renders into sceneColorHdr, so it uses the lighting-table copy whose
		// scene-colour slot is a read-only substitute; fragmentHdrMain does not sample it.
		const rhi::ArgumentTableHandle inputTable =
			m_renderer->getLightingOpaqueInputArgumentTable(context.frameIndex);
		enc->setArgumentTable(rhi::ShaderStage::fragment, shaderio::LSetTextures, inputTable);

		if (!context.cameraAllocValid)
		{
			context.commandBuffer->endEncoding();
			context.commandBuffer->endEvent();
			return;
		}

		const TransientAllocator::Allocation& cameraAlloc = context.cameraAlloc;
		const rhi::ArgumentTableHandle sceneTable = m_renderer->getLightingSceneArgumentTable(context.frameIndex);
		if (!sceneTable.isNull())
		{
			enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, {}, cameraAlloc.offset,
			                      0);
			enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, {}, 0, 0);
			enc->setArgumentTable(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, sceneTable);
		}

		enc->draw(rhi::DrawDesc{.vertexCount = 3, .instanceCount = 1, .firstVertex = 0, .firstInstance = 0});
		context.commandBuffer->endEncoding();

		context.commandBuffer->endEvent();
	}
} // namespace demo
