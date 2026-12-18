#pragma once

// A314 / A316 / A319: explicit per-frame pass inputs and narrow module binding views.
//
// Contract:
//   * The frame owner keeps borrowed pointers and spans valid through recording.
//     GPU resources and argument table versions remain valid until the last
//     submission that uses them completes.
//   * No renderer include, no Service Locator pointers, no per-feature getters.
//     Shared frame bindings travel via PassContext::passBindings; pass-specific
//     narrow views are injected explicitly into each pass's Bindings struct.
//   * Handles are the *frame-local* binding for `frameIndex`; a pass must not
//     cache them across frames.

#include "../rhi/RHIHandles.h"
#include "../rhi/RHITypes.h"

#include <glm/vec4.hpp>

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

	class AccelerationStructureManager;
	class CSMShadowResources;
	class FlaxDDGIResources;
	class GPUGeometryMaterialDB;
	class RadianceCache;
	class RayScheduler;
	class RenderDevice;
	class RTHybridTelemetry;
	class SHaRCRenderer;
	class SignalReconstruction;
	struct DDGICascadeDesc;
	struct DDGIConfig;
	struct RTSubstituteCounters;
	struct VisibilityResources;

	// =========================================================================
	// 1. Shared Frame Binding Environment
	// =========================================================================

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

		// Resettable sequence for jitter and DDGI. PassContext::frameNumber
		// tracks the continuous frame serial and frameIndex selects the ring slot.
		uint64_t temporalFrameCounter{0};
	};

	// =========================================================================
	// 2. Geometry & Visibility Raster Views
	// =========================================================================

	// CPU mirror of VisibilitySortKeygenPushConstants in
	// shaders/shader.visibility_sort_keygen.slang.
	struct VisibilitySortKeygenPushConstants
	{
		glm::vec4 cameraPosition{0.0f}; // xyz = camera world position
		uint32_t activeCount{0};
		uint32_t paddedCount{0};
		uint32_t sceneObjectCount{0};
		uint32_t _padding0{0};
	};
	static_assert(sizeof(VisibilitySortKeygenPushConstants) == 32u);

	// Narrow snapshot of the per-frame bitonic visibility-sort compute inputs,
	// injected into GPUDrivenVisibilitySortPass by the frame owner.
	struct VisibilitySortDispatch
	{
		rhi::PipelineHandle pipelineHandle{};
		rhi::ArgumentTableHandle argumentTable{};
		rhi::PipelineHandle keygenPipelineHandle{};
		rhi::ArgumentTableHandle keygenArgumentTable{};
		VisibilitySortKeygenPushConstants keygenPushConstants{};
		rhi::BufferHandle uploadKeyBufferHandle{};
		rhi::BufferHandle uploadValueBufferHandle{};
		rhi::BufferHandle keyBufferHandle{};
		rhi::BufferHandle valueBufferHandle{};
		uint32_t paddedElementCount{0};
		bool valid{false};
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

	// =========================================================================
	// 3. Shadow Views
	// =========================================================================

	inline constexpr uint32_t kMaxCSMCascadeCount = 4u;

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

	// =========================================================================
	// 4. Screen-Space & GI Debug Views
	// =========================================================================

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

	// Explicit per-frame view consumed by RTGITracePass. Carries the frame's
	// RT/GI module views, configuration snapshot and handles; lazy furnace
	// resources and owner-side argument tables travel through callbacks on the
	// pass's Bindings struct.
	struct RTGITraceView
	{
		const AccelerationStructureManager* asManager{nullptr};
		const GPUGeometryMaterialDB* geometryMaterialDB{nullptr};
		const DDGIConfig* config{nullptr};
		RTHybridTelemetry* telemetry{nullptr};
		const RadianceCache* radianceCache{nullptr};
		const RayScheduler* rayScheduler{nullptr};
		SHaRCRenderer* sharcRenderer{nullptr};
		RenderDevice* renderDevice{nullptr};
		rhi::Extent2D traceExtent{};
		rhi::TextureViewHandle environmentView{};
		rhi::TextureViewHandle outputView{};
		rhi::TextureViewHandle reflectionRawView{};
		rhi::TextureViewHandle prevDepthView{};
		rhi::BufferHandle instanceBuffer{};
		rhi::BufferHandle geometryVertexArena{};
		rhi::BufferHandle geometryIndexArena{};
		rhi::BufferHandle pointLightBuffer{};
		rhi::BufferHandle spotLightBuffer{};
		rhi::SamplerHandle linearRepeatSampler{};
		rhi::PipelineHandle rtgiPipeline{};
		rhi::PipelineHandle rtReflectionPipeline{};
		rhi::PipelineHandle introIndirectPipeline{};
		uint32_t rtgiInstanceCount{0};
		uint32_t activePointLightCount{0};
		uint32_t activeSpotLightCount{0};
		bool taaHistoryWrittenThisFrame{false};
		bool sharcActive{false};
		bool sharcPairViewRequested{false};
	};

	// Explicit per-frame view consumed by RTGIDenoisePass. Carries the RTGI
	// raw/history/resolved handles, the previous-frame surface history views,
	// the light-content key and the SignalReconstruction service the pass runs.
	struct DenoiseHistoryWrites
	{
		bool diffuse{};
		bool reflection{};
		uint64_t lightKey{};
	};

	struct RTGIDenoiseView
	{
		const DDGIConfig* config{nullptr};
		const SignalReconstruction* signalReconstruction{nullptr};
		RenderDevice* renderDevice{nullptr};
		rhi::Extent2D traceExtent{};
		rhi::TextureViewHandle prevDepthView{};
		rhi::TextureViewHandle prevNormalView{};
		rhi::TextureViewHandle diffuseRawView{};
		rhi::TextureHandle diffuseRawImage{};
		std::array<rhi::TextureViewHandle, 2> diffuseHistoryViews{};
		std::array<rhi::TextureHandle, 2> diffuseHistoryImages{};
		rhi::TextureViewHandle diffuseResolvedView{};
		rhi::TextureHandle diffuseResolvedImage{};
		rhi::TextureViewHandle reflectionRawView{};
		rhi::TextureHandle reflectionRawImage{};
		std::array<rhi::TextureViewHandle, 2> reflectionHistoryViews{};
		std::array<rhi::TextureHandle, 2> reflectionHistoryImages{};
		rhi::TextureViewHandle reflectionResolvedView{};
		rhi::TextureHandle reflectionResolvedImage{};
		uint64_t lightContentKey{0};
		DenoiseHistoryWrites previous{};
		DenoiseHistoryWrites* recorded{nullptr};
	};

	// Explicit per-frame view consumed by SHaRCUpdatePass. Carries the SHaRC
	// module/telemetry pointers, DDGI configuration, light lists and environment
	// selection without reaching back into the frame owner.
	struct SHaRCUpdateView
	{
		SHaRCRenderer* sharcRenderer{nullptr};
		const AccelerationStructureManager* asManager{nullptr};
		const GPUGeometryMaterialDB* geometryMaterialDB{nullptr};
		RTHybridTelemetry* telemetry{nullptr};
		const DDGIConfig* config{nullptr};
		RenderDevice* renderDevice{nullptr};
		rhi::TextureViewHandle iblEnvironmentView{};
		rhi::SamplerHandle linearRepeatSampler{};
		rhi::BufferHandle pointLightBuffer{};
		rhi::BufferHandle spotLightBuffer{};
		rhi::BufferHandle emissiveLightBuffer{};
		uint32_t emissiveLightCount{0};
		uint32_t activePointLightCount{0};
		uint32_t activeSpotLightCount{0};
		bool sharcActive{false};
		bool furnaceEnabled{false};
		bool furnaceNormalMode{false};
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

	// =========================================================================
	// 5. Post-Processing & Temporal Views
	// =========================================================================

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
} // namespace demo
