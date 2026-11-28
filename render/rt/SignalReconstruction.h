#pragma once

#include "../Pass.h"
#include "../RenderDevice.h"
#include "../../rhi/RHIHandles.h"

#include <cstdint>

namespace demo
{
	// Unified spatio-temporal signal reconstruction service for all Hybrid RT signals:
	//  - Diffuse RTGI
	//  - Pure HWRT Specular Reflection (parallax-aware reprojection + roughness edge-stopping)
	//  - Stochastic RT Direct Lighting (demodulated diffuse & specular)
	//  - RTAO (scalar AO stored in .r)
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
		};

		struct DenoiseRequest
		{
			SignalKind kind{SignalKind::DiffuseGI};
			rhi::Extent2D extent{};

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
			uint32_t spatialIterations{3u};
			float varianceClampSigma{0.0f};   // 0 = disabled (preserves exact white furnace)
			float depthEdgeScale{500.0f};
			float normalEdgePower{64.0f};
			float luminanceEdgeScale{5.0f};
			float roughnessEdgeWeight{0.0f};  // >0 for glossy reflections / direct specular
		};

		bool initialize(RenderDevice& renderDevice);
		void ensureScratchExtent(RenderDevice& renderDevice, rhi::Extent2D extent);
		void shutdown(RenderDevice& renderDevice);

		void execute(RenderDevice& renderDevice, const PassContext& context,
		             const DenoiseRequest& req) const;

		[[nodiscard]] bool isReady() const
		{
			return !m_temporalPipeline.isNull() && !m_spatialPipeline.isNull();
		}

	private:
		void destroyScratch(RenderDevice& renderDevice);

		static constexpr uint32_t kFrameSlots = 3u;
		static constexpr uint32_t kTemporalPoolPerFrame = 8u;
		static constexpr uint32_t kSpatialPoolPerFrame = 24u;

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
	};
} // namespace demo
