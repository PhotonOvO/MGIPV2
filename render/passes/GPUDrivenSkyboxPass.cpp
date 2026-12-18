#include "GPUDrivenSkyboxPass.h"

#include "../ArgumentTables.h"
#include "../PassBindings.h"
#include "../RenderTypes.h"
#include "../../shaders/shader_io.h"

#include <array>
#include <span>

namespace demo
{
	GPUDrivenSkyboxPass::GPUDrivenSkyboxPass(Bindings bindings)
		: m_bindings(bindings)
	{
	}

	PassNode::HandleSlice<PassResourceDependency> GPUDrivenSkyboxPass::getDependencies() const
	{
		static const std::array<PassResourceDependency, 2> dependencies = {
			PassResourceDependency::texture(kPassSceneColorHdrHandle, ResourceAccess::readWrite,
			                                rhi::StageFlags::rasterColorOut, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ColorAttachment).required(),
			PassResourceDependency::texture(kPassSceneDepthHandle, ResourceAccess::read, rhi::StageFlags::fragmentShader, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::DepthStencilReadOnly).required(),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	bool GPUDrivenSkyboxPass::shouldRecord(const PassContext& context) const
	{
		return context.commandBuffer && context.params && context.params->debugOptions.enableIBL
			&& context.params->frameTargets && context.cameraAllocValid && context.passBindings
			&& context.passBindings->screenColorDepthTargets.valid && !m_bindings.skyboxPipeline.isNull();
	}

	void GPUDrivenSkyboxPass::execute(const PassContext& context) const
	{
		if (context.commandBuffer == nullptr || context.params == nullptr
			|| !context.params->debugOptions.enableIBL || context.params->frameTargets == nullptr
			|| !context.cameraAllocValid || context.passBindings == nullptr)
		{
			return;
		}
		// A314: binding environment comes from the frame, not from renderer getters.
		const PassBindings& bindings = *context.passBindings;

		const ScreenPassTargets targets = bindings.screenColorDepthTargets;
		const PipelineHandle skyboxPipeline = m_bindings.skyboxPipeline;
		if (!targets.valid || skyboxPipeline.isNull())
		{
			return;
		}

		context.commandBuffer->beginEvent("GPUDrivenSkybox");

		const rhi::RenderTargetDesc colorTarget{
			.texture = {},
			.view = targets.colorView,
			.state = rhi::ResourceState::ColorAttachment,
			.loadOp = rhi::LoadOp::load,
			.storeOp = rhi::StoreOp::store,
		};
		const rhi::DepthTargetDesc depthTarget{
			.texture = {},
			.view = targets.depthView,
			.state = rhi::ResourceState::DepthStencilReadOnly,
			.loadOp = rhi::LoadOp::load,
			.storeOp = rhi::StoreOp::store,
			.clearValue = {0.0f, 0},
		};

		rhi::RenderEncoder* enc = context.commandBuffer->beginRenderPass(rhi::RenderPassDesc{
			.renderArea = {{0, 0}, targets.extent},
			.colorTargets = std::span{&colorTarget, 1},
			.depthTarget = &depthTarget,
		});
		enc->setViewport(rhi::Viewport{
			0.0f, 0.0f, static_cast<float>(targets.extent.width),
			static_cast<float>(targets.extent.height), 0.0f, 1.0f
		});
		enc->setScissor(rhi::Rect2D{{0, 0}, targets.extent});

		// Pipeline + both descriptor sets bind through RHI handles.
		enc->setPipeline(skyboxPipeline);
		// The scene-colour target is written here and never sampled, so it comes from the
		// table whose attachment-era slots are read-only substitutes.
		const rhi::ArgumentTableHandle inputTable = bindings.lightingOpaqueInputArgumentTable;
		enc->setArgumentTable(rhi::ShaderStage::fragment, shaderio::LSetTextures, inputTable);

		// Point the lighting-scene set at this frame's transient camera allocation, then
		// bind it (with its 2 dynamic UBOs, flushed in binding order) through the RHI.
		const rhi::ArgumentTableHandle sceneTable = bindings.lightingSceneArgumentTable;
		enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, {},
		                      context.cameraAlloc.offset, 0);
		enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, {}, 0, 0);
		enc->setArgumentTable(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, sceneTable);

		enc->draw(rhi::DrawDesc{.vertexCount = 3, .instanceCount = 1, .firstVertex = 0, .firstInstance = 0});

		context.commandBuffer->endEncoding();
		context.produced();

		context.commandBuffer->endEvent();
	}
} // namespace demo
