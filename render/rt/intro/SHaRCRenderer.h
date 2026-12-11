#pragma once

// SHaRC world-space logarithmic voxel hash radiance cache (feature 002, task T024).
//
// Contract: specs/002-rtxpt-hybrid-pipeline/contracts/intro-sharc-indirect.md (FR-008)
// Owns SharcCacheState and its GPU hash/accumulation/resolved/stats buffers, plus the
// two-stage CS_SharcUpdate (quarter-res deep multi-bounce training) and CS_SharcResolve
// (temporal blend + stale eviction + accum clear) pipelines.

#include "../../../rhi/RHIHandles.h"
#include "../../../rhi/RHITypes.h"

#include <array>
#include <cstdint>
#include <span>

namespace demo
{
	class AccelerationStructureManager;
	class GPUGeometryMaterialDB;
	class RenderDevice;
	struct PassContext;

	struct SharcCacheState
	{
		uint32_t capacity{262144u};           // 2^18 entries
		uint32_t downscaleFactor{4u};         // 1/4 x 1/4 quarter-res training grid
		float    sceneScale{1.0f};            // base voxel 0.25m / sceneScale
		uint32_t propagationDepth{4u};        // 4-vertex thread-local sliding window
		uint32_t accumulationFrameNum{12u};   // temporal blend cap
		uint32_t staleFrameNum{64u};          // eviction threshold in untouched frames
		float    minRoughness{0.25f};         // lobe guard for secondary specular queries
		uint32_t maxBounces{6u};              // deep bounce budget (RR disabled)
		bool     initialized{false};
	};

	class SHaRCRenderer final
	{
	public:
		struct UpdateInputs
		{
			rhi::Extent2D fullExtent{};
			float inverseViewProjection[16]{};
			float cameraPosition[3]{};
			float sunToLight[3]{};
			float sunIntensity{1.0f};
			float sunColor[3]{1.0f, 1.0f, 1.0f};
			float environmentIntensity{1.0f};
			rhi::TextureViewHandle environmentView{};
			rhi::TextureViewHandle depthView{};
			rhi::TextureViewHandle gbuffer0View{};
			rhi::TextureViewHandle gbuffer1View{};
			rhi::SamplerHandle linearSampler{};
			// T008/FR-003: local analytic light list sampled by the training pass. Null buffers or a
			// zero count simply skip the local-light term, so a sun-only scene is unchanged.
			rhi::BufferHandle pointLightBuffer{};
			rhi::BufferHandle spotLightBuffer{};
			uint32_t pointLightCount{0u};
			uint32_t spotLightCount{0u};
			// P0-2: emissive instances for area-light NEE during training. Without it a room lit only
			// by an emitter trains a cache of zeros and every cache-terminated path is black.
			rhi::BufferHandle emissiveLightBuffer{};
			uint32_t emissiveLightCount{0u};
		};

		// `telemetryBuffer` is the T035 counter block (render/rt/RTHybridTelemetry.h); the
		// resolve pass reports stale evictions into it and the tracer reads the same block.
		bool init(RenderDevice& renderDevice, rhi::BufferHandle telemetryBuffer);
		void shutdown(RenderDevice& renderDevice);

		// Split so each stage is its own pass-graph node and therefore gets its own GPU
		// timestamp pair from the pass profiler (SC-006 clause 3).
		void recordUpdate(RenderDevice& renderDevice,
		                  const PassContext& context,
		                  const AccelerationStructureManager& asManager,
		                  const GPUGeometryMaterialDB& geomMatDB,
		                  const UpdateInputs& inputs);
		void recordResolve(RenderDevice& renderDevice, const PassContext& context, bool probeResolve);

		[[nodiscard]] bool isReady() const noexcept { return m_ready; }
		[[nodiscard]] const SharcCacheState& state() const noexcept { return m_state; }
		[[nodiscard]] SharcCacheState& mutableState() noexcept { return m_state; }
		[[nodiscard]] rhi::BufferHandle getHashEntriesBuffer() const noexcept { return m_hashEntriesBuffer; }
		[[nodiscard]] rhi::BufferHandle getResolvedBuffer() const noexcept { return m_resolvedBuffer; }
		[[nodiscard]] rhi::BufferHandle getStatsBuffer() const noexcept { return m_statsBuffer; }

	private:
		static constexpr uint32_t kFrameSlots = 3u;

		SharcCacheState m_state{};
		rhi::BufferHandle m_hashEntriesBuffer{};
		rhi::BufferHandle m_accumulationBuffer{};
		rhi::BufferHandle m_resolvedBuffer{};
		rhi::BufferHandle m_statsBuffer{};
		rhi::BufferHandle m_telemetryBuffer{};
		bool m_buffersCleared{false};

		// CS_SharcUpdate (MSC 4-table RT kernel)
		rhi::ArgumentLayoutHandle m_updateSrvLayout{};
		rhi::ArgumentLayoutHandle m_updateUavLayout{};
		rhi::ArgumentLayoutHandle m_updateSmpLayout{};
		std::array<rhi::ArgumentTableHandle, kFrameSlots> m_updateSrvTables{};
		std::array<rhi::ArgumentTableHandle, kFrameSlots> m_updateUavTables{};
		std::array<rhi::ArgumentTableHandle, kFrameSlots> m_updateSmpTables{};
		rhi::ShaderLibraryHandle m_updateShaderLib{};
		rhi::PipelineHandle m_updatePipeline{};

		// CS_SharcResolve (standard compute)
		rhi::ArgumentLayoutHandle m_resolveLayout{};
		rhi::ArgumentTableHandle m_resolveTable{};
		rhi::PipelineHandle m_resolvePipeline{};

		bool m_ready{false};
	};
} // namespace demo
