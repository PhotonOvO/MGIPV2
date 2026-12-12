#pragma once

// A301 / A317: frame-scoped Visibility (GPU culling) resources.
//
// The culling pass already receives its inputs explicitly (render/VisibilityFrame.h);
// this header names the state that the *owner* keeps per frame slot, so the follow-up
// ownership tasks can move it out of RenderDevice without touching call sites again.
//
// Contract:
//   * One instance per frame-ring slot. Handles are device-local buffers and stay valid
//     until that slot's SubmissionToken completes; the ring owner retires them.
//   * `statsStaging`/`drawCountStaging`/`resultStaging` are the only CPU-visible copies
//     and are read at most once per slot, after the submission that wrote them retired.
//   * The culling bind group itself is *not* here: `FrameUserData::sceneArgumentTable`
//     is the shared scene dynamic bind group (ArgumentSlot::drawDynamic, the scene
//     bindless-info UBO) that the culling dispatch binds. It is owned by the scene
//     binding layer, so calling it a visibility resource would misstate the contract.
//   * Inputs that belong to the GPU scene (the cull object buffer and its uniform
//     buffer) are deliberately not here: they are uploaded and owned by the scene
//     registry, not by the visibility module.

#include "../rhi/RHIDevice.h"
#include "../rhi/RHIHandles.h"
#include "../shaders/shader_io.h"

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

	// Session-lifetime visibility (GPU culling) state. One instance per device, held by
	// the module that owns the culling work; per-frame-slot state is below.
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

	struct VisibilityResources
	{
		// Pipeline of the culling dispatch. Created once per device and released with it;
		// pipeline creation is not part of any frame submission.
		rhi::PipelineHandle cullingPipeline{};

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

	// Temporal-draw-stream bootstrap state for the GPU culling outputs.
	//
	// A culling result is only reusable as next frame's bootstrap when the producing
	// frame wrote it for the *current* scene topology generation; a topology change must
	// not expose stale draw-stream handles. The ring keeps one entry per frame slot and
	// the caller supplies the generation and the previous slot, so this stays a plain
	// value type with no renderer dependency.
	struct VisibilityBootstrapRing
	{
		struct SortedFrameState
		{
			uint32_t opaqueCapacity{0};
			uint32_t alphaCapacity{0};
			uint64_t sceneTopologyVersion{0};
			bool valid{false};
		};

		struct RawFrameState
		{
			uint32_t objectCount{0};
			uint64_t sceneTopologyVersion{0};
			bool valid{false};
		};

		std::vector<SortedFrameState> sorted;
		std::vector<RawFrameState> raw;

		void reset(uint32_t slots)
		{
			sorted.assign(slots, SortedFrameState{});
			raw.assign(slots, RawFrameState{});
		}

		void clear()
		{
			sorted.clear();
			raw.clear();
		}

		void invalidateAllSorted()
		{
			for (SortedFrameState& state : sorted)
			{
				state = {};
			}
		}

		void invalidateAllRaw()
		{
			for (RawFrameState& state : raw)
			{
				state = {};
			}
		}

		void invalidateSorted(uint32_t slot)
		{
			if (slot < sorted.size())
			{
				sorted[slot] = {};
			}
		}

		void invalidateRaw(uint32_t slot)
		{
			if (slot < raw.size())
			{
				raw[slot] = {};
			}
		}

		void ensureSlots(uint32_t slots)
		{
			if (sorted.size() != slots)
			{
				sorted.resize(slots, SortedFrameState{});
			}
			if (raw.size() != slots)
			{
				raw.resize(slots, RawFrameState{});
			}
		}

		void recordSorted(uint32_t slot, uint32_t opaqueCapacity, uint32_t alphaCapacity,
		                  uint64_t sceneTopologyVersion)
		{
			// The owner calls ensureSlots() with the authoritative ring depth first. Growing a
			// single ring here could desynchronize sortedSlots() from rawSlots().
			if (slot >= sorted.size())
			{
				return;
			}
			sorted[slot] = SortedFrameState{
				.opaqueCapacity = opaqueCapacity,
				.alphaCapacity = alphaCapacity,
				.sceneTopologyVersion = sceneTopologyVersion,
				.valid = true,
			};
		}

		void recordRaw(uint32_t slot, uint32_t objectCount, uint64_t sceneTopologyVersion)
		{
			if (slot >= raw.size())
			{
				return;
			}
			raw[slot] = RawFrameState{
				.objectCount = objectCount,
				.sceneTopologyVersion = sceneTopologyVersion,
				.valid = true,
			};
		}

		[[nodiscard]] size_t sortedSlots() const { return sorted.size(); }
		[[nodiscard]] size_t rawSlots() const { return raw.size(); }

		[[nodiscard]] bool previousSorted(uint32_t previousSlot, uint64_t sceneTopologyVersion,
		                                  uint32_t& outOpaqueCapacity, uint32_t& outAlphaCapacity) const
		{
			outOpaqueCapacity = 0u;
			outAlphaCapacity = 0u;
			if (previousSlot >= sorted.size())
			{
				return false;
			}
			const SortedFrameState& state = sorted[previousSlot];
			if (!state.valid || state.sceneTopologyVersion != sceneTopologyVersion)
			{
				return false;
			}
			outOpaqueCapacity = state.opaqueCapacity;
			outAlphaCapacity = state.alphaCapacity;
			return outOpaqueCapacity + outAlphaCapacity > 0u;
		}

		[[nodiscard]] bool previousRaw(uint32_t previousSlot, uint64_t sceneTopologyVersion,
		                               uint32_t& outObjectCount) const
		{
			outObjectCount = 0u;
			if (previousSlot >= raw.size())
			{
				return false;
			}
			const RawFrameState& state = raw[previousSlot];
			if (!state.valid || state.objectCount == 0u
				|| state.sceneTopologyVersion != sceneTopologyVersion)
			{
				return false;
			}
			outObjectCount = state.objectCount;
			return true;
		}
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
} // namespace demo
