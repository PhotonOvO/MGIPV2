#include "GPUDrivenLightPass.h"

#include "../ArgumentTables.h"

#include "../GPUDrivenRenderer.h"
#include "../PassBindings.h"
#include "../PassExecutor.h"
#include "../../shaders/shader_io.h"

#include <array>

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
			|| context.transientAllocator == nullptr || context.passBindings == nullptr)
		{
			return;
		}

		context.commandBuffer->beginEvent("GPUDrivenLightPass");

		const GPUDrivenFrameTargets* frameTargets = context.params != nullptr ? context.params->frameTargets : nullptr;
		if (frameTargets == nullptr || frameTargets->surface.sceneColorHdrView.isNull())
		{
			context.commandBuffer->endEvent();
			return;
		}

		rhi::TextureViewHandle outputViewHandle = frameTargets->surface.sceneColorHdrView;
		const rhi::Extent2D extent = frameTargets->surface.sceneDepthExtent;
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
		// A314: the lighting-scene table is a per-frame binding, published with the frame.
		const rhi::ArgumentTableHandle sceneTable = context.passBindings->lightingSceneArgumentTable;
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
