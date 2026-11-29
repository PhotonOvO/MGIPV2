#pragma once

#include "../RenderDevice.h"
#include "../../rhi/RHIHandles.h"

#include <cstdint>

namespace demo
{
	// World-space hashed diffuse radiance (irradiance) cache.
	//
	// Purpose: a 2-vertex path cannot light an enclosed interior -- almost no path reaches
	// the sky, so the cloister stays dark and blotchy no matter how many bounces are traced
	// (measured: black pixels grow 3.7% -> 23% going from 1 to 4 bounces). The cache stores
	// the fully reconstructed irradiance of every surface the camera saw last frame, so a
	// secondary vertex can terminate its path with `albedo/PI * E_cache` instead of tracing
	// further. That is equivalent to tracing many more bounces, at zero extra ray cost.
	//
	// Implementation keeps two buffers and alternates them per frame: frame N writes buffer
	// A while reading buffer B (which frame N-1 filled). No clear pass is needed -- every
	// entry carries the frame tag it was written in and readers reject anything older than
	// the previous frame, so stale slots are simply ignored.
	class RadianceCache final
	{
	public:
		static constexpr uint32_t kEntryCount = 1u << 16u; // 65536 cells
		static constexpr uint32_t kEntryBytes = 64u;       // 4 x float4
		static constexpr float kDefaultCellSize = 0.6f;

		bool initialize(rhi::Device& device);
		void shutdown(rhi::Device& device);

		// Buffer holding the previous frame's entries (read side), and the buffer this frame
		// must write into.
		[[nodiscard]] rhi::BufferHandle getReadBuffer(uint32_t frameNumber) const
		{
			return m_buffers[frameNumber & 1u];
		}
		[[nodiscard]] rhi::BufferHandle getWriteBuffer(uint32_t frameNumber) const
		{
			return m_buffers[(frameNumber + 1u) & 1u];
		}
		[[nodiscard]] bool isReady() const { return !m_buffers[0].isNull() && !m_buffers[1].isNull(); }

	private:
		rhi::BufferHandle m_buffers[2]{};
	};
} // namespace demo
