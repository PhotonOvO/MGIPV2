#pragma once

#include "RHIAccelerationStructure.h"
#include "RHIArgumentTable.h"
#include "RHIHandles.h"
#include "RHIStageBarrier.h"
#include "RHITypes.h"

#include <cstddef>
#include <cstdint>
#include <span>

namespace demo::rhi
{
	struct DrawDesc
	{
		uint32_t vertexCount{0};
		uint32_t instanceCount{1};
		uint32_t firstVertex{0};
		uint32_t firstInstance{0};
	};

	struct DrawIndexedDesc
	{
		BufferHandle indexBuffer{};
		uint64_t indexBufferOffset{0};
		IndexFormat indexFormat{IndexFormat::uint32};
		uint32_t indexCount{0};
		uint32_t instanceCount{1};
		uint32_t firstIndex{0};
		int32_t vertexOffset{0};
		uint32_t firstInstance{0};
	};

	struct DrawIndirectDesc
	{
		BufferHandle argsBuffer{};
		uint64_t offset{0};
		uint32_t drawCount{1};
		uint32_t stride{0}; // 0 = backend default
	};

	struct DrawIndirectCountDesc
	{
		BufferHandle argsBuffer{};
		uint64_t argsOffset{0};
		BufferHandle countBuffer{};
		uint64_t countBufferOffset{0};
		uint32_t maxDrawCount{0};
		uint32_t stride{0};
	};

	// Backends that lower indirect draws through a prepared command stream
	// (Metal ICB) consume these before the render pass begins. Backends with
	// native multi-draw indirect support may treat them as no-ops.
	struct PrepareIndexedIndirectDesc
	{
		DrawIndirectDesc draw{};
		BufferHandle indexBuffer{};
		uint64_t indexBufferOffset{0};
		IndexFormat indexFormat{IndexFormat::uint32};
		PrimitiveTopology topology{PrimitiveTopology::triangleList};
	};

	struct PrepareIndexedIndirectCountDesc
	{
		DrawIndirectCountDesc draw{};
		BufferHandle indexBuffer{};
		uint64_t indexBufferOffset{0};
		IndexFormat indexFormat{IndexFormat::uint32};
		PrimitiveTopology topology{PrimitiveTopology::triangleList};
	};

	struct DispatchDesc
	{
		uint32_t groupCountX{1};
		uint32_t groupCountY{1};
		uint32_t groupCountZ{1};
	};

	struct DispatchIndirectDesc
	{
		BufferHandle argsBuffer{};
		uint64_t offset{0};
	};


	struct VertexBufferBinding

	{

	  BufferHandle buffer{};

	  uint64_t offset{0};

	};

	struct BufferTextureCopyDesc
	{
		BufferHandle buffer{};
		uint64_t bufferOffset{0};
		TextureHandle texture{};
		TextureAspect aspect{TextureAspect::color};
		Offset3D textureOffset{};
		uint32_t mipLevel{0};
		uint32_t baseArrayLayer{0};
		uint32_t layerCount{1};
		uint32_t width{0};
		uint32_t height{0};
		uint32_t depth{1};
	};

	struct TextureBlitDesc
	{
		TextureHandle srcTexture{};
		TextureHandle dstTexture{};
		TextureAspect aspect{TextureAspect::color};
		uint32_t srcMipLevel{0};
		uint32_t dstMipLevel{0};
		uint32_t srcBaseArrayLayer{0};
		uint32_t dstBaseArrayLayer{0};
		uint32_t layerCount{1};
		Offset3D srcOffsets[2]{};
		Offset3D dstOffsets[2]{};
	};

	// Binding slots are backend-neutral schema slots. Argument table slots are
	// logical PipelineArgumentSlotDesc::slot values. Root slots passed to
	// setRootConstants and setRootPointer are logical RootBindingDesc::slot values,
	// not Vulkan push-constant byte offsets. RenderEncoder::setDynamicBuffer keeps
	// the current signature for this migration wave: its slot is the logical
	// argument-table slot for a dynamic buffer table. Backends lower the table-slot
	// plus binding identity from the pipeline schema instead of relying on backend
	// call order. Encoders hold no global mutable state so they remain safe to
	// extend toward multi-threaded recording later.
	class RenderEncoder
	{
	public:
		virtual ~RenderEncoder() = default;

		virtual void setPipeline(PipelineHandle pipeline) = 0;
		virtual void setArgumentTable(ShaderStage stages, uint32_t slot, ArgumentTableHandle table) = 0;
		// per-stage (Metal4); Vulkan binds pipeline-wide
		virtual void setDynamicBuffer(ShaderStage stages, uint32_t slot, BufferHandle buffer, uint64_t offset,
		                              uint64_t size) = 0;
		virtual void setRootConstants(ShaderStage stages, uint32_t slot,
		                              std::span<const std::byte> data) = 0;
		virtual void setRootPointer(ShaderStage stages, uint32_t slot, GpuPtr ptr) = 0;

		virtual void setViewport(const Viewport& viewport) = 0;
		virtual void setScissor(const Rect2D& scissor) = 0;
        virtual void bindVertexBuffers(uint32_t firstBinding,
                                       std::span<const VertexBufferBinding> bindings) = 0;
        void bindVertexBuffer(uint32_t binding, BufferHandle buffer, uint64_t offset = 0)
        {
          const VertexBufferBinding value{buffer, offset};
          bindVertexBuffers(binding, std::span{&value, 1});
        }
		virtual void bindIndexBuffer(BufferHandle buffer, uint64_t offset, IndexFormat format) = 0;

		// Reserved for tile-resident deferred (input attachment / local read).
		virtual void readInputAttachment(uint32_t index) = 0;

		virtual void draw(const DrawDesc& desc) = 0;
		virtual void drawIndexed(const DrawIndexedDesc& desc) = 0;
		virtual void drawIndexedIndirect(const DrawIndirectDesc& desc) = 0;
		virtual void drawIndexedIndirectCount(const DrawIndirectCountDesc& desc) = 0;
		virtual void drawIndirect(const DrawIndirectDesc& desc) = 0;

		// Mesh shader (capability-gated).
		virtual void drawMeshTasks(uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ) = 0;
		virtual void drawMeshTasksIndirect(const DrawIndirectDesc& desc) = 0;
	};

	// No standalone CopyEncoder: aligning with Metal 4, copy/blit/fill are a command
	// subset of ComputeEncoder (Metal 4 folds these into MTL4ComputeCommandEncoder).
	class ComputeEncoder
	{
	public:
		virtual ~ComputeEncoder() = default;

		// --- compute (stage is implicitly compute; no ShaderStage param) ---
		// Compute root slots are logical RootBindingDesc::slot values, not byte
		// offsets into a backend push-constant range.
		virtual void setPipeline(PipelineHandle pipeline) = 0;
		virtual void setArgumentTable(uint32_t slot, ArgumentTableHandle table) = 0;
		virtual void setRootConstants(uint32_t slot, std::span<const std::byte> data) = 0;
		virtual void setRootPointer(uint32_t slot, GpuPtr ptr) = 0;

		virtual void dispatch(const DispatchDesc& desc) = 0;
		virtual void dispatchIndirect(const DispatchIndirectDesc& desc) = 0;

		// --- copy / blit (command subset) ---
		virtual void copyBuffer(BufferHandle src, uint64_t srcOffset, BufferHandle dst, uint64_t dstOffset,
		                        uint64_t size) = 0;
		virtual void copyBufferToTexture(const BufferTextureCopyDesc& desc) = 0;
		virtual void copyTextureToBuffer(const BufferTextureCopyDesc& desc) = 0;
		virtual void blitTexture(const TextureBlitDesc& desc) = 0;
		virtual void fillBuffer(BufferHandle buffer, uint64_t offset, uint64_t size, uint32_t data) = 0;

		// --- acceleration structure build / refit / compaction (Metal 4 unified compute encoder) ---
		virtual void buildAccelerationStructure(
			AccelerationStructureHandle /*dst*/,
			const AccelerationStructureBuildDesc& /*desc*/,
			BufferHandle /*scratch*/,
			uint64_t /*scratchOffset*/) {}
		virtual void refitAccelerationStructure(
			AccelerationStructureHandle /*src*/,
			AccelerationStructureHandle /*dst*/,
			const AccelerationStructureBuildDesc& /*desc*/,
			BufferHandle /*scratch*/,
			uint64_t /*scratchOffset*/) {}
		virtual void writeCompactedAccelerationStructureSize(
			AccelerationStructureHandle /*src*/,
			BufferHandle /*sizeBuffer*/,
			uint64_t /*sizeOffset*/) {}
		virtual void copyAndCompactAccelerationStructure(
			AccelerationStructureHandle /*src*/,
			AccelerationStructureHandle /*dst*/) {}
	};
} // namespace demo::rhi
