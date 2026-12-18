#include "GPUDrivenGBufferPass.h"
#include "../RenderScope.h"

#include "../ArgumentTables.h"
#include "../DrawStreamRecorder.h"
#include "../PassBindings.h"
#include "../RenderTypes.h"
#include "../ShaderInterop.h"
#include "../VisibilityFrame.h"
#include "../scene/MeshRecord.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <utility>

namespace demo
{
	GPUDrivenGBufferPass::GPUDrivenGBufferPass(Bindings bindings)
		: m_bindings(std::move(bindings))
	{
	}

	PassNode::HandleSlice<PassResourceDependency> GPUDrivenGBufferPass::getDependencies() const
	{
		static const std::array<PassResourceDependency, 7> dependencies = {
			PassResourceDependency::buffer(kPassVertexBufferHandle, ResourceAccess::read, rhi::StageFlags::vertexShader, rhi::HazardFlags::bufferWrites).optional(),
			// Transaction draws use per-mesh geometry and no indirect command stream.
			PassResourceDependency::buffer(kPassGPUCullIndirectBufferHandle, ResourceAccess::read,
				rhi::StageFlags::commandInput, rhi::HazardFlags::drawArguments).optional(),
			PassResourceDependency::buffer(kPassGPUCullDrawCountHandle, ResourceAccess::read,
				rhi::StageFlags::commandInput, rhi::HazardFlags::drawArguments).optional(),
			PassResourceDependency::texture(kPassGBuffer0Handle, ResourceAccess::write, rhi::StageFlags::rasterColorOut, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ColorAttachment).required(),
			PassResourceDependency::texture(kPassGBuffer1Handle, ResourceAccess::write, rhi::StageFlags::rasterColorOut, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ColorAttachment).required(),
			PassResourceDependency::texture(kPassGBuffer2Handle, ResourceAccess::write, rhi::StageFlags::rasterColorOut, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ColorAttachment).required(),
			PassResourceDependency::texture(kPassSceneDepthHandle, ResourceAccess::write, rhi::StageFlags::rasterDepthOut, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::DepthStencilAttachment).required(),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	bool GPUDrivenGBufferPass::shouldRecord(const PassContext& context) const
	{
		if (!context.commandBuffer || !context.transientAllocator || !context.passBindings || !m_visibility
			|| !context.params || !context.params->frameTargets) return false;
		const auto& surface = context.params->frameTargets->surface;
		for (uint32_t i = 0; i < kPackedGBufferTargetCount; ++i)
			if (surface.gbufferViews[i].isNull()) return false;
		return !surface.sceneDepthView.isNull() && surface.sceneDepthExtent.width && surface.sceneDepthExtent.height;
	}

	void GPUDrivenGBufferPass::execute(const PassContext& context) const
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
		const GBufferPassView& view = m_bindings.view;

		context.commandBuffer->beginEvent("GPUDrivenGBufferPass");

		const GPUDrivenFrameTargets* frameTargets = context.params->frameTargets;
		if (frameTargets == nullptr || frameTargets->surface.sceneDepthView.isNull())
		{
			context.commandBuffer->endEvent();
			return;
		}
		const rhi::Extent2D extent = {frameTargets->surface.sceneDepthExtent.width, frameTargets->surface.sceneDepthExtent.height};

		std::array<rhi::RenderTargetDesc, kPackedGBufferTargetCount> colorTargets{};
		for (uint32_t i = 0; i < kPackedGBufferTargetCount; ++i)
		{
			colorTargets[i] = {
				.texture = {},
				.view = frameTargets->surface.gbufferViews[i],
				.state = rhi::ResourceState::ColorAttachment,
				.loadOp = rhi::LoadOp::clear,
				.storeOp = rhi::StoreOp::store,
				.clearColor = {0.0f, 0.0f, 0.0f, 0.0f},
			};
		}

		// The previous-visible depth prepass is only a bootstrap for the Hi-Z/culling
		// passes that have already completed. Rebuild the final scene depth from the
		// authoritative current-visible stream so GBuffer and lighting consume the same
		// pose/visibility set. Clearing to 0 is the reverse-Z far value and prevents stale
		// bootstrap depth from rejecting newly exposed current-visible surfaces.
		const rhi::DepthTargetDesc depthTarget{
			.texture = {},
			.view = frameTargets->surface.sceneDepthView,
			.state = rhi::ResourceState::DepthStencilAttachment,
			.loadOp = rhi::LoadOp::clear,
			.storeOp = rhi::StoreOp::store,
			.clearValue = {0.0f, 0},
		};

		const uint32_t currentIndirectObjectCount = visibility.cullingObjectCount;
		const rhi::BufferHandle currentRawIndirectBuffer = visibility.indirectBufferRHI;
		const rhi::BufferHandle currentRawCountBuffer = visibility.drawCountBufferRHI;
		// Keep this predicate aligned with GPUDrivenCullingPass::execute. Publishing
		// is CPU metadata for the next frame, so it is valid only when this command
		// buffer actually records the current topology's culling dispatch.
		const bool currentRawCullingProduced =
			context.params->cameraUniforms != nullptr
			&& !visibility.cullingPipeline.isNull()
			&& !visibility.cullingArgumentTable.isNull()
			&& currentIndirectObjectCount > 0u
			&& !currentRawIndirectBuffer.isNull()
			&& !currentRawCountBuffer.isNull();
		if (currentRawCullingProduced && m_bindings.publishRawCullingBootstrap)
		{
			m_bindings.publishRawCullingBootstrap(context.frameIndex, currentIndirectObjectCount);
		}
		// GPU culling already compacts opaque and alpha commands into the N and 2N
		// partitions. Material-order sorting has no correctness value for these passes;
		// only transparent draws retain the sorted visibility-patch path.
		const bool useCurrentRawStream = currentRawCullingProduced;
		if (m_bindings.recordRawVisibilitySource)
		{
			m_bindings.recordRawVisibilitySource(useCurrentRawStream, currentIndirectObjectCount);
		}

		bool drawReady = false;
		bool directDrawReady = view.directDraws.active && context.cameraAllocValid;
		rhi::BufferHandle vertexBuffer{};
		rhi::BufferHandle indexBuffer{};
		rhi::ArgumentTableHandle cameraTable{};
		rhi::ArgumentTableHandle mdiDrawTable{};
		rhi::DrawIndirectCountDesc opaqueDraw{};
		rhi::DrawIndirectCountDesc alphaDraw{};
		if (context.cameraAllocValid)
		{
			const rhi::BufferHandle indirectBuffer =
				useCurrentRawStream ? currentRawIndirectBuffer : rhi::BufferHandle{};
			const rhi::BufferHandle countBuffer =
				useCurrentRawStream ? currentRawCountBuffer : rhi::BufferHandle{};
			const uint32_t indirectCommandStride = visibility.indirectCommandStride;
			cameraTable = bindings.cameraArgumentTable;
			const rhi::ArgumentTableHandle drawTable = bindings.drawArgumentTable;
			mdiDrawTable = view.mdiDrawArgumentTable;
			if (!indirectBuffer.isNull() && !countBuffer.isNull() && !drawTable.isNull() && !mdiDrawTable.isNull())
			{
				vertexBuffer = view.vertexBuffer;
				indexBuffer = view.indexBuffer;
				if (!directDrawReady && view.hasRepresentativeMesh && !vertexBuffer.isNull() && !indexBuffer.isNull())
				{
					const uint64_t opaqueCommandOffset =
						static_cast<uint64_t>(currentIndirectObjectCount) * indirectCommandStride;
					const uint64_t alphaCommandOffset = opaqueCommandOffset * 2u;
					opaqueDraw = rhi::DrawIndirectCountDesc{
						.argsBuffer = indirectBuffer,
						.argsOffset = opaqueCommandOffset,
						.countBuffer = countBuffer,
						.countBufferOffset = offsetof(shaderio::GPUCullDrawCounts, opaqueCount),
						.maxDrawCount = currentIndirectObjectCount,
						.stride = indirectCommandStride,
					};
					alphaDraw = rhi::DrawIndirectCountDesc{
						.argsBuffer = indirectBuffer,
						.argsOffset = alphaCommandOffset,
						.countBuffer = countBuffer,
						.countBufferOffset = offsetof(shaderio::GPUCullDrawCounts, alphaTestCount),
						.maxDrawCount = currentIndirectObjectCount,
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

		const rhi::RenderPassDesc passDesc{
			.renderArea = {{0, 0}, extent},
			.colorTargets = colorTargets,
			.depthTarget = &depthTarget,
		};
		RenderScope scope(*context.commandBuffer, passDesc);
		const auto drawPhase = [&](rhi::RenderEncoder& encoder, bool alphaTest)
		{
			auto* enc = &encoder;
			enc->setViewport(rhi::Viewport{
				0.0f, 0.0f, static_cast<float>(extent.width), static_cast<float>(extent.height), 0.0f, 1.0f
			});
			enc->setScissor(rhi::Rect2D{{0, 0}, extent});
			if (directDrawReady)
			{
				const rhi::ArgumentTableHandle directCameraTable = bindings.cameraArgumentTable;
				const rhi::ArgumentTableHandle drawTable = bindings.drawArgumentTable;
				const TransientAllocator::Allocation& cameraAlloc = context.cameraAlloc;
				const SceneTransactionDirectDrawView& directDraws = view.directDraws;
				const rhi::BufferHandle transientBuffer = context.transientAllocator->getBufferHandle();
				const rhi::ArgumentTableHandle materialTable = bindings.materialArgumentTable;
				const auto recordDirectDraws = [&](std::span<const uint32_t> indices,
				                                   PipelineHandle pipeline)
				{
					if (pipeline.isNull() || materialTable.isNull() || directCameraTable.isNull() ||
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
					                      kSceneDynamicBufferTableSlot, directCameraTable);
					rhi::BufferHandle boundVertexBuffer{};
					std::uint64_t boundVertexOffset = 0u;
					rhi::BufferHandle boundIndexBuffer{};
					std::uint64_t boundIndexOffset = 0u;
					m_directStream.clear();
					m_directMeshes.clear();
					m_directMeshes.reserve(indices.size());
					m_directStream.setPipeline(pipeline);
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
						m_directMeshes.push_back(mesh);
						m_directStream.setDynamicOffset(drawAlloc.offset);
						m_directStream.drawIndexed(mesh->indexCount, 1u, mesh->firstIndex, mesh->vertexOffset, 0u);
					}
					std::size_t ordinal = 0;
					const bool decoded = DrawStreamDecoder{}.forEachDecodedDraw(m_directStream.entries(),
						[&](const DrawStreamDecoder::DecodedDraw& draw)
					{
						const MeshRecord* mesh = m_directMeshes.at(ordinal++);
						enc->setDynamicBuffer(rhi::ShaderStage::allGraphics,
						                      shaderio::LSetDraw, transientBuffer,
						                      draw.state.dynamicOffset, 0u);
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
							.indexCount = draw.indexCount,
							.instanceCount = draw.instanceCount,
							.firstIndex = draw.firstIndex,
							.vertexOffset = draw.vertexOffsetIndexed,
							.firstInstance = draw.firstInstance,
						});
						if (context.recordingStats)
							++context.recordingStats->gbufferDirectDraws;
					});
					if (!decoded || ordinal != m_directMeshes.size())
						throw std::logic_error("Invalid GBuffer CPU draw stream");
					m_directMeshes.clear();
				};
				if (alphaTest) recordDirectDraws(directDraws.alphaTestDrawIndices, view.alphaTestPipeline);
				else recordDirectDraws(directDraws.opaqueDrawIndices, view.opaquePipeline);
			}
			else if (drawReady)
			{
				enc->setPipeline(alphaTest ? view.alphaTestMDIPipeline : view.opaqueMDIPipeline);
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
				DrawStreamRecorder::recordIndexedIndirectCount(*enc, alphaTest ? alphaDraw : opaqueDraw);
				if (context.recordingStats)
					context.recordingStats->gbufferIndirectLimit = currentIndirectObjectCount;
			}
		};
		scope.phase([&](rhi::RenderEncoder& encoder) { drawPhase(encoder, false); });
		scope.phase([&](rhi::RenderEncoder& encoder) { drawPhase(encoder, true); });
		scope.end();
		// All MRTs and reverse-Z depth were cleared even for an empty draw list.
		context.produced();


		context.commandBuffer->endEvent();
	}
} // namespace demo
