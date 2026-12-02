#pragma once

// ReSTIR DI reservoir ownership (feature 002, tasks T029/T031).
//
// Contract: specs/002-rtxpt-hybrid-pipeline/contracts/intro-direct-restir.md (C-DI-1)
//
// Double-buffered ping-pong reservoir history (`history[2]`) so temporal reprojection
// reads the previous frame's buffer while writing the current frame's buffer — 100%
// race-free even under camera motion (`prevCoord != tid.xy`).
//
// Lifetime rules:
//   * a new light layout invalidates every stored light index (`lastLightLayoutRevision`),
//     scheduling a GPU-side zero fill before the next dispatch;
//   * a resize invalidates the (x, y) -> reservoir index mapping, recreating and clearing both;
//   * buffers are created at frame/resize boundaries (never while recording) and destroyed
//     in shutdown().

#include "../../../rhi/RHIHandles.h"
#include "../../../rhi/RHITypes.h"

#include <array>
#include <cstdint>

namespace demo
{
	class RenderDevice;

	struct DirectReservoirBuffers
	{
		std::array<rhi::BufferHandle, 2u> history{};
		rhi::Extent2D extent{};
		uint64_t capacity{0u};
		uint32_t lastLightLayoutRevision{0xFFFFFFFFu};
		bool valid{false};
	};

	class DirectLightingRenderer final
	{
	public:
		bool ensure(RenderDevice& renderDevice, rhi::Extent2D extent,
		            uint32_t lightLayoutRevision);
		void shutdown(RenderDevice& renderDevice);

		[[nodiscard]] const DirectReservoirBuffers& buffers() const noexcept { return m_buffers; }
		[[nodiscard]] rhi::BufferHandle getReadBuffer(uint64_t temporalFrame) const noexcept
		{
			return m_buffers.history[static_cast<size_t>((temporalFrame & 1u) ^ 1u)];
		}
		[[nodiscard]] rhi::BufferHandle getWriteBuffer(uint64_t temporalFrame) const noexcept
		{
			return m_buffers.history[static_cast<size_t>(temporalFrame & 1u)];
		}
		[[nodiscard]] rhi::BufferHandle getBuffer(uint32_t slot) const noexcept
		{
			return m_buffers.history[slot & 1u];
		}
		[[nodiscard]] bool isReady() const noexcept { return m_buffers.valid; }

		[[nodiscard]] bool clearPending() const noexcept { return m_clearPending; }
		void consumeClearPending() noexcept { m_clearPending = false; }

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
