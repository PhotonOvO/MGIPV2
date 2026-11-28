#pragma once

#include "../Pass.h"
#include "../RenderDevice.h"
#include "../../rhi/RHIHandles.h"

#include <cstdint>

namespace demo
{
	// GPU Ray Scheduler & 8x8 Tile Classify / Stream Compaction service for
	// 1.B Pure HWRT Reflections (and extensible to future ray-budgeted RT passes).
	//
	// Classifies 8x8 screen tiles on GPU, clears sky & rough (> cutoff) tiles
	// directly to sentinel (0, 0, 0, -1), compacts active tile coordinates into
	// `ActiveTileBuffer`, and emits `DispatchIndirectArgs = {activeTileCount, 1, 1}`
	// so `CS_TraceRTReflection` launches ONLY active glossy tiles via dispatchIndirect.
	class RayScheduler final
	{
	public:
		bool initialize(RenderDevice& renderDevice);
		void ensureExtent(RenderDevice& renderDevice, rhi::Extent2D traceExtent);
		void shutdown(RenderDevice& renderDevice);

		bool classifyReflectionTiles(RenderDevice& renderDevice,
		                             const PassContext& context,
		                             rhi::Extent2D traceExtent,
		                             float roughnessCutoff,
		                             rhi::TextureViewHandle gbuffer0View,
		                             rhi::TextureViewHandle depthView,
		                             rhi::TextureViewHandle reflectionRawOutView) const;

		struct ReflectionTileStats
		{
			uint32_t activeTiles{0u};
			uint32_t totalTiles{0u};
		};

		[[nodiscard]] bool isReady() const
		{
			return !m_classifyPipeline.isNull() && !m_activeTileBuffer.isNull()
				&& !m_indirectArgsBuffer.isNull();
		}
		[[nodiscard]] rhi::BufferHandle getActiveTileBuffer() const { return m_activeTileBuffer; }
		[[nodiscard]] rhi::BufferHandle getIndirectArgsBuffer() const { return m_indirectArgsBuffer; }
		[[nodiscard]] uint32_t getTotalTileCapacity() const { return m_tileCapacity; }
		[[nodiscard]] ReflectionTileStats getLastReflectionTileStats() const { return m_lastStats; }

	private:
		void destroyBuffers(RenderDevice& renderDevice);

		rhi::ArgumentLayoutHandle m_classifyLayout{};
		rhi::ArgumentTableHandle m_classifyTables[3]{};
		rhi::ShaderLibraryHandle m_classifyShaderLib{};
		PipelineHandle m_classifyPipeline{};

		uint32_t m_tileCapacity{0u};
		rhi::BufferHandle m_activeTileBuffer{};
		rhi::BufferHandle m_indirectArgsBuffer{};
		rhi::BufferHandle m_statsReadbackBuffers[2]{};
		mutable uint32_t m_readbackCount{0u};
		mutable bool m_loggedTileStats{false};
		mutable ReflectionTileStats m_lastStats{};
	};
} // namespace demo
