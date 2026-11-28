#include "RayScheduler.h"

#include "../ArgumentTables.h"
#include "../EmbeddedShaderLibrary.h"
#include "../ShaderInterop.h"
#include "../../shaders/shader_io.h"
#ifdef USE_SLANG
#include "_autogen/rt_reflection_classify.slang.h"
#endif

#include <array>
#include <cstring>
#include <span>

namespace demo
{
	bool RayScheduler::initialize(RenderDevice& renderDevice)
	{
		shutdown(renderDevice);

		const std::array<ArgumentLayoutEntry, 5> entries{{
			{0, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{1, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
			{2, rhi::ShaderStage::compute, rhi::BindlessResourceType::storageBuffer, 1},
			{3, rhi::ShaderStage::compute, rhi::BindlessResourceType::storageBuffer, 1},
			{4, rhi::ShaderStage::compute, rhi::BindlessResourceType::storageTexture, 1},
		}};
		m_classifyLayout = renderDevice.createArgumentLayout(ArgumentLayoutDesc{
			.entries = entries.data(),
			.entryCount = static_cast<uint32_t>(entries.size()),
		});

#ifdef USE_SLANG
		rhi::Device& device = renderDevice.getRHIDevice();
		m_classifyShaderLib = loadEmbeddedSpirvLibrary(
			device, rt_reflection_classify_slang, sizeof(rt_reflection_classify_slang),
			"rt-reflection-classify");
		if (!m_classifyShaderLib.isNull())
		{
			const std::array<rhi::ArgumentLayoutHandle, 1> layouts{{m_classifyLayout}};
			const std::array<rhi::RootBindingDesc, 1> roots{{
				{
					.slot = kPrimaryRootConstantsSlot,
					.kind = rhi::RootBindingKind::constants,
					.visibility = rhi::ShaderStage::compute,
					.size = sizeof(shaderio::GPUDrivenAOPushConstants),
					.alignment = alignof(shaderio::GPUDrivenAOPushConstants),
				},
			}};
			const rhi::PipelineBindingSchemaStorage schema{layouts, roots};
			m_classifyPipeline = device.createComputePipeline(rhi::ComputePipelineDesc{
				.shaderStage = {
					.stage = rhi::ShaderStage::compute,
					.library = m_classifyShaderLib,
					.entryPoint = "kernelClassifyReflectionTiles",
				},
				.bindingSchema = schema.view(),
				.threadgroupSize = {8u, 8u, 1u},
				.specializationVariant = 0x6308u,
			});
		}
#endif
		return !m_classifyPipeline.isNull();
	}

	void RayScheduler::ensureExtent(RenderDevice& renderDevice, rhi::Extent2D traceExtent)
	{
		if (traceExtent.width == 0u || traceExtent.height == 0u)
			return;
		const uint32_t tilesX = (traceExtent.width + 7u) / 8u;
		const uint32_t tilesY = (traceExtent.height + 7u) / 8u;
		const uint32_t requiredTiles = std::max(tilesX * tilesY, 1u);
		if (requiredTiles <= m_tileCapacity && !m_activeTileBuffer.isNull()
			&& !m_indirectArgsBuffer.isNull())
		{
			return;
		}
		destroyBuffers(renderDevice);
		rhi::Device& device = renderDevice.getRHIDevice();

		m_activeTileBuffer = device.createBuffer(rhi::BufferDesc{
			.size = static_cast<uint64_t>(requiredTiles) * sizeof(uint32_t),
			.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::transferDst,
			.memoryUsage = rhi::MemoryUsage::gpuOnly,
			.debugName = "RayScheduler.ActiveReflectionTiles",
			.structuredElementStride = sizeof(uint32_t),
		});
		m_indirectArgsBuffer = device.createBuffer(rhi::BufferDesc{
			.size = 4u * sizeof(uint32_t), // {groupCountX, groupCountY, groupCountZ, totalTiles}
			.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::indirect
				| rhi::BufferUsageFlags::transferDst | rhi::BufferUsageFlags::transferSrc,
			.memoryUsage = rhi::MemoryUsage::gpuOnly,
			.allowIndirectArgument = true,
			.debugName = "RayScheduler.ReflectionIndirectArgs",
			.structuredElementStride = sizeof(uint32_t),
		});
		m_tileCapacity = requiredTiles;
	}

	void RayScheduler::destroyBuffers(RenderDevice& renderDevice)
	{
		rhi::Device& device = renderDevice.getRHIDevice();
		if (!m_activeTileBuffer.isNull()) device.destroyBuffer(m_activeTileBuffer);
		if (!m_indirectArgsBuffer.isNull()) device.destroyBuffer(m_indirectArgsBuffer);
		m_activeTileBuffer = {};
		m_indirectArgsBuffer = {};
		m_tileCapacity = 0u;
	}

	void RayScheduler::shutdown(RenderDevice& renderDevice)
	{
		destroyBuffers(renderDevice);
		rhi::Device& device = renderDevice.getRHIDevice();
		if (!m_classifyPipeline.isNull()) device.destroyPipeline(m_classifyPipeline);
		if (!m_classifyShaderLib.isNull()) device.destroyShaderLibrary(m_classifyShaderLib);
		if (!m_classifyLayout.isNull()) device.destroyArgumentLayout(m_classifyLayout);
		m_classifyPipeline = {};
		m_classifyShaderLib = {};
		m_classifyLayout = {};
	}

	bool RayScheduler::classifyReflectionTiles(RenderDevice& renderDevice,
	                                           const PassContext& context,
	                                           rhi::Extent2D traceExtent,
	                                           float roughnessCutoff,
	                                           rhi::TextureViewHandle gbuffer0View,
	                                           rhi::TextureViewHandle depthView,
	                                           rhi::TextureViewHandle reflectionRawOutView) const
	{
		if (!isReady() || context.commandBuffer == nullptr || context.transientAllocator == nullptr
			|| traceExtent.width == 0u || traceExtent.height == 0u
			|| gbuffer0View.isNull() || depthView.isNull() || reflectionRawOutView.isNull())
		{
			return false;
		}
		const uint32_t tilesX = (traceExtent.width + 7u) / 8u;
		const uint32_t tilesY = (traceExtent.height + 7u) / 8u;
		const uint32_t totalTiles = tilesX * tilesY;
		if (totalTiles > m_tileCapacity)
		{
			return false;
		}

		// Reset indirect dispatch args to {0, 1, 1, totalTiles} on GPU.
		const std::array<uint32_t, 4> resetArgs{0u, 1u, 1u, totalTiles};
		const TransientAllocator::Allocation resetAlloc =
			context.transientAllocator->allocate(sizeof(resetArgs), 16u);
		if (resetAlloc.cpuPtr == nullptr)
			return false;
		std::memcpy(resetAlloc.cpuPtr, resetArgs.data(), sizeof(resetArgs));
		context.transientAllocator->flushAllocation(resetAlloc, sizeof(resetArgs));

		{
			rhi::ComputeEncoder* copyEnc = context.commandBuffer->beginComputePass();
			copyEnc->copyBuffer(context.transientAllocator->getBufferHandle(), resetAlloc.offset,
			                    m_indirectArgsBuffer, 0u, sizeof(resetArgs));
			context.commandBuffer->endEncoding();
			context.commandBuffer->barrier(rhi::StageFlags::transfer, rhi::StageFlags::compute,
			                               rhi::HazardFlags::bufferWrites);
		}

		const std::array<rhi::ArgumentWrite, 5> writes{{
			{.binding = 0, .type = rhi::ArgumentType::sampledTexture, .textureView = gbuffer0View},
			{.binding = 1, .type = rhi::ArgumentType::sampledTexture, .textureView = depthView},
			{.binding = 2, .type = rhi::ArgumentType::storageBuffer, .buffer = m_activeTileBuffer},
			{.binding = 3, .type = rhi::ArgumentType::storageBuffer, .buffer = m_indirectArgsBuffer},
			{.binding = 4, .type = rhi::ArgumentType::storageTexture, .textureView = reflectionRawOutView},
		}};
		const rhi::ArgumentTableHandle table = renderDevice.createTemporaryArgumentTable(
			m_classifyLayout, writes.data(), static_cast<uint32_t>(writes.size()),
			ArgumentSlot::shaderSpecific, "ray-scheduler-refl-classify");
		if (table.isNull())
			return false;

		const shaderio::GPUDrivenAOPushConstants push{
			.params0 = glm::vec4(static_cast<float>(traceExtent.width),
			                     static_cast<float>(traceExtent.height),
			                     roughnessCutoff,
			                     static_cast<float>(totalTiles)),
			.params1 = glm::vec4(0.0f),
		};

		rhi::ComputeEncoder* enc = context.commandBuffer->beginComputePass();
		enc->setPipeline(m_classifyPipeline);
		enc->setArgumentTable(0, table);
		enc->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{&push, 1}));
		enc->dispatch(rhi::DispatchDesc{tilesX, tilesY, 1u});
		context.commandBuffer->endEncoding();
		context.commandBuffer->barrier(rhi::StageFlags::compute, rhi::StageFlags::compute,
		                               rhi::HazardFlags::bufferWrites | rhi::HazardFlags::textureWrites);
		return true;
	}
} // namespace demo
