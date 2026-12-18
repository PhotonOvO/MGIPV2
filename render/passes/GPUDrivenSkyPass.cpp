#include "GPUDrivenSkyPass.h"

#include "../ArgumentTables.h"
#include "../PassBindings.h"
#include "../RenderTypes.h"
#include "../../shaders/shader_io.h"

#include <array>
#include <span>

namespace demo
{
	GPUDrivenSkyPass::GPUDrivenSkyPass(Bindings bindings)
		: m_bindings(bindings)
	{
	}

	PassNode::HandleSlice<PassResourceDependency> GPUDrivenSkyPass::getDependencies() const
	{
		static const std::array<PassResourceDependency, 3> dependencies = {
			// The sky pass only renders into this target (it samples the depth and GBuffer0), so
			// the write side is a plain colour attachment. Declaring readWrite/General here made
			// the graph emit its own TransferSrc -> General transition for a target that
			// PresentPass had already left in General (VUID-VkImageMemoryBarrier2-oldLayout-01197).
			PassResourceDependency::texture(kPassOutputHandle, ResourceAccess::write, rhi::StageFlags::rasterColorOut, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ColorAttachment).required(),
			PassResourceDependency::texture(kPassSceneDepthHandle, ResourceAccess::read, rhi::StageFlags::fragmentShader, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).optional(),
			PassResourceDependency::texture(kPassGBuffer0Handle, ResourceAccess::read, rhi::StageFlags::fragmentShader, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).optional(),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	void GPUDrivenSkyPass::execute(const PassContext& context) const
	{
		if (context.commandBuffer == nullptr || context.params == nullptr
			|| context.passBindings == nullptr)
		{
			return;
		}
		// A314: binding environment comes from the frame, not from renderer getters.
		const PassBindings& bindings = *context.passBindings;

		const GPUDrivenFrameTargets* frameTargets = context.params->frameTargets;
		if (frameTargets == nullptr || frameTargets->surface.outputImage.isNull() || frameTargets->surface.outputView.isNull()
			|| frameTargets->surface.sceneDepthExtent.width == 0 || frameTargets->surface.sceneDepthExtent.height == 0)
		{
			return;
		}

		const PipelineHandle skyPipeline = m_bindings.skyPipeline;
		if (skyPipeline.isNull())
		{
			return;
		}

		context.commandBuffer->beginEvent("GPUDrivenSkyPass");

		rhi::RenderTargetDesc colorTarget{
			.texture = {},
			.view = frameTargets->surface.outputView,
			.state = rhi::ResourceState::ColorAttachment,
			.loadOp = rhi::LoadOp::load,
			.storeOp = rhi::StoreOp::store,
		};

		const rhi::Extent2D extent{frameTargets->surface.sceneDepthExtent.width, frameTargets->surface.sceneDepthExtent.height};
		rhi::RenderEncoder* enc = context.commandBuffer->beginRenderPass(rhi::RenderPassDesc{
			.renderArea = {{0, 0}, extent},
			.colorTargets = std::span{&colorTarget, 1},
			.depthTarget = nullptr,
		});
		enc->setViewport(
			rhi::Viewport{0.0f, 0.0f, static_cast<float>(extent.width), static_cast<float>(extent.height), 0.0f, 1.0f});
		enc->setScissor(rhi::Rect2D{{0, 0}, extent});

		enc->setPipeline(skyPipeline);
		// This pass does not sample the scene-colour / velocity / history slots, so it uses
		// the table whose attachment-era slots are read-only substitutes.
		const rhi::ArgumentTableHandle inputTable = bindings.lightingOpaqueInputArgumentTable;
		enc->setArgumentTable(rhi::ShaderStage::fragment, shaderio::LSetTextures, inputTable);

		if (context.cameraAllocValid)
		{
			const rhi::ArgumentTableHandle cameraTable = bindings.cameraArgumentTable;
			if (!cameraTable.isNull())
			{
				enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, {},
				                      context.cameraAlloc.offset, 0);
				enc->setArgumentTable(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, cameraTable);
			}
		}

		enc->draw(rhi::DrawDesc{.vertexCount = 3, .instanceCount = 1, .firstVertex = 0, .firstInstance = 0});
		context.commandBuffer->endEncoding();

		context.produced();
		context.commandBuffer->endEvent();
	}
} // namespace demo
