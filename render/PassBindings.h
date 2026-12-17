#pragma once

// A314 / A316 / A319: explicit per-frame pass inputs.
//
// Passes currently reach back into GPUDrivenRenderer for their binding
// environment (`getCameraArgumentTable`, `getDrawArgumentTable`, extents,
// temporal frame counter, ...). That reverse dependency is what keeps a pass
// from being moved into its own module. This struct is the narrow, explicit
// replacement: one POD snapshot per frame, filled once by the frame owner and
// exposed to passes through PassContext.
//
// Contract:
//   * No ownership and no lifetime: every handle stays valid until the frame's
//     SubmissionToken completes, because the frame owner (GPUDrivenRenderer /
//     RenderDevice) retires the underlying tables.
//   * No renderer include, no accessors, no per-feature getters. Only the
//     binding environment that several passes legitimately share. Feature data
//     (schedules, histories, algorithm resources) stays with its module.
//   * Handles are the *frame-local* binding for `frameIndex`; a pass must not
//     cache them across frames.

#include "../rhi/RHIHandles.h"
#include "../rhi/RHITypes.h"

#include <array>
#include <cstdint>
#include <span>

namespace shaderio
{
	struct DrawUniforms;
} // namespace shaderio

namespace demo
{
	namespace rhi
	{
		class Device;
	}

	class CSMShadowResources;
	class FlaxDDGIResources;
	struct DDGICascadeDesc;
	struct MeshRecord;
	struct RTSubstituteCounters;
	struct VisibilityResources;

	// Fullscreen color/depth render target pair (sceneColorHdr + sceneDepth)
	// consumed by screen-space passes that composite over scene HDR with depth
	// testing (skybox, DDGI probe visualization).
	struct ScreenPassTargets
	{
		rhi::TextureViewHandle colorView{};
		rhi::TextureViewHandle depthView{};
		rhi::TextureAspect depthAspect{rhi::TextureAspect::depth};
		rhi::Extent2D extent{};
		bool valid{false};
	};

	// Explicit render target tuple (image + view + extent) for post-processing
	// passes (bloom chain, final color composite).
	struct PostProcessTarget
	{
		rhi::TextureHandle image{};
		rhi::TextureViewHandle view{};
		rhi::Extent2D extent{};
	};

	// Narrow value view of temporal history availability shared by post-processing
	// passes that run after TAAResolvePass (bloom prefilter/downsample, final
	// color). Frame owners publish the active TAA resolve pipeline handle (empty
	// until TAA resolve records history for the current frame) and MetalFX state.
	struct PostProcessTemporalView
	{
		rhi::PipelineHandle taaResolvePipeline{};
		bool metalFxTemporalActive{false};

		[[nodiscard]] bool hasResolvedHistory(bool enableTAA) const noexcept
		{
			return (enableTAA && !taaResolvePipeline.isNull()) || metalFxTemporalActive;
		}
	};

	// Explicit target / PSO / ArgumentTable / temporal binding bundle consumed
	// by single-target fullscreen post-processing passes (e.g. BloomPrefilter,
	// FinalColor).
	struct PostProcessPassBindings
	{
		PostProcessTarget target{};
		rhi::PipelineHandle pipeline{};
		rhi::ArgumentTableHandle inputArgumentTable{};
		PostProcessTemporalView temporal{};
	};

	inline constexpr uint32_t kBloomDownsampleStepCount = 4u;

	// Explicit Bloom mip-chain target / PSO / per-step ArgumentTable / temporal
	// binding bundle consumed by GPUDrivenBloomDownsamplePass.
	struct BloomDownsamplePassBindings
	{
		PostProcessTarget halfTarget{};
		PostProcessTarget quarterTarget{};
		PostProcessTarget eighthTarget{};
		PostProcessTarget upsampleQuarterTarget{};
		PostProcessTarget outputTarget{};
		rhi::PipelineHandle downsamplePipeline{};
		rhi::PipelineHandle upsamplePipeline{};
		std::array<rhi::ArgumentTableHandle, kBloomDownsampleStepCount> stepInputArgumentTables{};
		PostProcessTemporalView temporal{};
	};

	// Explicit target / PSO / ArgumentTable / extent bundle shared by half-res
	// two-stage (trace + denoise) screen-space compute passes (e.g. AO, SSR).
	struct ScreenSpaceEffectView
	{
		rhi::Extent2D halfExtent{};
		rhi::TextureHandle rawImage{};
		rhi::TextureHandle denoisedImage{};
		rhi::PipelineHandle tracePipeline{};
		rhi::PipelineHandle denoisePipeline{};
		rhi::ArgumentTableHandle traceArgumentTable{};
		rhi::ArgumentTableHandle denoiseArgumentTable{};
		RTSubstituteCounters* substituteCounters{nullptr};
	};

	// Explicit TAA history / target / pipeline binding view consumed by
	// GPUDrivenTAAResolvePass. Carries per-frame handles and temporal state
	// published by the frame owner; history-write notifications stay on the
	// pass's narrow callback bindings.
	struct TAAResolveView
	{
		rhi::Device* device{nullptr};
		rhi::TextureHandle sceneDepthImage{};
		rhi::PipelineHandle pipeline{};
		rhi::ArgumentTableHandle inputArgumentTable{};
		float currentJitterUvX{0.0f};
		float currentJitterUvY{0.0f};
		bool taaHistoryValid{false};
		bool metalFxTemporalActive{false};
		bool metalFxHistoryValid{false};
	};

	// Explicit DDGI probe visualization data view consumed by DDGIDebugPass.
	// Carries non-owning references to the active FlaxDDGI probe resources,
	// cascade descriptors, attachment formats, and DDGI enablement / gamma state.
	struct DDGIDebugDataView
	{
		const FlaxDDGIResources* flaxResources{nullptr};
		const DDGICascadeDesc* cascades{nullptr};
		uint32_t cascadeCount{0};
		rhi::TextureFormat sceneColorHdrFormat{rhi::TextureFormat::undefined};
		rhi::TextureFormat sceneDepthFormat{rhi::TextureFormat::undefined};
		float ddgiGamma{5.0f};
		bool flaxStyleDDGIRequested{false};
		bool ddgiProbeDataPathEnabled{false};
	};

	inline constexpr uint32_t kMaxCSMCascadeCount = 4u;

	// Explicit per-frame binding view consumed by GPUDrivenForwardPass for
	// GPU-driven transparent MDI rendering.
	struct ForwardDrawView
	{
		rhi::PipelineHandle pipeline{};
		rhi::ArgumentTableHandle drawArgumentTable{};
		rhi::BufferHandle persistentIndirectBuffer{};
		rhi::BufferHandle vertexBuffer{};
		rhi::BufferHandle indexBuffer{};
		uint32_t opaqueCapacity{0};
		uint32_t alphaCapacity{0};
		uint32_t transparentCapacity{0};
		bool hasRepresentativeMesh{false};
	};

	// Explicit per-frame binding view consumed by GPUDrivenCSMShadowPass.
	// Reuses CSMShadowResources for cascade transforms/extents/uniforms while
	// carrying explicit per-frame pipelines, argument tables, cascade render-target
	// views, and shadow geometry/indirect buffers.
	struct CSMShadowPassView
	{
		const CSMShadowResources* csmResources{nullptr};
		std::array<rhi::TextureViewHandle, kMaxCSMCascadeCount> cascadeViews{};
		std::array<rhi::ArgumentTableHandle, kMaxCSMCascadeCount> cascadeDrawArgumentTables{};
		rhi::PipelineHandle opaquePipeline{};
		rhi::PipelineHandle alphaTestPipeline{};
		rhi::PipelineHandle cullingPipeline{};
		rhi::ArgumentTableHandle cullingArgumentTable{};
		rhi::BufferHandle shadowIndirectBuffer{};
		rhi::BufferHandle shadowPackedVertexBuffer{};
		rhi::BufferHandle shadowPackedIndexBuffer{};
		uint32_t shadowIndirectCapacity{0};
		RTSubstituteCounters* substituteCounters{nullptr};
	};

	// Explicit per-frame binding view consumed by GPUDrivenShadowAtlasPass.
	// Reuses CSMShadowResources for cascade transforms/uniforms while carrying
	// explicit shadow atlas target/tile layout, PSO, draw argument table,
	// packed shadow geometry buffers, and substitute accounting sink.
	struct ShadowAtlasPassView
	{
		const CSMShadowResources* csmResources{nullptr};
		rhi::TextureHandle atlasImage{};
		rhi::TextureViewHandle atlasView{};
		rhi::Extent2D atlasExtent{};
		uint32_t tileSize{0};
		rhi::PipelineHandle shadowPipeline{};
		rhi::ArgumentTableHandle drawArgumentTable{};
		rhi::BufferHandle shadowPackedVertexBuffer{};
		rhi::BufferHandle shadowPackedIndexBuffer{};
		RTSubstituteCounters* substituteCounters{nullptr};
	};

	// Narrow non-owning view of active scene-transaction direct draws shared by
	// raster passes (DepthPrepass, GBuffer) when private per-mesh transaction
	// buffers replace the legacy shared-arena MDI stream.
	struct SceneTransactionDirectDrawView
	{
		bool active{false};
		std::span<const uint32_t> opaqueDrawIndices{};
		std::span<const uint32_t> alphaTestDrawIndices{};
		const shaderio::DrawUniforms* drawUniforms{nullptr};
		uint32_t drawUniformCount{0};
		uint32_t drawRecordCount{0};
	};

	// Explicit per-frame binding view consumed by GPUDrivenDepthPrepass.
	// Reuses VisibilityResources for temporal bootstrap validation while carrying
	// explicit previous-frame indirect/count buffers, shared geometry buffers,
	// MDI/direct PSOs, depth MDI argument table, and active scene-transaction
	// direct draw state.
	struct DepthPrepassView
	{
		const VisibilityResources* visibilityResources{nullptr};
		uint32_t frameSlotCount{0};
		uint64_t sceneTopologyVersion{0};
		rhi::BufferHandle previousRawIndirectBuffer{};
		rhi::BufferHandle previousRawCountBuffer{};
		rhi::BufferHandle previousSortedIndirectBuffer{};
		rhi::ArgumentTableHandle mdiDrawArgumentTable{};
		rhi::BufferHandle vertexBuffer{};
		rhi::BufferHandle indexBuffer{};
		bool hasRepresentativeMesh{false};
		rhi::PipelineHandle opaquePipeline{};
		rhi::PipelineHandle alphaTestPipeline{};
		rhi::PipelineHandle opaqueMDIPipeline{};
		rhi::PipelineHandle alphaTestMDIPipeline{};
		SceneTransactionDirectDrawView directDraws{};
	};

	// Explicit per-frame binding view consumed by GPUDrivenGBufferPass.
	// Carries explicit shared geometry buffers, GBuffer MDI draw argument table,
	// direct/MDI opaque and alpha-test PSOs, and active scene-transaction direct
	// draw state.
	struct GBufferPassView
	{
		rhi::ArgumentTableHandle mdiDrawArgumentTable{};
		rhi::BufferHandle vertexBuffer{};
		rhi::BufferHandle indexBuffer{};
		bool hasRepresentativeMesh{false};
		rhi::PipelineHandle opaquePipeline{};
		rhi::PipelineHandle alphaTestPipeline{};
		rhi::PipelineHandle opaqueMDIPipeline{};
		rhi::PipelineHandle alphaTestMDIPipeline{};
		SceneTransactionDirectDrawView directDraws{};
	};

	struct PassBindings
	{
		// Bindless tables a pass binds before its draws/dispatches.
		rhi::ArgumentTableHandle cameraArgumentTable{};
		rhi::ArgumentTableHandle drawArgumentTable{};
		// Global material table (not per-frame: materials are mutated in place
		// behind a versioned upload, so the handle is stable for the session).
		rhi::ArgumentTableHandle materialArgumentTable{};
		rhi::ArgumentTableHandle lightingSceneArgumentTable{};
		// Lighting input table whose attachment-era slots (scene colour, velocity,
		// history) are read-only substitutes so fullscreen passes that write those
		// targets can legally bind LSetTextures.
		rhi::ArgumentTableHandle lightingOpaqueInputArgumentTable{};

		// Render (offscreen scene) extent and display (swapchain / export)
		// extent for this frame. They differ whenever upscaling is active.
		rhi::Extent2D sceneExtent{};
		rhi::Extent2D displayExtent{};

		// Current frame's fullscreen sceneColorHdr + sceneDepth target handles.
		ScreenPassTargets screenColorDepthTargets{};

		// Monotonic frame serial, never the frames-in-flight ring index. Per-frame
		// decorrelation keys (TAA jitter, ray seeds) must use this value.
		uint64_t temporalFrameCounter{0};
	};
} // namespace demo
