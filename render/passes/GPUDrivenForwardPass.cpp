#include "GPUDrivenForwardPass.h"

#include "../ArgumentTables.h"
#include "../DrawStreamRecorder.h"
#include "../PassBindings.h"
#include "../RenderTypes.h"
#include "../VisibilityFrame.h"
#include "../../shaders/shader_io.h"

#include <array>
#include <cstddef>
#include <span>
#include <utility>

namespace demo
{
	GPUDrivenForwardPass::GPUDrivenForwardPass(Bindings bindings)
		: m_bindings(std::move(bindings))
	{
	}

	PassNode::HandleSlice<PassResourceDependency> GPUDrivenForwardPass::getDependencies() const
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

	void GPUDrivenForwardPass::execute(const PassContext& context) const
	{
		if (context.params == nullptr || context.transientAllocator == nullptr
			|| context.commandBuffer == nullptr
			|| context.passBindings == nullptr || m_visibility == nullptr)
		{
			context.skip();
			return;
		}
		// A314: binding environment comes from the frame, not from renderer getters.
		const PassBindings& bindings = *context.passBindings;
		const VisibilityFrameData& visibility = *m_visibility;

		context.commandBuffer->beginEvent("GPUDrivenForwardPass");

		const GPUDrivenFrameTargets* frameTargets = context.params->frameTargets;
		if (frameTargets == nullptr || frameTargets->surface.sceneDepthView.isNull() || frameTargets->surface.sceneColorHdrView.isNull())
		{
			context.commandBuffer->endEvent();
			context.skip();
			return;
		}

		const rhi::TextureViewHandle outputImageView = frameTargets->surface.sceneColorHdrView;
		const rhi::Extent2D renderExtent = frameTargets->surface.sceneDepthExtent;
		if (outputImageView.isNull() || renderExtent.width == 0 || renderExtent.height == 0)
		{
			context.commandBuffer->endEvent();
			context.skip();
			return;
		}

		const uint32_t objectCount = visibility.cullingObjectCount;
		const rhi::BufferHandle indirectBuffer = visibility.indirectBufferRHI;
		const rhi::BufferHandle countBuffer = visibility.drawCountBufferRHI;
		if (objectCount == 0 || indirectBuffer.isNull() || countBuffer.isNull())
		{
			context.commandBuffer->endEvent();
			context.skip();
			return;
		}

		rhi::RenderTargetDesc colorTarget{
			.texture = {},
			.view = outputImageView,
			.state = rhi::ResourceState::ColorAttachment,
			.loadOp = rhi::LoadOp::load,
			.storeOp = rhi::StoreOp::store,
		};
		const rhi::DepthTargetDesc depthTarget{
			.texture = {},
			.view = frameTargets->surface.sceneDepthView,
			.state = rhi::ResourceState::DepthStencilReadOnly,
			.loadOp = rhi::LoadOp::load,
			.storeOp = rhi::StoreOp::store,
			.clearValue = {0.0f, 0},
		};

		const PipelineHandle forwardPipeline = m_bindings.draw.pipeline;
		if (forwardPipeline.isNull())
		{
			context.commandBuffer->endEvent();
			context.skip();
			return;
		}

		if (!context.cameraAllocValid)
		{
			context.commandBuffer->endEvent();
			context.skip();
			return;
		}

		const TransientAllocator::Allocation& cameraAlloc = context.cameraAlloc;
		const rhi::ArgumentTableHandle cameraTable = bindings.cameraArgumentTable;

		const rhi::ArgumentTableHandle drawTable = m_bindings.draw.drawArgumentTable;
		if (drawTable.isNull())
		{
			context.commandBuffer->endEvent();
			context.skip();
			return;
		}

		const uint32_t transparentCapacity = m_bindings.draw.transparentCapacity;
		if (transparentCapacity == 0u)
		{
			context.commandBuffer->endEvent();
			context.skip();
			return;
		}

		const uint32_t opaqueCapacity = m_bindings.draw.opaqueCapacity;
		const uint32_t alphaCapacity = m_bindings.draw.alphaCapacity;
		const uint32_t totalPersistentCapacity = opaqueCapacity + alphaCapacity + transparentCapacity;
		const rhi::BufferHandle forwardIndirectBuffer = m_bindings.ensurePersistentIndirectStream
			? m_bindings.ensurePersistentIndirectStream(context.frameIndex, totalPersistentCapacity)
			: m_bindings.draw.persistentIndirectBuffer;
		const bool transparentPatched =
			!forwardIndirectBuffer.isNull()
			&& static_cast<bool>(m_bindings.dispatchVisibilityPatch)
			&& m_bindings.dispatchVisibilityPatch(*context.commandBuffer,
			                                      context.frameIndex,
			                                      forwardIndirectBuffer,
			                                      0x80000000u,
			                                      opaqueCapacity + alphaCapacity,
			                                      transparentCapacity);
		if (m_bindings.recordVisibilityPatch)
		{
			m_bindings.recordVisibilityPatch(transparentPatched, transparentCapacity, totalPersistentCapacity);
		}
		if (!transparentPatched)
		{
			context.commandBuffer->endEvent();
			context.skip();
			return;
		}

		const rhi::BufferHandle vertexBuffer = m_bindings.draw.vertexBuffer;
		const rhi::BufferHandle indexBuffer = m_bindings.draw.indexBuffer;
		const uint32_t indirectCommandStride = visibility.indirectCommandStride;
		const uint64_t transparentCommandOffset =
			static_cast<uint64_t>(opaqueCapacity + alphaCapacity) * indirectCommandStride;
		const rhi::DrawIndirectCountDesc transparentDraw{
			.argsBuffer = forwardIndirectBuffer,
			.argsOffset = transparentCommandOffset,
			.countBuffer = countBuffer,
			.countBufferOffset = offsetof(shaderio::GPUCullDrawCounts, transparentCount),
			.maxDrawCount = transparentCapacity,
			.stride = indirectCommandStride,
		};
		const bool drawReady = m_bindings.draw.hasRepresentativeMesh && !vertexBuffer.isNull() && !indexBuffer.isNull();
		if (drawReady)
		{
			context.commandBuffer->prepareIndexedIndirectCount(rhi::PrepareIndexedIndirectCountDesc{
				.draw = transparentDraw,
				.indexBuffer = indexBuffer,
				.indexBufferOffset = 0,
				.indexFormat = rhi::IndexFormat::uint32,
				.topology = rhi::PrimitiveTopology::triangleList,
			});
		}

		const rhi::RenderPassDesc passDesc{
			.renderArea = {{0, 0}, renderExtent},
			.colorTargets = std::span{&colorTarget, 1},
			.depthTarget = &depthTarget,
		};
		rhi::RenderEncoder* enc = context.commandBuffer->beginRenderPass(passDesc);
		enc->setViewport(rhi::Viewport{
			0.0f, 0.0f, static_cast<float>(renderExtent.width), static_cast<float>(renderExtent.height), 0.0f, 1.0f
		});
		enc->setScissor(rhi::Rect2D{{0, 0}, renderExtent});

		// Pipeline + descriptor binds reordered after beginRenderPass (RenderEncoder owns them).
		enc->setPipeline(forwardPipeline);
		const rhi::ArgumentTableHandle materialTable = bindings.materialArgumentTable;
		enc->setArgumentTable(rhi::ShaderStage::fragment, shaderio::LSetTextures, materialTable);
		if (!cameraTable.isNull())
		{
			enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, {}, cameraAlloc.offset,
			                      0);
			enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, {}, 0, 0);
			enc->setArgumentTable(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, cameraTable);
		}
		enc->setArgumentTable(rhi::ShaderStage::allGraphics, shaderio::LSetDraw, drawTable);

		if (drawReady)
		{
			enc->bindVertexBuffer(0, vertexBuffer, 0);
			enc->bindIndexBuffer(indexBuffer, 0, rhi::IndexFormat::uint32);

			// Transparent pass uses the current-frame persistent indirect stream + culling counts.
			DrawStreamRecorder::recordIndexedIndirectCount(*enc, transparentDraw);
		}

		context.commandBuffer->endEncoding();
		context.produced();
		context.commandBuffer->endEvent();
	}
} // namespace demo
