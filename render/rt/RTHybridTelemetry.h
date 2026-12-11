#pragma once

// GPU-resident hybrid RT counters with a non-stalling readback ring
// (feature 002-rtxpt-hybrid-pipeline, task T035).
//
// Contract: specs/002-rtxpt-hybrid-pipeline/contracts/intro-diagnostics-ui.md
// (IntroTelemetryBlock) and data-model.md.
//
// The counters are written by the kernels that actually do the work:
//   * rtgi_trace / rt_reflection_trace (`shaders/rt_hit_shading.slang`, u2)
//     count traced pixels and SHaRC queries/hits,
//   * intro_sharc_resolve (u4) counts stale evictions.
// Nothing infers a counter from the CPU side: if a pass stops running because the
// frame schedule suppressed it, the counter simply stops moving.
//
// Readback never waits for the GPU. The counters are copied into a small ring of
// host-visible buffers, and a slot is only mapped once the frame ring has already
// waited for the submission that wrote it (FrameScheduler::beginFrame waits for the
// same-ring frame). `frameRingDepth` therefore has to be the real ring depth, not a
// guessed constant.

#include "../../rhi/RHIHandles.h"

#include <array>
#include <cstdint>
#include <vector>
#include "../../shaders/sharc_pair_layout.h"

namespace demo
{
	class RenderDevice;
	namespace rhi { class CommandBuffer; class Device; }

	// Word indices inside the 16-word GPU counter block. Mirrored in
	// shaders/rt_hit_shading.slang (kRTTel*); changing one without the other silently
	// reports the wrong number, so both are listed in the contract test.
	enum class HybridTelemetryCounter : uint32_t
	{
		tracedDiffusePixels = 0u,
		tracedSpecularPixels = 1u,
		sharcQueries = 2u,
		sharcHits = 3u,
		stageRecorded = 4u,
		stageEarlyOut = 5u,
		sharcEvictions = 6u,
		// 7..15 reserved for ReSTIR reuse/candidates and per-pass cost once those land.
	};

	inline constexpr uint32_t kHybridTelemetryWordCount = 16u;

	static_assert(kHybridTelemetryWordCount == SHARC_PAIR_OFFSET);

	struct HybridTelemetrySnapshot
	{
		bool valid{false};
		// Cumulative since the counter buffer was created (cleared once on first use).
		uint64_t tracedDiffusePixels{0u};
		uint64_t tracedSpecularPixels{0u};
		uint64_t sharcQueries{0u};
		uint64_t sharcHits{0u};
		uint64_t sharcEvictions{0u};
		uint64_t stageRecorded{0u};
		uint64_t stageEarlyOut{0u};

		[[nodiscard]] float sharcHitRate() const noexcept
		{
			return sharcQueries == 0u
				? 0.0f
				: static_cast<float>(sharcHits) / static_cast<float>(sharcQueries);
		}
	};

	class RTHybridTelemetry final
	{
	public:
		bool init(RenderDevice& renderDevice);
		void shutdown(RenderDevice& renderDevice);

		[[nodiscard]] bool isReady() const noexcept { return !m_counterBuffer.isNull(); }
		[[nodiscard]] rhi::BufferHandle getCounterBuffer() const noexcept { return m_counterBuffer; }
		[[nodiscard]] const HybridTelemetrySnapshot& snapshot() const noexcept { return m_snapshot; }

		// Records the GPU->host copy for `frameNumber`. Called once per frame from the
		// pass that owns the RT dispatch order, before its own dispatches, so the copy
		// captures the totals through the previous frame.
		void recordCopy(rhi::CommandBuffer& commandBuffer, uint64_t frameNumber);

		// Maps the oldest readback slot that the frame ring has already completed.
		// Never waits: when no slot is old enough yet, the previous snapshot is kept.
		void collect(rhi::Device& device, uint64_t frameNumber, uint32_t frameRingDepth);

		void markSharcPairs(uint64_t frameNumber, uint32_t width, uint32_t height);
		bool writeSharcPairs(const char* path) const;

	private:
		static constexpr uint32_t kReadbackSlots = 3u;
		struct PairGrid
		{
		    uint64_t frame{};
		    uint32_t width{}, height{};
		};
		PairGrid m_producedPairs{}, m_collectedPairs{};
		std::array<PairGrid, kReadbackSlots> m_copiedPairs{};
		std::vector<float> m_pairValues;

		rhi::BufferHandle m_counterBuffer{};
		std::array<rhi::BufferHandle, kReadbackSlots> m_readbackBuffers{};
		std::array<uint64_t, kReadbackSlots> m_writtenFrame{};
		std::array<bool, kReadbackSlots> m_slotWritten{};
		HybridTelemetrySnapshot m_snapshot{};
		bool m_countersCleared{false};
	};
} // namespace demo
