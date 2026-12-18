#pragma once

#include "../Pass.h"
#include "../RenderDevice.h"
#include "../../rhi/RHIHandles.h"

#include <cstdint>

namespace demo
{
	// Unified NRD-inspired (ReBLUR + SIGMA) spatio-temporal signal reconstruction
	// service for all Hybrid RT signals:
	//  - Fast / Slow Dual-History Anti-Lag (eliminates shadow & GI ghosting)
	//  - Temporal Second-Moment Variance-Guided A-Trous Filtering
	//  - Tangent-Plane Depth Weight (eliminates grazing-angle wall/floor noise)
	//  - Hit-Distance / Roughness / SIGMA Penumbra-Adaptive Filter Footprint
	//  - Parallax-Aware Specular Reflection Reprojection
	//  - Zero-allocation persistent 3-frame ArgumentTable rings
	class SignalReconstruction final
	{
	public:
		enum class SignalKind : uint8_t
		{
			DiffuseGI = 0,
			SpecularReflection = 1,
			DirectDiffuse = 2,
			DirectSpecular = 3,
			AmbientOcclusion = 4,
			Count = 5,
		};

		struct DenoiseRequest
		{
			SignalKind kind{SignalKind::DiffuseGI};
			rhi::Extent2D extent{};
			uint32_t historyReadIndex{0u};
			uint32_t historyWriteIndex{1u};

			rhi::TextureViewHandle rawView{};
			rhi::TextureHandle rawImage{};
			rhi::TextureViewHandle historyReadView{};
			rhi::TextureViewHandle historyWriteView{};
			rhi::TextureHandle historyWriteImage{};
			rhi::TextureViewHandle resolvedView{};
			rhi::TextureHandle resolvedImage{};

			// Shared G-buffer + temporal surface history inputs
			rhi::TextureViewHandle depthView{};
			rhi::TextureViewHandle gbuffer0View{};
			rhi::TextureViewHandle gbuffer1View{};
			rhi::TextureViewHandle velocityView{};
			rhi::TextureViewHandle prevDepthView{};
			rhi::TextureViewHandle prevNormalView{};

			rhi::BufferHandle cameraBuffer{};
			uint32_t cameraOffset{0u};

			bool temporalEnabled{true};
			bool spatialEnabled{true};
			uint32_t maxHistoryFrames{16u};
			uint32_t fastHistoryMaxFrames{3u};
			uint32_t spatialIterations{3u};

			// NRD ReBLUR / SIGMA tuning knobs (0 disables corresponding heuristic for exact furnace)
			float varianceClampSigma{0.0f};
			float antiLagStrength{1.0f};
			bool rawHasHitDistance{true};
			float planeDistScale{1.5f};
			float normalEdgePower{64.0f};
			float variancePhiL{4.0f};
			float roughnessEdgeWeight{0.0f};
			float hitDistAdaptiveStrength{1.0f};
			// Single linear depth-space tolerance for the history reprojection (T034). The shader
			// clamps this to [0.01, 0.15]; >0.2 is a regression guard (contract C-S-5).
			float depthTolerance{0.10f};
			float sunTanAngularRadius{0.0f};
			// Drop the accumulated history this frame (light layout changed, see
			// GPUDrivenLightResources::getLightContentKey).
			bool resetHistory{false};
		};

		bool initialize(RenderDevice& renderDevice);
		// `executeUpload` runs an immediate upload command buffer. Every created colour
		// target is explicitly cleared to transparent black, because Metal private
		// textures contain undefined bytes (fp16 0xFFFF decodes to NaN) and a single NaN
		// in a temporal history poisons the signal permanently.
		void ensureScratchExtent(RenderDevice& renderDevice, rhi::Extent2D fullExtent,
		                         rhi::Extent2D rtgiExtent,
		                         const std::function<void(std::function<void(rhi::CommandBuffer&)>)>&
		                             executeUpload);
		void shutdown(RenderDevice& renderDevice);

		// Returns true only when the temporal dispatch wrote the requested history image.
		bool execute(RenderDevice& renderDevice, const PassContext& context,
		             const DenoiseRequest& req) const;

		[[nodiscard]] bool isReady() const
		{
			return !m_temporalPipeline.isNull() && !m_spatialPipeline.isNull();
		}

	private:
		struct AuxHistoryPair
		{
			rhi::Extent2D extent{};
			rhi::TextureHandle images[2]{};
			rhi::TextureViewHandle views[2]{};
		};

		void ensureAuxPair(RenderDevice& renderDevice, SignalKind kind, rhi::Extent2D extent,
		                   const std::function<void(std::function<void(rhi::CommandBuffer&)>)>&
		                       executeUpload);
		void destroyScratchAndAux(RenderDevice& renderDevice);

		static constexpr uint32_t kFrameSlots = 3u;
		static constexpr uint32_t kTemporalPoolPerFrame = 8u;
		static constexpr uint32_t kSpatialPoolPerFrame = 24u;
		static constexpr uint32_t kSignalCount = static_cast<uint32_t>(SignalKind::Count);

		rhi::ArgumentLayoutHandle m_temporalLayout{};
		rhi::ArgumentLayoutHandle m_spatialLayout{};
		rhi::ArgumentTableHandle m_temporalTables[kFrameSlots][kTemporalPoolPerFrame]{};
		rhi::ArgumentTableHandle m_spatialTables[kFrameSlots][kSpatialPoolPerFrame]{};
		mutable uint64_t m_lastPoolFrameNumber{~0ull};
		mutable uint32_t m_temporalPoolCursor{0u};
		mutable uint32_t m_spatialPoolCursor{0u};
		rhi::ShaderLibraryHandle m_temporalShaderLib{};
		rhi::ShaderLibraryHandle m_spatialShaderLib{};
		PipelineHandle m_temporalPipeline{};
		PipelineHandle m_spatialPipeline{};

		rhi::Extent2D m_scratchExtent{};
		rhi::TextureHandle m_scratchImages[2]{};
		rhi::TextureViewHandle m_scratchViews[2]{};
		AuxHistoryPair m_auxHistories[kSignalCount]{};
	};
} // namespace demo
