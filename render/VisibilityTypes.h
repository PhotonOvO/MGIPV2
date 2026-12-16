#pragma once

// Shared POD/state types for GPU visibility culling and staging readback.
// Included by both render/VisibilityResources.h and render/RenderDevice.h so
// RenderDevice does not depend on the renderer-owned VisibilityResources module.

#include "../rhi/RHIDevice.h"
#include "../rhi/RHIHandles.h"
#include "../shaders/shader_io.h"
#include "RenderTypes.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

namespace demo
{
	// Binding index of the Hi-Z depth pyramid inside the culling bind group. The pass order
	// no longer owns this knowledge: whoever publishes the visibility inputs writes it.
	inline constexpr uint32_t kCullingDepthPyramidBinding = 5u;

	// Writes the Hi-Z mip chain into the culling bind group. `mipViews` is the generator's
	// view list; the last view is repeated when the binding array is longer than the chain.
	inline void writeCullingDepthPyramidBinding(rhi::Device& device, rhi::ArgumentTableHandle table,
	                                            const rhi::TextureViewHandle* mipViews, uint32_t mipCount)
	{
		if (table.isNull() || mipViews == nullptr || mipCount == 0u)
		{
			return;
		}

		std::array<rhi::ArgumentWrite, shaderio::LDepthPyramidMaxMips> writes{};
		for (uint32_t index = 0u; index < static_cast<uint32_t>(writes.size()); ++index)
		{
			writes[index] = rhi::ArgumentWrite{
				.binding = kCullingDepthPyramidBinding,
				.arrayElement = index,
				.type = rhi::ArgumentType::sampledTexture,
				.textureView = mipViews[std::min(index, mipCount - 1u)],
				.accessIntent = rhi::ArgumentAccessIntent::readWrite,
			};
		}
		device.updateArgumentTable(table, writes);
	}

	// Observable counters for the visibility resources. They exist so a runbook or a
	// harness can assert the lifecycle instead of trusting "this frame is probably done":
	// ring rebuilds, slot reuses, consumed readbacks and skipped reads are all counted, and
	// the age of the last successful readback is reported so staleness is visible.
	struct VisibilityDiagnostics
	{
		// Times the per-slot ring was (re)allocated, i.e. a capacity jump forced a rebuild.
		uint32_t ringAllocations{0};
		// Publications that reused a slot already published once at the current ring depth.
		// Slot retirement itself is guaranteed by prepareFrameResources(), which waits for the
		// submission that owned the slot before the frame-slot callback runs; this counter
		// measures that the reuse path is exercised, not that retirement was verified.
		uint32_t slotReuse{0};
		// Cumulative successful staging readbacks and cumulative reads skipped because the
		// slot was still in flight (a skip is not a failure and is not transient state).
		uint32_t readbacks{0};
		uint32_t readbacksPending{0};
		// Frames published since the last successful readback. Non-zero means the CPU
		// view is stale by that many frames; it must never grow without bound.
		uint32_t readbackAgeFrames{0};
	};

	struct VisibilityFrameResources
	{
		// Device-local outputs written by the culling dispatch.
		rhi::BufferHandle indirectBuffer{};
		rhi::BufferHandle drawCountBuffer{};
		rhi::BufferHandle statsBuffer{};
		rhi::BufferHandle resultBuffer{};

		// gpuToCpu copies consumed by the next retirement of this slot.
		rhi::BufferHandle statsStaging{};
		rhi::BufferHandle drawCountStaging{};
		rhi::BufferHandle resultStaging{};

		// Stable RHI mirrors of the buffers above. The render-encoder binding path uses
		// these instead of the native handles so a realloc only rebinds the mirror.
		rhi::BufferHandle indirectBufferRHI{};
		rhi::BufferHandle drawCountBufferRHI{};
		rhi::BufferHandle statsBufferRHI{};
		rhi::BufferHandle resultBufferRHI{};

		// CPU mirror of the compacted visible list for this slot. Written by the staging
		// readback of the slot's previous submission and read once per cycle.
		std::vector<uint32_t> results;
	};

	// Authoritative device-side GPU culling staging readback snapshot and lifecycle counters.
	// Single source of truth for non-blocking staging readbacks in RenderDevice.
	struct GPUCullingReadbackState
	{
		// Most recent completed readback. `valid` stays false until the first successful
		// staging read, so a reader must report "no data" instead of zeros; a failed read
		// keeps the previous snapshot and only bumps `readFailures`.
		shaderio::GPUCullStats stats{};
		shaderio::GPUCullDrawCounts drawCounts{};
		bool valid{false};
		uint32_t readFailures{0};

		// Visible-object ids of the last readback, for the culling overlay and diagnostics.
		// Rebuilt per readback; never aliased into GPU memory.
		std::vector<GPUCullOverlayObject> overlayObjects;

		// Lifecycle counters (see VisibilityDiagnostics).
		VisibilityDiagnostics diagnostics;
	};
} // namespace demo
