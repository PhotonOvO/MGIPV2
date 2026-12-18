#include "GPUDrivenShadowAtlasPass.h"
#include "../rt/RTPipeline.h"
#include "../rt/RTSubstituteCounters.h"

#include "../ArgumentTables.h"
#include "../CSMShadowResources.h"
#include "../PassBindings.h"
#include "../RenderTypes.h"
#include "../../shaders/shader_io.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>

namespace demo
{
	GPUDrivenShadowAtlasPass::GPUDrivenShadowAtlasPass(Bindings bindings)
		: m_bindings(std::move(bindings))
	{
	}

	PassNode::HandleSlice<PassResourceDependency> GPUDrivenShadowAtlasPass::getDependencies() const
	{
		static const std::array<PassResourceDependency, 1> dependencies = {
			PassResourceDependency::texture(kPassGPUDrivenShadowAtlasHandle,
			                                ResourceAccess::write,
			                                rhi::StageFlags::fragmentShader, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::DepthStencilAttachment).required(),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	void GPUDrivenShadowAtlasPass::execute(const PassContext& context) const
	{
		const ShadowAtlasPassView& view = m_bindings.view;
		const auto setAllocatedTiles = [&](uint32_t tiles)
		{
			if (m_bindings.setAllocatedTiles)
			{
				m_bindings.setAllocatedTiles(tiles);
			}
		};

		// Schedule-driven substitute suppression (T022).
		if (m_rtSchedule != nullptr && m_rtSchedule->suppresses(RTSubstitute::ShadowMap))
		{
			setAllocatedTiles(0u);
			if (view.substituteCounters != nullptr)
			{
				++view.substituteCounters->suppressed[static_cast<uint32_t>(RTSubstituteWork::shadowAtlas)];
			}
			return;
		}
		if (view.substituteCounters != nullptr)
		{
			++view.substituteCounters->executed[static_cast<uint32_t>(RTSubstituteWork::shadowAtlas)];
		}
		setAllocatedTiles(0u);
		const GPUDrivenSceneView* sceneView = context.params != nullptr ? context.params->gpuDrivenSceneView : nullptr;
		if (context.params == nullptr || context.transientAllocator == nullptr || context.commandBuffer == nullptr
			|| !context.params->debugOptions.enableShadowAtlas || sceneView == nullptr
			|| context.params->visibilityInputs == nullptr || !context.params->visibilityInputs->usePersistentCullingObjects
			|| sceneView->shadowPackedMeshes == nullptr || sceneView->shadowPackedMeshCount == 0
			|| sceneView->shadowPackedVertexBuffer.isNull() || sceneView->shadowPackedIndexBuffer.isNull()
			|| view.csmResources == nullptr
			|| view.atlasImage.isNull() || view.atlasView.isNull()
			|| context.passBindings == nullptr)
		{
			return;
		}
		// A314: camera/material tables are frame bindings, not renderer getters.
		const PassBindings& bindings = *context.passBindings;

		const CSMShadowResources& csm = *view.csmResources;
		const shaderio::ShadowUniforms* shadowData = csm.getShadowUniformsData();
		if (shadowData == nullptr)
		{
			return;
		}

		const PipelineHandle shadowPipeline = view.shadowPipeline;
		if (shadowPipeline.isNull())
		{
			return;
		}

		const CSMShadowResources::FrameData& csmFrameData = csm.getFrameData();
		const rhi::Extent2D atlasFullExtent = view.atlasExtent;
		const uint32_t tileSize = std::max(1u, view.tileSize);
		const uint32_t tilesX = atlasFullExtent.width / tileSize;
		const uint32_t tilesY = atlasFullExtent.height / tileSize;
		const uint32_t tileCapacity = tilesX * tilesY;
		const uint32_t cascadeCount = std::min({csm.getCascadeCount(), tileCapacity, kMaxCSMCascadeCount});
		if (cascadeCount == 0u)
		{
			return;
		}

		const rhi::ArgumentTableHandle cameraTable = bindings.cameraArgumentTable;
		const rhi::ArgumentTableHandle drawTable = view.drawArgumentTable;
		if (cameraTable.isNull() || drawTable.isNull())
		{
			return;
		}

		const rhi::ArgumentTableHandle materialTable = bindings.materialArgumentTable;
		if (materialTable.isNull())
		{
			return;
		}

		const rhi::BufferHandle vertexBufferRHI = view.shadowPackedVertexBuffer;
		const rhi::BufferHandle indexBufferRHI = view.shadowPackedIndexBuffer;
		if (vertexBufferRHI.isNull() || indexBufferRHI.isNull())
		{
			return;
		}

		context.commandBuffer->beginEvent("GPUDrivenShadowAtlas");
		const rhi::DepthTargetDesc depthTarget{
			.texture = view.atlasImage,
			.view = view.atlasView,
			.state = rhi::ResourceState::DepthStencilAttachment,
			.loadOp = rhi::LoadOp::clear,
			.storeOp = rhi::StoreOp::store,
			.clearValue = {0.0f, 0},
		};
		const rhi::Extent2D atlasExtent{atlasFullExtent.width, atlasFullExtent.height};
		rhi::RenderEncoder* enc = context.commandBuffer->beginRenderPass(rhi::RenderPassDesc{
			.renderArea = {{0, 0}, atlasExtent},
			.colorTargets = {},
			.depthTarget = &depthTarget,
		});

		enc->setPipeline(shadowPipeline);
		enc->setArgumentTable(rhi::ShaderStage::fragment, shaderio::LSetTextures, materialTable);
		enc->setArgumentTable(rhi::ShaderStage::allGraphics, shaderio::LSetDraw, drawTable);

		constexpr uint64_t vertexOffset = 0;
		enc->bindVertexBuffer(0, vertexBufferRHI, vertexOffset);
		enc->bindIndexBuffer(indexBufferRHI, 0, rhi::IndexFormat::uint32);

		for (uint32_t cascadeIndex = 0; cascadeIndex < cascadeCount; ++cascadeIndex)
		{
			const uint32_t tileX = cascadeIndex % tilesX;
			const uint32_t tileY = cascadeIndex / tilesX;
			const int32_t viewportX = static_cast<int32_t>(tileX * tileSize);
			const int32_t viewportY = static_cast<int32_t>(tileY * tileSize);
			const rhi::Extent2D tileExtent{tileSize, tileSize};
			enc->setViewport(rhi::Viewport{
				static_cast<float>(viewportX),
				static_cast<float>(viewportY),
				static_cast<float>(tileSize),
				static_cast<float>(tileSize),
				0.0f,
				1.0f
			});
			enc->setScissor(rhi::Rect2D{{viewportX, viewportY}, tileExtent});

			const TransientAllocator::Allocation cameraAlloc =
				context.transientAllocator->allocate(sizeof(shaderio::CameraUniforms), 256);
			shaderio::CameraUniforms cascadeCamera{};
			cascadeCamera.viewProjection = shadowData->cascadeViewProjection[cascadeIndex];
			cascadeCamera.projection = cascadeCamera.viewProjection;
			cascadeCamera.view = glm::mat4(1.0f);
			cascadeCamera.inverseViewProjection = glm::inverse(cascadeCamera.viewProjection);
			cascadeCamera.prevView = cascadeCamera.view;
			cascadeCamera.prevProjection = cascadeCamera.projection;
			cascadeCamera.prevViewProjection = cascadeCamera.viewProjection;
			cascadeCamera.unjitteredViewProjection = cascadeCamera.viewProjection;
			cascadeCamera.unjitteredInverseViewProjection = cascadeCamera.inverseViewProjection;
			cascadeCamera.prevUnjitteredViewProjection = cascadeCamera.viewProjection;
			cascadeCamera.prevJitteredViewProjection = cascadeCamera.viewProjection;
			cascadeCamera.cameraPosition = glm::vec3(0.0f);
			const float casterNormalBias = std::max(context.params->lightSettings.normalBias, 0.0f);
			const glm::vec3 dirToLight = -csmFrameData.lightDirection;
			cascadeCamera.shadowConstantBias = 0.0f; // Receiver depth bias is applied once in LightPass.
			cascadeCamera.shadowDirectionAndSlopeBias = glm::vec4(dirToLight, casterNormalBias);
			std::memcpy(cameraAlloc.cpuPtr, &cascadeCamera, sizeof(cascadeCamera));
			context.transientAllocator->flushAllocation(cameraAlloc, sizeof(cascadeCamera));

			enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, {}, cameraAlloc.offset,
			                      0);
			enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, {}, 0, 0);
			enc->setArgumentTable(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, cameraTable);

			for (uint32_t meshIndex = 0; meshIndex < sceneView->shadowPackedMeshCount; ++meshIndex)
			{
				const ShadowPackedMesh& packedMesh = sceneView->shadowPackedMeshes[meshIndex];
				enc->drawIndexed(rhi::DrawIndexedDesc{
					.indexCount = packedMesh.indexCount,
					.instanceCount = 1,
					.firstIndex = packedMesh.firstIndex,
					.vertexOffset = packedMesh.vertexOffset,
					.firstInstance = meshIndex,
				});
			}
		}

		context.commandBuffer->endEncoding();
		setAllocatedTiles(cascadeCount);
		context.produced();
		context.commandBuffer->endEvent();
	}
} // namespace demo
