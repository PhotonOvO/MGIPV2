#include "GPUDrivenCSMShadowPass.h"
#include "../rt/RTPipeline.h"
#include "../rt/RTSubstituteCounters.h"

#include "../ArgumentTables.h"
#include "../CSMShadowResources.h"
#include "../DrawStreamRecorder.h"
#include "../PassBindings.h"
#include "../RenderTypes.h"
#include "../VisibilityFrame.h"
#include "../../common/logger.h"
#include "../../shaders/shader_io.h"

#include <algorithm>
#include <array>
#include <span>

namespace demo
{
	namespace
	{
		static_assert(kMaxCSMCascadeCount == static_cast<uint32_t>(shaderio::LCascadeCount),
		              "CSMShadowPassView cascade array capacity must match shaderio::LCascadeCount");

		shaderio::ShadowCullPushConstants buildShadowCullPushConstants(const CSMShadowResources& csm,
		                                                               uint32_t cascadeIndex,
		                                                               uint32_t objectCount)
		{
			shaderio::ShadowCullPushConstants pushConstants{};
			const shaderio::ShadowUniforms* shadowUniforms = csm.getShadowUniformsData();
			if (shadowUniforms == nullptr || cascadeIndex >= csm.getCascadeCount()
				|| cascadeIndex >= shaderio::LCascadeCount)
			{
				return pushConstants;
			}

			const CSMShadowResources::CascadeData& cascadeData = csm.getCascadeData(cascadeIndex);
			const auto& frustumPlanes = cascadeData.cullingPlanes;
			for (uint32_t planeIndex = 0; planeIndex < shaderio::LGPUCullingFrustumPlaneCount; ++planeIndex)
			{
				pushConstants.frustumPlanes[planeIndex] = frustumPlanes[planeIndex];
			}
			pushConstants.objectCount = objectCount;
			return pushConstants;
		}

		rhi::RenderEncoder* beginCascadeDepthPass(
			rhi::CommandBuffer& commandBuffer,
			const std::array<rhi::TextureViewHandle, kMaxCSMCascadeCount>& cascadeViews,
			const rhi::TextureHandle cascadeTexture,
			const rhi::Extent2D extent,
			const uint32_t cascadeIndex)
		{
			const rhi::TextureViewHandle cascadeView =
				cascadeIndex < cascadeViews.size() ? cascadeViews[cascadeIndex] : rhi::TextureViewHandle{};
			const rhi::DepthTargetDesc depthTarget{
				.texture = cascadeTexture,
				.view = cascadeView,
				.state = rhi::ResourceState::DepthStencilAttachment,
				.loadOp = rhi::LoadOp::clear,
				.storeOp = rhi::StoreOp::store,
				.clearValue = {0.0f, 0},
			};

			const rhi::RenderPassDesc passDesc{
				.renderArea = {{0, 0}, extent},
				.colorTargets = {},
				.depthTarget = &depthTarget,
			};
			return commandBuffer.beginRenderPass(passDesc);
		}

		void recordClearOnlyCascades(
			rhi::CommandBuffer& commandBuffer,
			const std::array<rhi::TextureViewHandle, kMaxCSMCascadeCount>& cascadeViews,
			const rhi::TextureHandle cascadeTexture,
			const rhi::Extent2D extent,
			const uint32_t cascadeCount)
		{
			for (uint32_t cascadeIndex = 0; cascadeIndex < cascadeCount; ++cascadeIndex)
			{
				beginCascadeDepthPass(commandBuffer, cascadeViews, cascadeTexture, extent, cascadeIndex);
				commandBuffer.endEncoding();
			}
		}
	}

	GPUDrivenCSMShadowPass::GPUDrivenCSMShadowPass(Bindings bindings)
		: m_bindings(bindings)
	{
	}

	PassNode::HandleSlice<PassResourceDependency> GPUDrivenCSMShadowPass::getDependencies() const
	{
		static const std::array<PassResourceDependency, 1> dependencies = {
			PassResourceDependency::texture(kPassCSMShadowHandle, ResourceAccess::write,
			                                rhi::StageFlags::rasterDepthOut, rhi::HazardFlags::depthStencil,
			                                rhi::ResourceState::DepthStencilAttachment),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	void GPUDrivenCSMShadowPass::execute(const PassContext& context) const
	{
		if (m_bindings.csmResources == nullptr || context.commandBuffer == nullptr
			|| context.passBindings == nullptr || context.visibility == nullptr)
		{
			return;
		}
		// A314: binding environment comes from the frame, not from renderer getters.
		const PassBindings& bindings = *context.passBindings;
		const VisibilityFrameData& visibility = *context.visibility;
		// The schedule, not the renderer, decides whether the ray-traced direct-light substitute is
		// active (T022): a pass either appears in FeatureSchedule or it does not run.
		if (context.rtSchedule != nullptr && context.rtSchedule->suppresses(RTSubstitute::ShadowMap))
		{
			if (m_bindings.substituteCounters != nullptr)
			{
				++m_bindings.substituteCounters->suppressed[static_cast<uint32_t>(RTSubstituteWork::csmShadow)];
			}
			return;
		}
		if (m_bindings.substituteCounters != nullptr)
		{
			++m_bindings.substituteCounters->executed[static_cast<uint32_t>(RTSubstituteWork::csmShadow)];
		}

		const CSMShadowResources& csm = *m_bindings.csmResources;
		const uint32_t cascadeCount = std::min(csm.getCascadeCount(), kMaxCSMCascadeCount);
		const rhi::Extent2D cascadeExtent = csm.getCascadeExtent();
		const uint32_t frameIndex = context.frameIndex;
		const GPUDrivenSceneView* sceneView =
			context.params != nullptr ? context.params->gpuDrivenSceneView : nullptr;
		const uint32_t shadowMeshCount = sceneView != nullptr ? sceneView->shadowPackedMeshCount : 0u;
		const bool hasPassInputs = context.params != nullptr && context.transientAllocator != nullptr
			&& context.executor != nullptr;
		const bool hasShadowCasters = sceneView != nullptr && context.params->visibilityInputs != nullptr
			&& context.params->visibilityInputs->usePersistentCullingObjects
			&& sceneView->shadowPackedMeshes != nullptr && shadowMeshCount > 0u
			&& !sceneView->shadowPackedVertexBuffer.isNull() && !sceneView->shadowPackedIndexBuffer.isNull();
		const shaderio::ShadowUniforms* shadowData = csm.getShadowUniformsData();
		const PipelineHandle csmOpaquePipeline = m_bindings.opaquePipeline;
		const PipelineHandle csmAlphaTestPipeline = m_bindings.alphaTestPipeline;
		const PipelineHandle computePipeline = m_bindings.cullingPipeline;
		const rhi::ArgumentTableHandle computeTable = m_bindings.cullingArgumentTable;
		const rhi::ArgumentTableHandle materialTable = bindings.materialArgumentTable;
		const rhi::ArgumentTableHandle cameraTable = bindings.cameraArgumentTable;
		const rhi::BufferHandle shadowIndirectBufferRHI = m_bindings.shadowIndirectBuffer;
		const rhi::BufferHandle vertexBufferRHI = m_bindings.shadowPackedVertexBuffer;
		const rhi::BufferHandle indexBufferRHI = m_bindings.shadowPackedIndexBuffer;
		const uint32_t shadowIndirectCapacity = m_bindings.shadowIndirectCapacity;
		uint32_t opaqueShadowMeshCount = 0u;
		bool alphaTestPrefixReached = false;
		bool shadowMeshesPartitioned = true;
		if (sceneView != nullptr && sceneView->shadowPackedMeshes != nullptr)
		{
			for (uint32_t meshIndex = 0; meshIndex < shadowMeshCount; ++meshIndex)
			{
				const bool alphaTest =
					sceneView->shadowPackedMeshes[meshIndex].drawData.alphaMode == shaderio::LAlphaMask;
				alphaTestPrefixReached = alphaTestPrefixReached || alphaTest;
				if (!alphaTestPrefixReached)
				{
					++opaqueShadowMeshCount;
				}
				else if (!alphaTest)
				{
					shadowMeshesPartitioned = false;
					break;
				}
			}
		}
		if (!shadowMeshesPartitioned)
		{
			// Preserve alpha-cutout correctness for external scene sources that do
			// not provide the opaque-prefix ordering used by the built-in loaders.
			opaqueShadowMeshCount = 0u;
		}
		const uint32_t alphaTestShadowMeshCount = shadowMeshCount - opaqueShadowMeshCount;
		const std::array<rhi::ArgumentTableHandle, kMaxCSMCascadeCount>& drawTables =
			m_bindings.cascadeDrawArgumentTables;
		bool hasDrawArgumentTables = cascadeCount > 0u;
		for (uint32_t cascadeIndex = 0; cascadeIndex < cascadeCount; ++cascadeIndex)
		{
			hasDrawArgumentTables = hasDrawArgumentTables && !drawTables[cascadeIndex].isNull();
		}

		const bool hasShadowIndirectBuffer = shadowIndirectBufferRHI.isValid();
		const bool hasGeometryBuffers = vertexBufferRHI.isValid() && indexBufferRHI.isValid();
		const bool hasShadowPipelines =
			(opaqueShadowMeshCount == 0u || !csmOpaquePipeline.isNull())
			&& (alphaTestShadowMeshCount == 0u || !csmAlphaTestPipeline.isNull());
		const bool canDrawShadows = hasPassInputs && hasShadowCasters && shadowData != nullptr
			&& hasShadowPipelines && !computePipeline.isNull() && !computeTable.isNull()
			&& !materialTable.isNull() && !cameraTable.isNull() && hasDrawArgumentTables
			&& hasShadowIndirectBuffer && hasGeometryBuffers && shadowIndirectCapacity >= shadowMeshCount;
		const CSMShadowResources::FrameData& csmFrameData = csm.getFrameData();
		const CSMShadowCacheIdentity cacheIdentity{
			.cascadeTexture = csm.getCascadeImage(),
			.vertexBuffer = vertexBufferRHI,
			.indexBuffer = indexBufferRHI,
			.shadowContentVersion = sceneView != nullptr ? sceneView->shadowContentVersion : 0u,
			.shadowMeshCount = shadowMeshCount,
			.opaqueShadowMeshCount = opaqueShadowMeshCount,
			.cascadeCount = cascadeCount,
		};
		CSMShadowCacheIdentity commandWarmupIdentity = cacheIdentity;
		commandWarmupIdentity.shadowContentVersion = 0u;
		if (commandWarmupIdentity != m_commandWarmupIdentity)
		{
			m_commandWarmupIdentity = commandWarmupIdentity;
			m_commandWarmupPassCounts.fill(0u);
		}
		const uint32_t activeCascadeMask =
			cascadeCount == 0u ? 0u : (1u << cascadeCount) - 1u;
		// The first pass can coincide with scene activation, when sibling draw passes
		// are still absent. A second cycle warms the frame allocator's combined workload.
		constexpr uint8_t commandWarmupPassesPerSlot = 2u;
		const bool commandWarmupRequired =
			frameIndex < m_commandWarmupPassCounts.size()
			&& m_commandWarmupPassCounts[frameIndex] < commandWarmupPassesPerSlot;
		uint32_t dirtyCascadeMask =
			hasShadowCasters && shadowData != nullptr
				? m_cache.dirtyCascadeMask(csmFrameData, cacheIdentity)
				: 0u;
		if (commandWarmupRequired && hasShadowCasters && shadowData != nullptr)
		{
			dirtyCascadeMask |= activeCascadeMask;
		}
		context.commandBuffer->beginEvent("GPUDrivenCSMShadow");
		const bool hasAutomationDebugMarker =
			context.params != nullptr && !context.params->automationDebugMarker.empty();
		if (hasAutomationDebugMarker)
		{
			context.commandBuffer->beginEvent(context.params->automationDebugMarker.c_str());
		}
		if (dirtyCascadeMask == 0u && hasShadowCasters && shadowData != nullptr)
		{
			if (hasAutomationDebugMarker)
			{
				context.commandBuffer->endEvent();
			}
			context.commandBuffer->endEvent();
			return;
		}
		if (!canDrawShadows)
		{
			if (hasPassInputs && hasShadowCasters && hasShadowIndirectBuffer && hasDrawArgumentTables
				&& shadowIndirectCapacity < shadowMeshCount)
			{
				LOGW("Clearing GPUDrivenCSMShadow: indirect capacity %u smaller than shadow mesh count %u",
				     shadowIndirectCapacity,
				     shadowMeshCount);
			}
			else if (hasPassInputs && hasShadowCasters && (computePipeline.isNull() || computeTable.isNull()))
			{
				LOGW("Clearing GPUDrivenCSMShadow: shadow indirect culling pipeline is unavailable");
			}
			m_cache.invalidate();
			recordClearOnlyCascades(
				*context.commandBuffer, m_bindings.cascadeViews, csm.getCascadeImage(), cascadeExtent, cascadeCount);
			if (hasAutomationDebugMarker)
			{
				context.commandBuffer->endEvent();
			}
			context.commandBuffer->endEvent();
			return;
		}

		bool recordedPreviousCascade = false;
		for (uint32_t cascadeIndex = 0; cascadeIndex < cascadeCount; ++cascadeIndex)
		{
			const uint32_t cascadeBit = 1u << cascadeIndex;
			if ((dirtyCascadeMask & cascadeBit) == 0u)
			{
				continue;
			}
			if (recordedPreviousCascade)
			{
				// The previous cascade consumed this frame's indirect arguments at commandInput;
				// wait before current compute overwrites them. The Vulkan readBeforeWrite source
				// access mask also contains shader reads; validation requirements for mixed depth and shader access
				// require a shader source stage, so include the already-completed producer compute.
				// The preceding compute->commandInput barrier already orders it before the draw.
				context.commandBuffer->barrier(rhi::StageFlags::commandInput | rhi::StageFlags::compute,
				                               rhi::StageFlags::compute,
				                               rhi::HazardFlags::readBeforeWrite);
			}

			const shaderio::ShadowCullPushConstants pushConstants =
				buildShadowCullPushConstants(csm, cascadeIndex, shadowMeshCount);
			rhi::ComputeEncoder* cenc = context.commandBuffer->beginComputePass();
			cenc->setPipeline(computePipeline);
			cenc->setArgumentTable(0, computeTable);
			cenc->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{&pushConstants, 1}));
			cenc->dispatch(rhi::DispatchDesc{
				(shadowMeshCount + shaderio::LGPUCullingThreadCount - 1u) / shaderio::LGPUCullingThreadCount,
				1u, 1u
			});
			context.commandBuffer->endEncoding();

			// Same-pass barrier: per-cascade culling writes indirect draw arguments
			// consumed by drawIndexedIndirect below inside the same cascade pass.
			context.commandBuffer->barrier(rhi::StageFlags::compute, rhi::StageFlags::commandInput,
			                               rhi::HazardFlags::drawArguments);
			const uint32_t indirectCommandStride = visibility.indirectCommandStride;
			const rhi::DrawIndirectDesc opaqueShadowDraw{
				.argsBuffer = shadowIndirectBufferRHI,
				.offset = 0,
				.drawCount = opaqueShadowMeshCount,
				.stride = indirectCommandStride,
			};
			const rhi::DrawIndirectDesc alphaTestShadowDraw{
				.argsBuffer = shadowIndirectBufferRHI,
				.offset = static_cast<uint64_t>(opaqueShadowMeshCount) * indirectCommandStride,
				.drawCount = alphaTestShadowMeshCount,
				.stride = indirectCommandStride,
			};
			if (opaqueShadowMeshCount > 0u)
			{
				context.commandBuffer->prepareIndexedIndirect(rhi::PrepareIndexedIndirectDesc{
					.draw = opaqueShadowDraw,
					.indexBuffer = indexBufferRHI,
					.indexBufferOffset = 0,
					.indexFormat = rhi::IndexFormat::uint32,
					.topology = rhi::PrimitiveTopology::triangleList,
				});
			}
			if (alphaTestShadowMeshCount > 0u)
			{
				context.commandBuffer->prepareIndexedIndirect(rhi::PrepareIndexedIndirectDesc{
					.draw = alphaTestShadowDraw,
					.indexBuffer = indexBufferRHI,
					.indexBufferOffset = 0,
					.indexFormat = rhi::IndexFormat::uint32,
					.topology = rhi::PrimitiveTopology::triangleList,
				});
			}

			rhi::RenderEncoder* enc =
				beginCascadeDepthPass(
					*context.commandBuffer, m_bindings.cascadeViews, csm.getCascadeImage(), cascadeExtent, cascadeIndex);
			enc->setViewport(
				rhi::Viewport{
					0.0f, 0.0f, static_cast<float>(cascadeExtent.width), static_cast<float>(cascadeExtent.height),
					0.0f, 1.0f
				});
			enc->setScissor(rhi::Rect2D{{0, 0}, cascadeExtent});

			enc->setPipeline(
				opaqueShadowMeshCount > 0u ? csmOpaquePipeline : csmAlphaTestPipeline);
			enc->setArgumentTable(rhi::ShaderStage::fragment, shaderio::LSetTextures, materialTable);

			shaderio::CameraUniforms cascadeCamera{};
			// The shadow shaders consume only the cascade transform and caster-bias fields.
			// Leave the remaining camera fields value-initialized instead of deriving
			// unused inverse and temporal matrices for every cascade.
			cascadeCamera.viewProjection = shadowData->cascadeViewProjection[cascadeIndex];
			const float casterNormalBias = csmFrameData.normalBiasWorld;
			const glm::vec3 dirToLight = -csmFrameData.lightDirection;
			cascadeCamera.shadowConstantBias = 0.0f; // Receiver depth bias is applied once in LightPass.
			cascadeCamera.shadowDirectionAndSlopeBias = glm::vec4(dirToLight, casterNormalBias);
			const TransientAllocator::Allocation cameraAlloc = context.transientAllocator->allocateAndWrite(
				cascadeCamera, 256);

			enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, {},
			                      cameraAlloc.offset, 0);
			enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, {}, 0, 0);
			enc->setArgumentTable(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, cameraTable);

			const rhi::ArgumentTableHandle drawTable = drawTables[cascadeIndex];
			enc->setArgumentTable(rhi::ShaderStage::allGraphics, shaderio::LSetDraw, drawTable);

			constexpr uint64_t vertexOffset = 0;
			enc->bindVertexBuffer(0, vertexBufferRHI, vertexOffset);
			enc->bindIndexBuffer(indexBufferRHI, 0, rhi::IndexFormat::uint32);
			if (opaqueShadowMeshCount > 0u)
			{
				DrawStreamRecorder::recordIndexedIndirect(*enc, opaqueShadowDraw);
			}
			if (alphaTestShadowMeshCount > 0u)
			{
				enc->setPipeline(csmAlphaTestPipeline);
				DrawStreamRecorder::recordIndexedIndirect(*enc, alphaTestShadowDraw);
			}

			context.commandBuffer->endEncoding();
			recordedPreviousCascade = true;
		}
		m_cache.publish(csmFrameData, cacheIdentity, dirtyCascadeMask);
		if (frameIndex < m_commandWarmupPassCounts.size()
			&& m_commandWarmupPassCounts[frameIndex] < commandWarmupPassesPerSlot)
		{
			++m_commandWarmupPassCounts[frameIndex];
		}

		if (hasAutomationDebugMarker)
		{
			context.commandBuffer->endEvent();
		}
		context.commandBuffer->endEvent();
	}
} // namespace demo
