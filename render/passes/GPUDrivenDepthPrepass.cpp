#include "GPUDrivenDepthPrepass.h"

#include "../ArgumentTables.h"
#include "../DrawStreamRecorder.h"
#include "../PassBindings.h"
#include "../RenderTypes.h"
#include "../ShaderInterop.h"
#include "../VisibilityFrame.h"
#include "../VisibilityResources.h"
#include "../scene/MeshRecord.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>

namespace demo
{
	GPUDrivenDepthPrepass::GPUDrivenDepthPrepass(Bindings bindings)
		: m_bindings(std::move(bindings))
	{
	}

	PassNode::HandleSlice<PassResourceDependency> GPUDrivenDepthPrepass::getDependencies() const
	{
		static const std::array<PassResourceDependency, 2> dependencies = {
			PassResourceDependency::buffer(kPassVertexBufferHandle, ResourceAccess::read, rhi::StageFlags::vertexShader, rhi::HazardFlags::bufferWrites).optional(),
			PassResourceDependency::texture(kPassSceneDepthHandle, ResourceAccess::write, rhi::StageFlags::rasterDepthOut, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::DepthStencilAttachment).required(),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	bool GPUDrivenDepthPrepass::shouldRecord(const PassContext& context) const
	{
		return context.commandBuffer && context.transientAllocator && context.passBindings && m_visibility
			&& context.params && context.params->frameTargets
			&& !context.params->frameTargets->surface.sceneDepthView.isNull();
	}

	void GPUDrivenDepthPrepass::execute(const PassContext& context) const
	{
		if (context.params == nullptr || context.transientAllocator == nullptr
			|| context.commandBuffer == nullptr
			|| context.passBindings == nullptr || m_visibility == nullptr)
		{
			return;
		}
		// A314: binding environment comes from the frame, not from renderer getters.
		const PassBindings& bindings = *context.passBindings;
		const VisibilityFrameData& visibility = *m_visibility;
		const DepthPrepassView& view = m_bindings.view;

		context.commandBuffer->beginEvent("GPUDrivenDepthPrepass");

		const GPUDrivenFrameTargets* frameTargets = context.params->frameTargets;
		if (frameTargets == nullptr || frameTargets->surface.sceneDepthView.isNull())
		{
			context.commandBuffer->endEvent();
			return;
		}
		const rhi::Extent2D extent = frameTargets->surface.sceneDepthExtent;

		const rhi::DepthTargetDesc depthTarget{
			.texture = {},
			.view = frameTargets->surface.sceneDepthView,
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

		bool drawReady = false;
		bool directDrawReady = false;
		rhi::BufferHandle vertexBuffer{};
		rhi::BufferHandle indexBuffer{};
		rhi::ArgumentTableHandle cameraTable{};
		rhi::ArgumentTableHandle mdiDrawTable{};
		rhi::ArgumentTableHandle drawTable{};
		rhi::DrawIndirectCountDesc opaqueDraw{};
		rhi::DrawIndirectCountDesc alphaDraw{};
		if (context.cameraAllocValid)
		{
			cameraTable = bindings.cameraArgumentTable;
			drawTable = bindings.drawArgumentTable;

			directDrawReady = view.directDraws.active;
			uint32_t previousIndirectObjectCount = 0u;
			uint32_t previousFrameIndex = 0u;
			bool previousRawBootstrapValid = false;
			if (!directDrawReady && view.visibilityResources != nullptr
				&& view.frameSlotCount > 0u && context.frameIndex < view.frameSlotCount
				&& view.visibilityResources->bootstrap.rawSlots() == view.frameSlotCount)
			{
				previousFrameIndex = (context.frameIndex + view.frameSlotCount - 1u) % view.frameSlotCount;
				if (view.visibilityResources->bootstrap.previousRaw(previousFrameIndex,
				                                                    view.sceneTopologyVersion,
				                                                    previousIndirectObjectCount)
					&& !view.previousRawIndirectBuffer.isNull()
					&& !view.previousRawCountBuffer.isNull())
				{
					previousRawBootstrapValid = true;
				}
			}
			uint32_t previousOpaqueCapacity = 0u;
			uint32_t previousAlphaCapacity = 0u;
			const bool previousSortedBootstrapValid =
				!directDrawReady
				&& previousRawBootstrapValid
				&& view.visibilityResources != nullptr
				&& view.visibilityResources->bootstrap.previousSorted(previousFrameIndex,
				                                                      view.sceneTopologyVersion,
				                                                      previousOpaqueCapacity,
				                                                      previousAlphaCapacity);
			const rhi::BufferHandle previousBootstrapIndirectBuffer = previousSortedBootstrapValid
				                                                          ? view.previousSortedIndirectBuffer
				                                                          : rhi::BufferHandle{};
			const rhi::BufferHandle indirectBuffer = !previousBootstrapIndirectBuffer.isNull()
				                                         ? previousBootstrapIndirectBuffer
				                                         : (previousRawBootstrapValid
					                                            ? view.previousRawIndirectBuffer
					                                            : rhi::BufferHandle{});
			const rhi::BufferHandle countBuffer = previousRawBootstrapValid
				                                      ? view.previousRawCountBuffer
				                                      : rhi::BufferHandle{};
			const uint32_t indirectCommandStride = visibility.indirectCommandStride;
			mdiDrawTable = view.mdiDrawArgumentTable;
			if (!directDrawReady && previousRawBootstrapValid && !indirectBuffer.isNull() && !countBuffer.isNull()
				&& previousIndirectObjectCount > 0u && !drawTable.isNull() && !mdiDrawTable.isNull())
			{
				vertexBuffer = view.vertexBuffer;
				indexBuffer = view.indexBuffer;
				if (view.hasRepresentativeMesh && !vertexBuffer.isNull() && !indexBuffer.isNull())
				{
					const uint64_t opaqueCommandOffset = !previousBootstrapIndirectBuffer.isNull()
						                                     ? 0u
						                                     : static_cast<uint64_t>(previousIndirectObjectCount) *
						                                     indirectCommandStride;
					const uint64_t alphaCommandOffset = !previousBootstrapIndirectBuffer.isNull()
						                                    ? static_cast<uint64_t>(previousOpaqueCapacity) *
						                                    indirectCommandStride
						                                    : opaqueCommandOffset * 2u;
					const uint32_t opaqueMaxDrawCount = !previousBootstrapIndirectBuffer.isNull()
						                                    ? previousOpaqueCapacity
						                                    : previousIndirectObjectCount;
					const uint32_t alphaMaxDrawCount = !previousBootstrapIndirectBuffer.isNull()
						                                   ? previousAlphaCapacity
						                                   : previousIndirectObjectCount;
					if (m_bindings.recordVisibilitySource)
					{
						m_bindings.recordVisibilitySource(true,
						                                  !previousBootstrapIndirectBuffer.isNull(),
						                                  previousIndirectObjectCount,
						                                  opaqueMaxDrawCount,
						                                  alphaMaxDrawCount);
					}

					opaqueDraw = rhi::DrawIndirectCountDesc{
						.argsBuffer = indirectBuffer,
						.argsOffset = opaqueCommandOffset,
						.countBuffer = countBuffer,
						.countBufferOffset = offsetof(shaderio::GPUCullDrawCounts, opaqueCount),
						.maxDrawCount = opaqueMaxDrawCount,
						.stride = indirectCommandStride,
					};
					alphaDraw = rhi::DrawIndirectCountDesc{
						.argsBuffer = indirectBuffer,
						.argsOffset = alphaCommandOffset,
						.countBuffer = countBuffer,
						.countBufferOffset = offsetof(shaderio::GPUCullDrawCounts, alphaTestCount),
						.maxDrawCount = alphaMaxDrawCount,
						.stride = indirectCommandStride,
					};
					context.commandBuffer->prepareIndexedIndirectCount(rhi::PrepareIndexedIndirectCountDesc{
						.draw = opaqueDraw,
						.indexBuffer = indexBuffer,
						.indexBufferOffset = 0,
						.indexFormat = rhi::IndexFormat::uint32,
						.topology = rhi::PrimitiveTopology::triangleList,
					});
					context.commandBuffer->prepareIndexedIndirectCount(rhi::PrepareIndexedIndirectCountDesc{
						.draw = alphaDraw,
						.indexBuffer = indexBuffer,
						.indexBufferOffset = 0,
						.indexFormat = rhi::IndexFormat::uint32,
						.topology = rhi::PrimitiveTopology::triangleList,
					});
					drawReady = true;
				}
			}
		}

		rhi::RenderEncoder* enc = context.commandBuffer->beginRenderPass(passDesc);
		enc->setViewport(rhi::Viewport{
			0.0f, 0.0f, static_cast<float>(extent.width), static_cast<float>(extent.height), 0.0f, 1.0f
		});
		enc->setScissor(rhi::Rect2D{{0, 0}, extent});
		if (directDrawReady)
		{
			const TransientAllocator::Allocation& cameraAlloc = context.cameraAlloc;
			// Transaction generations use private per-mesh buffers. Record a direct
			// depth draw for each occurrence instead of attempting to bind the legacy
			// shared-arena MDI stream.
			const SceneTransactionDirectDrawView& directDraws = view.directDraws;
			const rhi::BufferHandle transientBuffer = context.transientAllocator->getBufferHandle();
			const rhi::ArgumentTableHandle materialTable = bindings.materialArgumentTable;
			const auto recordDirectDepth = [&](std::span<const uint32_t> indices,
			                                  PipelineHandle pipeline)
			{
				if (pipeline.isNull() || materialTable.isNull() || cameraTable.isNull() ||
					drawTable.isNull() || transientBuffer.isNull() ||
					directDraws.drawUniforms == nullptr || !m_bindings.tryGetTransactionMeshForDraw)
				{
					return;
				}
				enc->setPipeline(pipeline);
				enc->setArgumentTable(rhi::ShaderStage::fragment, shaderio::LSetTextures,
				                      materialTable);
				enc->setDynamicBuffer(rhi::ShaderStage::allGraphics,
				                      kSceneDynamicBufferTableSlot, {},
				                      cameraAlloc.offset, 0u);
				enc->setDynamicBuffer(rhi::ShaderStage::allGraphics,
				                      kSceneDynamicBufferTableSlot, {}, 0u, 0u);
				enc->setArgumentTable(rhi::ShaderStage::allGraphics,
				                      kSceneDynamicBufferTableSlot, cameraTable);
				rhi::BufferHandle boundVertexBuffer{};
				std::uint64_t boundVertexOffset = 0u;
				rhi::BufferHandle boundIndexBuffer{};
				std::uint64_t boundIndexOffset = 0u;
				for (const uint32_t drawIndex : indices)
				{
					if (drawIndex >= directDraws.drawRecordCount || drawIndex >= directDraws.drawUniformCount)
					{
						continue;
					}
					const MeshRecord* mesh = m_bindings.tryGetTransactionMeshForDraw(drawIndex);
					if (mesh == nullptr || mesh->vertexBuffer.isNull() ||
						mesh->indexBuffer.isNull() || mesh->indexCount == 0u)
					{
						continue;
					}
					const TransientAllocator::Allocation drawAlloc =
						context.transientAllocator->allocateAndWrite(directDraws.drawUniforms[drawIndex], 256u);
					if (drawAlloc.cpuPtr == nullptr || drawAlloc.handle.isNull())
					{
						continue;
					}
					enc->setDynamicBuffer(rhi::ShaderStage::allGraphics,
					                      shaderio::LSetDraw, transientBuffer,
					                      drawAlloc.offset, 0u);
					enc->setArgumentTable(rhi::ShaderStage::allGraphics,
					                      shaderio::LSetDraw, drawTable);
					if (mesh->vertexBuffer != boundVertexBuffer ||
						mesh->vertexBufferOffset != boundVertexOffset)
					{
						enc->bindVertexBuffer(0u, mesh->vertexBuffer,
						                      mesh->vertexBufferOffset);
						boundVertexBuffer = mesh->vertexBuffer;
						boundVertexOffset = mesh->vertexBufferOffset;
					}
					if (mesh->indexBuffer != boundIndexBuffer ||
						mesh->indexBufferOffset != boundIndexOffset)
					{
						enc->bindIndexBuffer(mesh->indexBuffer,
						                     mesh->indexBufferOffset,
						                     rhi::IndexFormat::uint32);
						boundIndexBuffer = mesh->indexBuffer;
						boundIndexOffset = mesh->indexBufferOffset;
					}
					enc->drawIndexed(rhi::DrawIndexedDesc{
						.indexCount = mesh->indexCount,
						.instanceCount = 1u,
						.firstIndex = mesh->firstIndex,
						.vertexOffset = mesh->vertexOffset,
						.firstInstance = 0u,
					});
				}
			};
			recordDirectDepth(directDraws.opaqueDrawIndices, view.opaquePipeline);
			recordDirectDepth(directDraws.alphaTestDrawIndices, view.alphaTestPipeline);
		}
		else if (drawReady)
		{
			enc->setPipeline(view.opaqueMDIPipeline);
			enc->bindVertexBuffer(0, vertexBuffer, 0);
			enc->bindIndexBuffer(indexBuffer, 0, rhi::IndexFormat::uint32);
			enc->setArgumentTable(rhi::ShaderStage::fragment, shaderio::LSetTextures,
			                      bindings.materialArgumentTable);
			if (!cameraTable.isNull())
			{
				enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, {},
				                      context.cameraAlloc.offset, 0);
				enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, {}, 0, 0);
				enc->setArgumentTable(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, cameraTable);
			}
			enc->setArgumentTable(rhi::ShaderStage::allGraphics, shaderio::LSetDraw, mdiDrawTable);
			DrawStreamRecorder::recordIndexedIndirectCount(*enc, opaqueDraw);

			enc->setPipeline(view.alphaTestMDIPipeline);
			DrawStreamRecorder::recordIndexedIndirectCount(*enc, alphaDraw);
		}

		context.commandBuffer->endEncoding();
		context.produced();
		context.commandBuffer->endEvent();
	}
} // namespace demo
