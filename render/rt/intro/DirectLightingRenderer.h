#pragma once

// ReSTIR DI reservoir ownership (feature 002, tasks T029/T031).
//
// Contract: specs/002-rtxpt-hybrid-pipeline/contracts/intro-direct-restir.md (C-DI-1)
//
// The reservoir history is the only cross-frame direct-lighting state. Its lifetime rules are the
// ones that produce visible corruption when wrong:
//   * a new light layout invalidates every stored sample key, so `lastLightLayoutRevision` gates a
//     clear instead of letting stale light indices be shaded;
//   * a resize invalidates the (x, y) -> reservoir index mapping, so the buffer is recreated and
//     cleared;
//   * nothing may read it before the owning submission completes, which is why the clear is
//     recorded through the pass command buffer (never a CPU-side map).

#include "../../../rhi/RHIHandles.h"
#include "../../../rhi/RHITypes.h"

#include <cstdint>

namespace demo
{
	class RenderDevice;

	// DirectReservoirBuffers: the GPU-side reservoir ring. One buffer is enough for temporal-only
	// reuse because each thread reads and writes its own entry; spatial reuse will add a second
	// buffer for the current frame's initial reservoir.
	struct DirectReservoirBuffers
	{
		rhi::BufferHandle history{};
		rhi::Extent2D extent{};
		uint64_t capacity{0u};
		uint32_t lastLightLayoutRevision{0xFFFFFFFFu};
		bool valid{false};
	};

	class DirectLightingRenderer final
	{
	public:
		// Creates/resizes the reservoir buffer. Returns false when the renderer or extent is not
		// usable; the caller then falls back to the non-ReSTIR direct path.
		bool ensure(RenderDevice& renderDevice, rhi::Extent2D extent,
		            uint32_t lightLayoutRevision);
		void shutdown(RenderDevice& renderDevice);

		[[nodiscard]] const DirectReservoirBuffers& buffers() const noexcept { return m_buffers; }
		[[nodiscard]] rhi::BufferHandle getHistoryBuffer() const noexcept
		{
			return m_buffers.history;
		}
		[[nodiscard]] bool isReady() const noexcept { return m_buffers.valid; }

		// True when the buffer must be zeroed before this frame's dispatch (creation, resize or
		// a light layout change). Cleared by consumeClearPending() once the fill is recorded.
		[[nodiscard]] bool clearPending() const noexcept { return m_clearPending; }
		void consumeClearPending() noexcept { m_clearPending = false; }
		// Non-allocating revision update, safe to call while recording.
		void noteLightLayoutRevision(uint32_t revision) noexcept
		{
			if (revision != m_buffers.lastLightLayoutRevision)
			{
				m_buffers.lastLightLayoutRevision = revision;
				m_clearPending = true;
			}
		}

		[[nodiscard]] uint32_t getLightLayoutRevision() const noexcept
		{
			return m_buffers.lastLightLayoutRevision;
		}

	private:
		DirectReservoirBuffers m_buffers{};
		bool m_clearPending{false};
	};
} // namespace demo
