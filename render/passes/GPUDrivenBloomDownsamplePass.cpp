#include "GPUDrivenBloomDownsamplePass.h"

#include "../ArgumentTables.h"
#include "../PassBindings.h"
#include "../PassExecutor.h"
#include "../RenderTypes.h"
#include "../../shaders/shader_io.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <span>

namespace demo
{
	GPUDrivenBloomDownsamplePass::GPUDrivenBloomDownsamplePass(Bindings bindings)
		: m_bindings(bindings)
	{
	}

	PassNode::HandleSlice<PassResourceDependency> GPUDrivenBloomDownsamplePass::getDependencies() const
	{
		// PassExecutor cannot see the substeps inside this pass. Declare the entire
		// private bloom chain at its stable inter-pass sampled state; each destination
		// is transitioned to ColorAttachment only for its draw, then published back.
		static const std::array<PassResourceDependency, 9> dependencies = {
			PassResourceDependency::texture(kPassBloomHalfHandle, ResourceAccess::read,
			                                rhi::ShaderStage::fragment, rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassBloomQuarterHandle, ResourceAccess::read,
			                                rhi::ShaderStage::fragment, rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassBloomEighthHandle, ResourceAccess::read,
			                                rhi::ShaderStage::fragment, rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassBloomSixteenthHandle, ResourceAccess::read,
			                                rhi::ShaderStage::fragment, rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassBloomThirtySecondHandle, ResourceAccess::read,
			                                rhi::ShaderStage::fragment, rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassBloomUpsampleSixteenthHandle, ResourceAccess::read,
			                                rhi::ShaderStage::fragment, rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassBloomUpsampleEighthHandle, ResourceAccess::read,
			                                rhi::ShaderStage::fragment, rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassBloomUpsampleQuarterHandle, ResourceAccess::read,
			                                rhi::ShaderStage::fragment, rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassBloomOutputHandle, ResourceAccess::read,
			                                rhi::ShaderStage::fragment, rhi::ResourceState::ShaderRead),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	void GPUDrivenBloomDownsamplePass::execute(const PassContext& context) const
	{
		if (context.commandBuffer == nullptr || context.executor == nullptr || context.params == nullptr
			|| context.transientAllocator == nullptr || !context.cameraAllocValid
			|| !context.params->debugOptions.enablePostProcessing
			|| !context.params->debugOptions.enableBloom || context.passBindings == nullptr)
		{
			return;
		}
		// A314: binding environment comes from the frame, not from renderer getters.
		const PassBindings& bindings = *context.passBindings;

		struct BloomStep
		{
			rhi::TextureHandle image{};
			rhi::TextureViewHandle view{};
			rhi::Extent2D extent{};
			rhi::Extent2D sourceExtent{};
			TextureHandle handle{};
			PipelineHandle pipeline{};
			uint32_t sourceIndex{0u};
			uint32_t lowerIndex{0u};
			float radius{1.0f};
		};

		const PipelineHandle downsamplePipeline = m_bindings.downsamplePipeline;
		const PipelineHandle upsamplePipeline = m_bindings.upsamplePipeline;
		// 3-level bloom (half/quarter/eighth) instead of 5: dropping the widest mips
		// removes the very wide "dreamy" glow spread; the halo stays tight around highlights.
		const std::array<BloomStep, kBloomDownsampleStepCount> steps{
			BloomStep{
				m_bindings.quarterTarget.image, m_bindings.quarterTarget.view,
				m_bindings.quarterTarget.extent, m_bindings.halfTarget.extent,
				kPassBloomQuarterHandle, downsamplePipeline, 5u, 0u, 1.0f
			},
			BloomStep{
				m_bindings.eighthTarget.image, m_bindings.eighthTarget.view,
				m_bindings.eighthTarget.extent, m_bindings.quarterTarget.extent,
				kPassBloomEighthHandle, downsamplePipeline, 6u, 0u, 1.0f
			},
			BloomStep{
				m_bindings.upsampleQuarterTarget.image, m_bindings.upsampleQuarterTarget.view,
				m_bindings.upsampleQuarterTarget.extent, m_bindings.eighthTarget.extent,
				kPassBloomUpsampleQuarterHandle, upsamplePipeline, 6u, 13u, 1.0f
			},
			BloomStep{
				m_bindings.outputTarget.image, m_bindings.outputTarget.view,
				m_bindings.outputTarget.extent, m_bindings.upsampleQuarterTarget.extent,
				kPassBloomOutputHandle, upsamplePipeline, 5u, 18u, 1.0f
			},
		};

		// Every step samples bloom slots (source / lower level). The opaque lighting table
		// substitutes those slots with the G-buffer base colour, which fed jittered,
		// render-resolution albedo into the bloom chain, so bind the table with the real views.
		const std::array<rhi::ArgumentTableHandle, kBloomDownsampleStepCount>& stepInputTables =
			m_bindings.stepInputArgumentTables;
		bool bloomStepTablesValid = true;
		for (const rhi::ArgumentTableHandle& stepTable : stepInputTables)
		{
			bloomStepTablesValid = bloomStepTablesValid && !stepTable.isNull();
		}
		const rhi::ArgumentTableHandle sceneTable = bindings.lightingSceneArgumentTable;
		const PostProcessTarget& bloomHalfTarget = m_bindings.halfTarget;
		bool bloomWritesAllLevelsThisFrame = !downsamplePipeline.isNull() && !upsamplePipeline.isNull()
			&& bloomStepTablesValid && !sceneTable.isNull()
			&& !bloomHalfTarget.image.isNull() && !bloomHalfTarget.view.isNull()
			&& bloomHalfTarget.extent.width > 0u && bloomHalfTarget.extent.height > 0u
			&& !context.executor->getTextureRHIHandle(kPassBloomHalfHandle).isNull();
		for (const BloomStep& step : steps)
		{
			bloomWritesAllLevelsThisFrame = bloomWritesAllLevelsThisFrame
				&& !step.image.isNull() && !step.view.isNull()
				&& step.extent.width > 0u && step.extent.height > 0u
				&& step.sourceExtent.width > 0u && step.sourceExtent.height > 0u
				&& !step.pipeline.isNull()
				&& !context.executor->getTextureRHIHandle(step.handle).isNull();
		}
		if (!bloomWritesAllLevelsThisFrame)
		{
			return;
		}

		context.commandBuffer->beginEvent("GPUDrivenBloomDownsample");
		const auto transitionStep = [&](const BloomStep& step, rhi::ResourceState before, rhi::ResourceState after)
		{
			const rhi::TextureHandle stepTexture = context.executor->getTextureRHIHandle(step.handle);
			const rhi::TextureBarrier barrier{
				.texture = stepTexture,
				.before = before,
				.after = after,
				.range = {
					.aspect = rhi::TextureAspect::color, .baseMipLevel = 0, .levelCount = ~0u, .baseArrayLayer = 0,
					.layerCount = ~0u
				},
			};
			// Each substep consumes sampled descriptors in ShaderRead, writes one
			// color target, then publishes that level for the next sampled read.
			context.commandBuffer->resourceBarrier(std::span{&barrier, 1}, {});
		};
		const auto renderStep = [&](uint32_t stepIndex)
		{
			const BloomStep& step = steps[stepIndex];
			transitionStep(step, rhi::ResourceState::ShaderRead, rhi::ResourceState::ColorAttachment);

			rhi::RenderTargetDesc colorTarget{
				.texture = {},
				.view = step.view,
				.state = rhi::ResourceState::ColorAttachment,
				.loadOp = rhi::LoadOp::clear,
				.storeOp = rhi::StoreOp::store,
				.clearColor = {0.0f, 0.0f, 0.0f, 1.0f},
			};
			const rhi::Extent2D extent{step.extent.width, step.extent.height};
			rhi::RenderEncoder* enc = context.commandBuffer->beginRenderPass(rhi::RenderPassDesc{
				.renderArea = {{0, 0}, extent},
				.colorTargets = std::span{&colorTarget, 1},
				.depthTarget = nullptr,
			});
			enc->setViewport(rhi::Viewport{
				0.0f, 0.0f, static_cast<float>(extent.width), static_cast<float>(extent.height), 0.0f, 1.0f
			});
			enc->setScissor(rhi::Rect2D{{0, 0}, extent});
			enc->setPipeline(step.pipeline);
			enc->setArgumentTable(rhi::ShaderStage::fragment, shaderio::LSetTextures,
			                      stepInputTables[stepIndex]);

			const shaderio::PostProcessUniforms postProcessUniforms{
				.params0 = glm::vec4(context.params->debugOptions.postExposure,
				                     context.params->debugOptions.bloomIntensity,
				                     context.params->debugOptions.bloomThreshold,
				                     context.params->debugOptions.enableBloom ? 1.0f : 0.0f),
				.params1 = glm::vec4(1.0f / static_cast<float>(std::max(1u, step.sourceExtent.width)),
				                     1.0f / static_cast<float>(std::max(1u, step.sourceExtent.height)),
				                     1.0f / static_cast<float>(std::max(1u, step.extent.width)),
				                     1.0f / static_cast<float>(std::max(1u, step.extent.height))),
				.params2 = glm::vec4(0.0f),
				.params3 = glm::vec4(1.0f, 1.0f, 1.0f, 0.0f),
				.params4 = glm::vec4(0.0f),
				.params5 = glm::vec4((context.params->debugOptions.enablePostProcessing
					                     && context.params->debugOptions.enableTAA
					                     && !m_bindings.temporal.taaResolvePipeline.isNull())
					                     ? 1.0f
					                     : 0.0f,
					                     static_cast<float>(step.sourceIndex),
					                     static_cast<float>(step.lowerIndex),
					                     step.radius),
			};
			const TransientAllocator::Allocation postProcessAlloc =
				context.transientAllocator->allocate(sizeof(postProcessUniforms), 256);
			std::memcpy(postProcessAlloc.cpuPtr, &postProcessUniforms, sizeof(postProcessUniforms));
			context.transientAllocator->flushAllocation(postProcessAlloc, sizeof(postProcessUniforms));
			enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, {},
			                      context.cameraAlloc.offset, 0);
			enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, {},
			                      postProcessAlloc.offset, 0);
			enc->setArgumentTable(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, sceneTable);
			enc->draw(rhi::DrawDesc{
				.vertexCount = 3, .instanceCount = 1, .firstVertex = 0, .firstInstance = 0
			});
			context.commandBuffer->endEncoding();

			transitionStep(step, rhi::ResourceState::ColorAttachment, rhi::ResourceState::ShaderRead);
		};

		for (uint32_t stepIndex = 0; stepIndex < static_cast<uint32_t>(steps.size()); ++stepIndex)
		{
			renderStep(stepIndex);
		}
		context.commandBuffer->endEvent();
	}
} // namespace demo
