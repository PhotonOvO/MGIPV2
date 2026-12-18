#include "GPUDrivenBloomPrefilterPass.h"

#include "../ArgumentTables.h"
#include "../PassBindings.h"
#include "../RenderTypes.h"
#include "../../shaders/shader_io.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <span>

namespace demo
{
	GPUDrivenBloomPrefilterPass::GPUDrivenBloomPrefilterPass(Bindings bindings)
		: m_bindings(bindings)
	{
	}

	PassNode::HandleSlice<PassResourceDependency> GPUDrivenBloomPrefilterPass::getDependencies() const
	{
		static const std::array<PassResourceDependency, 3> dependencies = {
			PassResourceDependency::texture(kPassSceneColorHdrHandle, ResourceAccess::read, rhi::StageFlags::fragmentShader, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).required(),
			PassResourceDependency::texture(kPassSceneColorHistoryWriteHandle, ResourceAccess::read,
			                                rhi::StageFlags::fragmentShader, rhi::HazardFlags::textureWrites, rhi::ResourceState::ShaderRead).optional(),
			PassResourceDependency::texture(kPassBloomHalfHandle, ResourceAccess::write, rhi::StageFlags::rasterColorOut, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ColorAttachment).required(),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	void GPUDrivenBloomPrefilterPass::execute(const PassContext& context) const
	{
		if (context.commandBuffer == nullptr || context.params == nullptr
			|| context.transientAllocator == nullptr
			|| !context.params->debugOptions.enablePostProcessing
			|| !context.params->debugOptions.enableBloom || context.passBindings == nullptr)
		{
			return;
		}
		// A314: binding environment comes from the frame, not from renderer getters.
		const PassBindings& bindings = *context.passBindings;

		const rhi::TextureHandle bloomImage = m_bindings.target.image;
		const rhi::TextureViewHandle bloomView = m_bindings.target.view;
		const rhi::Extent2D bloomExtent = m_bindings.target.extent;
		if (bloomImage.isNull() || bloomView.isNull() || bloomExtent.width == 0u || bloomExtent.height == 0u)
		{
			return;
		}

		context.commandBuffer->beginEvent("GPUDrivenBloomPrefilter");
		rhi::RenderTargetDesc colorTarget{
			.texture = {},
			.view = bloomView,
			.state = rhi::ResourceState::ColorAttachment,
			.loadOp = rhi::LoadOp::clear,
			.storeOp = rhi::StoreOp::store,
			.clearColor = {0.0f, 0.0f, 0.0f, 1.0f},
		};

		const rhi::Extent2D extent{bloomExtent.width, bloomExtent.height};
		rhi::RenderEncoder* enc = context.commandBuffer->beginRenderPass(rhi::RenderPassDesc{
			.renderArea = {{0, 0}, extent},
			.colorTargets = std::span{&colorTarget, 1},
			.depthTarget = nullptr,
		});
		enc->setViewport(rhi::Viewport{
			0.0f, 0.0f, static_cast<float>(extent.width), static_cast<float>(extent.height), 0.0f, 1.0f
		});
		enc->setScissor(rhi::Rect2D{{0, 0}, extent});

		const PipelineHandle pipelineHandle = m_bindings.pipeline;
		if (pipelineHandle.isNull())
		{
			context.commandBuffer->endEncoding();
			context.commandBuffer->endEvent();
			return;
		}
		const rhi::ArgumentTableHandle inputTable = m_bindings.inputArgumentTable;
		if (!pipelineHandle.isNull() && !inputTable.isNull())
		{
			enc->setPipeline(pipelineHandle);
			enc->setArgumentTable(rhi::ShaderStage::fragment, shaderio::LSetTextures, inputTable);

			const bool readResolvedHistory =
				m_bindings.temporal.hasResolvedHistory(context.params->debugOptions.enableTAA);
			// The resolved history (TAA or MetalFX) is display-resolution; the raw HDR
			// scene color is render-resolution.
			const rhi::Extent2D sourceExtent = readResolvedHistory
				? bindings.displayExtent : bindings.sceneExtent;
			const shaderio::PostProcessUniforms postProcessUniforms{
				.params0 = glm::vec4(context.params->debugOptions.postExposure,
				                     context.params->debugOptions.bloomIntensity,
				                     context.params->debugOptions.bloomThreshold,
				                     context.params->debugOptions.enableBloom ? 1.0f : 0.0f),
				.params1 = glm::vec4(1.0f / static_cast<float>(std::max(1u, sourceExtent.width)),
				                     1.0f / static_cast<float>(std::max(1u, sourceExtent.height)),
				                     1.0f / static_cast<float>(std::max(1u, bloomExtent.width)),
				                     1.0f / static_cast<float>(std::max(1u, bloomExtent.height))),
				.params2 = glm::vec4(0.0f),
				.params3 = glm::vec4(1.0f, 1.0f, 1.0f, 0.0f),
				.params4 = glm::vec4(0.0f),
				.params5 = glm::vec4((context.params->debugOptions.enablePostProcessing && readResolvedHistory)
					                     ? 1.0f
					                     : 0.0f,
				                     0.0f,
				                     context.params->debugOptions.taaBlendWeight,
				                     0.0f),
			};
			const TransientAllocator::Allocation postProcessAlloc =
				context.transientAllocator->allocate(sizeof(postProcessUniforms), 256);
			std::memcpy(postProcessAlloc.cpuPtr, &postProcessUniforms, sizeof(postProcessUniforms));
			context.transientAllocator->flushAllocation(postProcessAlloc, sizeof(postProcessUniforms));
			const rhi::ArgumentTableHandle sceneTable = bindings.lightingSceneArgumentTable;
			if (!sceneTable.isNull())
			{
				enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, {},
				                      context.cameraAlloc.offset, 0);
				enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, {},
				                      postProcessAlloc.offset, 0);
				enc->setArgumentTable(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, sceneTable);
				enc->draw(rhi::DrawDesc{.vertexCount = 3, .instanceCount = 1, .firstVertex = 0, .firstInstance = 0});
			}
		}

		context.commandBuffer->endEncoding();
		context.produced();
		context.commandBuffer->endEvent();
	}
} // namespace demo
