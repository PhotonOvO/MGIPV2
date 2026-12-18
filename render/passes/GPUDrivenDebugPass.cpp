#include "GPUDrivenDebugPass.h"

#include "../ArgumentTables.h"
#include "../PassBindings.h"
#include "../RenderTypes.h"
#include "../VisibilityFrame.h"

#include <array>
#include <cstring>
#include <span>

namespace demo
{
	namespace
	{
		constexpr uint32_t kDebugCullSegmentCount = 24u;
	} // namespace

	GPUDrivenDebugPass::GPUDrivenDebugPass(Bindings bindings)
		: m_bindings(bindings)
	{
	}

	PassNode::HandleSlice<PassResourceDependency> GPUDrivenDebugPass::getDependencies() const
	{
		static const std::array<PassResourceDependency, 3> dependencies = {
			PassResourceDependency::buffer(kPassGPUCullObjectBufferHandle, ResourceAccess::read,
			                               rhi::StageFlags::vertexShader, rhi::HazardFlags::bufferWrites).required(false),
			PassResourceDependency::buffer(kPassGPUCullResultBufferHandle, ResourceAccess::read,
			                               rhi::StageFlags::vertexShader, rhi::HazardFlags::bufferWrites).optional(),
			PassResourceDependency::texture(kPassOutputHandle, ResourceAccess::write, rhi::StageFlags::rasterColorOut, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ColorAttachment).required(),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	void GPUDrivenDebugPass::execute(const PassContext& context) const
	{
		if (context.commandBuffer != nullptr && context.params != nullptr && context.transientAllocator != nullptr)
		{
			// renderDebugOverlay(context);
		}
	}

	void GPUDrivenDebugPass::renderDebugOverlay(const PassContext& context) const
	{
		if (context.params == nullptr || context.transientAllocator == nullptr || !context.params->debugOptions.enabled
			|| context.passBindings == nullptr || m_visibility == nullptr
			|| context.params->visibilityInputs == nullptr)
		{
			return;
		}

		const uint32_t safeObjectCount = m_visibility->objectCount;
		const GPUDrivenFrameTargets* frameTargets = context.params->frameTargets;
		if (frameTargets == nullptr)
		{
			return;
		}

		const std::span<const shaderio::DebugLineVertex> debugVertices = m_bindings.debugLineVertices;
		// Debug pass only; not on draw-heavy recording path.
		const bool hasLineDebug = !debugVertices.empty();
		const bool hasGPUCullingDebug =
			context.params->debugOptions.showGPUCullingOverlay && safeObjectCount > 0u
			&& !m_visibility->debugPipeline.isNull()
			&& context.params->visibilityInputs->gpuCullObjectBufferAddress.isValid()
			&& m_visibility->resultBufferAddress.isValid();
		if (!hasLineDebug && !hasGPUCullingDebug)
		{
			return;
		}

		if (context.commandBuffer == nullptr)
		{
			return;
		}

		context.commandBuffer->beginEvent("GPUDrivenDebug");

		const rhi::Extent2D extent{frameTargets->surface.sceneDepthExtent.width, frameTargets->surface.sceneDepthExtent.height};
		rhi::RenderTargetDesc colorTarget{
			.texture = {},
			.view = frameTargets->surface.outputView,
			.state = rhi::ResourceState::ColorAttachment,
			.loadOp = rhi::LoadOp::load,
			.storeOp = rhi::StoreOp::store,
			.clearColor = {0.0f, 0.0f, 0.0f, 1.0f},
		};

		rhi::RenderEncoder* enc = context.commandBuffer->beginRenderPass(rhi::RenderPassDesc{
			.renderArea = {{0, 0}, extent},
			.colorTargets = std::span{&colorTarget, 1},
			.depthTarget = nullptr,
		});
		enc->setViewport(
			rhi::Viewport{0.0f, 0.0f, static_cast<float>(extent.width), static_cast<float>(extent.height), 0.0f, 1.0f});
		enc->setScissor(rhi::Rect2D{{0, 0}, extent});

		const PipelineHandle debugPipeline = m_bindings.debugPipeline;
		const PipelineHandle gpuCullingDebugPipeline = m_visibility->debugPipeline;
		if ((hasLineDebug && debugPipeline.isNull()) || (hasGPUCullingDebug && gpuCullingDebugPipeline.isNull()))
		{
			context.commandBuffer->endEncoding();
			context.commandBuffer->endEvent();
			return;
		}

		if (!context.cameraAllocValid)
		{
			context.commandBuffer->endEncoding();
			context.commandBuffer->endEvent();
			return;
		}

		const TransientAllocator::Allocation& cameraAlloc = context.cameraAlloc;
		// A314: binding environment comes from the frame, not from renderer getters.
		const rhi::ArgumentTableHandle cameraArgumentTable = context.passBindings->cameraArgumentTable;
		const rhi::BufferHandle transientBuffer = context.transientAllocator->getBufferHandle();
		if (hasLineDebug && transientBuffer.isNull())
		{
			context.commandBuffer->endEncoding();
			context.commandBuffer->endEvent();
			return;
		}

		if (hasLineDebug)
		{
			enc->setPipeline(debugPipeline);
			if (!cameraArgumentTable.isNull())
			{
				enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, transientBuffer,
				                      cameraAlloc.offset, 0);
				enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, transientBuffer, 0,
				                      0);
				enc->setArgumentTable(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, cameraArgumentTable);
			}

			const uint32_t vertexDataSize = static_cast<uint32_t>(debugVertices.size() * sizeof(
				shaderio::DebugLineVertex));
			const TransientAllocator::Allocation vertexAlloc =
				context.transientAllocator->allocate(vertexDataSize, alignof(shaderio::DebugLineVertex));
			std::memcpy(vertexAlloc.cpuPtr, debugVertices.data(), vertexDataSize);
			context.transientAllocator->flushAllocation(vertexAlloc, vertexDataSize);

			const uint64_t vertexOffset = vertexAlloc.offset;
			enc->bindVertexBuffer(0, transientBuffer, vertexOffset);
			enc->draw(rhi::DrawDesc{
				.vertexCount = static_cast<uint32_t>(debugVertices.size()), .instanceCount = 1, .firstVertex = 0,
				.firstInstance = 0
			});
		}

		if (hasGPUCullingDebug)
		{
			enc->setPipeline(gpuCullingDebugPipeline);
			if (!cameraArgumentTable.isNull())
			{
				enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, transientBuffer,
				                      cameraAlloc.offset, 0);
				enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, transientBuffer, 0,
				                      0);
				enc->setArgumentTable(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, cameraArgumentTable);
			}

			const shaderio::PushConstantGPUCullDebug pushValues{
				.objectBufferAddress = context.params->visibilityInputs->gpuCullObjectBufferAddress.value,
				.resultBufferAddress = m_visibility->resultBufferAddress.value,
				.objectCount = safeObjectCount,
				.segmentCount = kDebugCullSegmentCount,
				._padding0 = 0u,
				._padding1 = 0u,
			};
			enc->setRootConstants(rhi::ShaderStage::vertex, kPrimaryRootConstantsSlot, std::as_bytes(std::span{&pushValues, 1}));
			enc->draw(rhi::DrawDesc{
				.vertexCount = pushValues.segmentCount * 2u * 3u, .instanceCount = pushValues.objectCount,
				.firstVertex = 0, .firstInstance = 0
			});
		}

		context.commandBuffer->endEncoding();
		context.produced();
		context.commandBuffer->endEvent();
	}
} // namespace demo
