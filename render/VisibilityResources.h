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

#include "VisibilityTypes.h"

#include <cstdint>
#include <vector>

namespace demo
{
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

	// Renderer-owned visibility module state (temporal bootstrap ring and per-slot publication
	// tracking). The culling compute pipeline lives in PipelineResources, while per-slot staging
	// readback state lives in RenderDevice::m_visibilityResources (GPUCullingReadbackState) as
	// the single authoritative readback owner.
	struct VisibilityResources
	{
		VisibilityBootstrapRing bootstrap{};
		std::vector<bool> publicationSeen;

		void reset(uint32_t slots)
		{
			bootstrap.reset(slots);
			publicationSeen.assign(slots, false);
		}

		void clear()
		{
			bootstrap.clear();
			publicationSeen.clear();
		}
	};
} // namespace demo
