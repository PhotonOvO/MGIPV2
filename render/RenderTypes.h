#pragma once

// Shared render data contracts (RenderParams, GPUDrivenSceneView, scene upload
// results, debug options, etc.). Split out of RenderDevice.h so passes and other
// consumers can depend on the data types without pulling in the full device header.

#include "../common/Handles.h"
#include "../rhi/RHIHandles.h"
#include "../rhi/RHIQueue.h"
#include "../rhi/RHITypes.h"
#include "../scene/SceneLight.h"
#include "../scene/SceneAsset.h"
#include "../loader/GltfLoader.h"
#include <mgif/scene_editor/SceneMaterialPreview.h>
#include "FlaxGIDebugModel.h"
#include "Pass.h"
#include "ShaderInterop.h"
#include "DebugDraw.h"
#if !defined(__ANDROID__)
#include <mgif/scene_editor/SceneRenderOccurrenceMapping.h>
#include "editor/EditorOverlayTypes.h"
#include "editor/EditorViewportMetrics.h"
#endif

#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
#include "../scene/SceneUploadPlan.h"
#include "editor/SceneRuntimePublisher.h"
#endif

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <memory>
#include <string>
#include <vector>

struct ImDrawData;

namespace demo
{
	class RuntimeSceneIndex;
	struct SceneUploadResult;
	struct UploadBufferRecord
	{
		rhi::BufferHandle buffer{};
		rhi::GpuPtr address{};

		[[nodiscard]] bool isNull() const { return buffer.isNull(); }
	};

	struct DirectionalLightSettings
	{
		// World-space light travel direction, from the light toward the scene.
		glm::vec3 direction{glm::normalize(glm::vec3(-0.45f, -0.8f, -0.25f))};
		float shadowDistance{100.0f};
		glm::vec3 color{glm::vec3(1.0f, 0.95f, 0.85f) * 3.0f};
		float shadowStrength{1.0f};
		glm::vec3 ambient{0.1f, 0.12f, 0.15f};
		float normalBias{0.0025f};
		float depthBias{0.0015f};
	};

	struct DebugPassOptions
	{
		bool enabled{false};
		bool showSceneBounds{true};
		bool showShadowFrustum{true};
		bool showViewFrustum{false};
		bool showLightDirection{true};
		bool showPointLights{true};
		bool enablePointLights{true};
		// Synthetic 128 animated random point lights for clustered-culling / multi-light stress tests.
		// Default OFF so interactive launches only shade real glTF scene lights (preventing 128
		// chaotic moving point lights from causing full-screen stochastic flicker); opt in via
		// `--with-test-lights` or the Settings checkbox.
		bool enableTestPointLights{false};
		// Verification only: freeze the demo point lights at their spawn pose. ReSTIR DI's temporal
		// reuse is only meaningful with a stable light layout, and the default demo lights move
		// every frame (so `lastLightLayoutRevision` would reset every frame by design).
		bool freezeTestPointLights{false};
		bool showViewportAxis{true};
		bool showLightCoarseCullingHeatmap{false};
		bool enableClusteredLighting{true};
		bool showClusteredLightingHeatmap{false};
		bool showClusteredLightingOverflow{false};
		bool showGPUCullingOverlay{false};
		bool showPassGpuProfile{true};
		bool enableGPUFrustumCulling{true};
		bool enableGPUOcclusionCulling{true};
		bool enableGPUMeshletOcclusionCulling{false};
		bool enableGPUMeshletConeCulling{false};
		bool showCullDistance{false};
		float cullDistance{25.0f};
		float pointLightMaxRadius{4.0f};
		float pointLightIntensityScale{4.0f};
		bool enablePostProcessing{false};
		bool enableBloom{true};
		bool enableAdaptiveExposure{false};
		bool enableColorGrading{true};
		bool enableLensEffects{false};
		bool enableTAA{true};
		bool enableIBL{true};
		bool showVelocity{false};
		int upscalingMode{1}; // 0=Off, 1=TAA, 2=Spatial fallback, 3=MetalFX temporal (Metal-only)
		// MetalFX frame generation (Metal-only): interpolate an extra frame between
		// rendered frames via a dedicated present thread. Requires upscalingMode==3.
		bool frameGeneration{false};
		float postExposure{1.0f};
		float agxHighlightCompression{0.0f};
		float agxShadowCompression{0.0f};
		float bloomIntensity{0.1f};
		float bloomThreshold{3.0f};
		float taaJitterScale{1.0f};
		float taaBlendWeight{0.90f};
		bool taaFilterInput{true};      // Lanczos 输入滤波（去当前帧亚像素抖动）
		bool taaVarianceClip{true};     // Salvi 方差盒与 AABB 求交
		bool taaPreventFlicker{true};   // Lottes 亮度差抗闪烁（高光 firefly 残余闪烁需要，可在 ImGui 关闭对比）
		bool taaCatmullRom{true};       // Catmull-Rom 5-tap 历史采样
		float renderScale{1.0f};
		float exposureTargetLuminance{0.18f};
		float minAutoExposure{0.25f};
		float maxAutoExposure{4.0f};
		float colorSaturation{1.0f};
		float colorContrast{1.0f};
		float colorGamma{1.0f};
		float colorLutStrength{0.0f};
		float vignetteIntensity{0.0f};
		float lensDirtIntensity{0.0f};
		float iblIntensity{1.0f};
		int iblDebugMode{0}; // 0=Off, 1=Diffuse, 2=Specular, 3=Fallback ambient, 4=Environment
		bool enableAO{false};
		float aoRadius{12.0f};
		float aoIntensity{1.0f};
		bool enableSSR{false};
		int ssrMaxSteps{32};
		float ssrThickness{0.3f};  // metres; passed directly to the shader thickness budget
		bool enableShadowAtlas{false};
		// DDGI (Wave D3-2): probe visualization spheres overlay. Only takes
		// effect when DDGIConfig::enabled is also true; default rendering is
		// unchanged.
		bool ddgiDebugVisualize{false};
		// Keep the debug spheres below the HDR shoulder so tone mapping does
		// not wash low-frequency probe chroma toward white.
		float flaxGIProbeVisualizationScale{2.0f};
		float flaxGIDebugChromaBoost{1.0f}; // 1 = authoritative debug RGB
		int flaxGIProbeOverviewPage{0}; // 65,536 logical probe slots per page
		// Reserved Flax GI debug toggles. They do not allocate or dispatch
		// resources until the matching Surface Atlas / cascaded DDGI stages land.
		bool ddgiDebugSurfaceAtlasCoverage{false};
		int ddgiDebugCascadeIndex{0}; // -1 = all cascades, 0-3 = specific cascade
		bool ddgiDebugActiveProbes{true};
		bool ddgiDebugProbeState{false};
		int flaxGIDebugMode{0}; // 0=Off, 1=Irradiance, 2=No visibility, 3=Diffuse, 4=Gate, 5=Direct atlas
		// Verification: at this absolute temporal frame, copy the probesTrace atlas
		// to CPU and log per-ray radiance/distance statistics (0 = off).
		uint32_t ddgiTraceReadbackFrame{0};
		// Verification: consecutive-frame diff of the temporal AA output (0 = off).
		uint32_t temporalDiffFrame{0};
		// Verification: read back the velocity texture at this frame (0 = off).
		uint32_t velocityReadbackFrame{0};
		float flaxGIDebugScale{1.0f};
		int flaxGIRayDebugMode{0}; // 0=Normal, 1=Hit albedo, 2=Branch colors
		bool flaxGIDebugTelemetryEnabled{true};
		bool flaxGIDebugOverlayEnabled{true};
		uint32_t flaxGIDebugViewMask{0xffu};
		float flaxGIDebugSDFSlice{0.5f};
		float flaxGIDebugExposure{1.0f};
		uint64_t flaxGIResetRequestId{0};
		uint64_t flaxGIRunToStageRequestId{0};
		FlaxGIDebugStage flaxGIRunToStage{FlaxGIDebugStage::updateIrradiance};
		bool flaxGIDisableIBL{false};  // Disable IBL to isolate Flax GI contribution
		bool flaxGIBootstrapShading{false}; // Use simple direct-light-only shading in trace

		// CSM Shadow cascade debug visualization
		bool showShadowCascades{true}; // Show cascade frustum splits
		int cascadeIndex{-1}; // -1 = all cascades, 0-3 = specific cascade
		bool cascadeOverlayMode{false}; // Screen-space cascade overlay
		float cascadeOverlayAlpha{0.25f}; // Overlay transparency
	};

	enum class GPUDrivenSceneAuthority : uint32_t
	{
		none = 0,
		persistentCullObjects = 1,
		futureSceneObjects = 2,
	};

	enum class GPUDrivenIndirectSourceKind : uint32_t
	{
		none = 0,
		gpuCullingOpaqueIndirect = 1,
	};

	struct ShadowPackedMesh
	{
		size_t meshIndex{0};
		uint32_t drawRecordIndex{UINT32_MAX};
		uint32_t indexCount{0};
		uint32_t firstIndex{0};
		int32_t vertexOffset{0};
		glm::vec4 boundsSphere{0.0f};
		shaderio::DrawUniforms drawData{};
	};

	struct SubmittedTransformHistory
	{
		glm::mat4 previousWorldTransform{1.0f};
		glm::mat4 currentWorldTransform{1.0f};
		bool updatedSinceLastSubmit{false};
	};

	inline SubmittedTransformHistory makeSubmittedTransformHistory(const glm::mat4& worldTransform) noexcept
	{
		return SubmittedTransformHistory{
			.previousWorldTransform = worldTransform,
			.currentWorldTransform = worldTransform,
			.updatedSinceLastSubmit = false,
		};
	}

	inline void updateSubmittedTransformHistory(
		SubmittedTransformHistory& history,
		const glm::mat4& worldTransform) noexcept
	{
		if (!history.updatedSinceLastSubmit)
		{
			history.previousWorldTransform = history.currentWorldTransform;
			history.updatedSinceLastSubmit = true;
		}
		history.currentWorldTransform = worldTransform;
	}

	inline void commitSubmittedTransformHistory(SubmittedTransformHistory& history) noexcept
	{
		history.previousWorldTransform = history.currentWorldTransform;
		history.updatedSinceLastSubmit = false;
	}

	inline void updateShadowPackedMeshRuntimeState(
		ShadowPackedMesh& packedMesh,
		const glm::mat4& worldTransform,
		const glm::mat4& previousWorldTransform,
		const glm::vec4& boundsSphere) noexcept
	{
		packedMesh.boundsSphere = boundsSphere;
		packedMesh.drawData.prevModelMatrix = previousWorldTransform;
		packedMesh.drawData.modelMatrix = worldTransform;
	}

	inline void updateShadowPackedMeshRuntimeState(
		ShadowPackedMesh& packedMesh,
		const glm::mat4& worldTransform,
		const glm::vec4& boundsSphere) noexcept
	{
		updateShadowPackedMeshRuntimeState(
			packedMesh,
			worldTransform,
			packedMesh.drawData.modelMatrix,
			boundsSphere);
	}

	inline void commitShadowPackedMeshSubmittedState(ShadowPackedMesh& packedMesh) noexcept
	{
		packedMesh.drawData.prevModelMatrix = packedMesh.drawData.modelMatrix;
	}

	// Borrowed data for the current frame. Scene identity and geometry survive
	// target changes. Neither the scene nor visibility inputs own any textures.
	struct GPUDrivenSceneView
	{
		// Future phases will promote this buffer to be the authoritative scene-object source.
		rhi::GpuPtr gpuSceneObjectBufferAddress{};
		const MeshHandle* meshHandles{nullptr};
		uint32_t meshHandleCount{0};
		const MeshHandle* drawMeshHandles{nullptr};
		uint32_t drawMeshHandleCount{0};
		const size_t* shadowCasterMeshIndices{nullptr};
		uint32_t shadowCasterCount{0};
		rhi::BufferHandle shadowPackedVertexBuffer{};
		rhi::BufferHandle shadowPackedIndexBuffer{};
		const ShadowPackedMesh* shadowPackedMeshes{nullptr};
		uint32_t shadowPackedMeshCount{0};
		// Scene topology or caster-transform changes advance this non-zero version.
		// External scene providers may leave it at zero to disable shadow caching.
		uint64_t shadowContentVersion{0};
		glm::vec3 sceneBoundsMin{0.0f};
		glm::vec3 sceneBoundsMax{0.0f};
		bool sceneBoundsValid{false};
	};

	struct GPUDrivenVisibilityInputs
	{
		// Phase 1 authoritative object source for GPU culling and indirect command generation.
		rhi::GpuPtr gpuCullObjectBufferAddress{};
		rhi::BufferHandle gpuCullObjectBuffer{};
		rhi::BufferHandle gpuCullMeshletBuffer{};
		rhi::BufferHandle gpuCullSceneObjectBuffer{};
		uint32_t objectCount{0};
		const shaderio::GPUCullObject* overlayObjects{nullptr};
		uint32_t overlayObjectCount{0};
		bool usePersistentCullingObjects{false};
		GPUDrivenSceneAuthority authority{GPUDrivenSceneAuthority::none};
		GPUDrivenIndirectSourceKind indirectSource{GPUDrivenIndirectSourceKind::none};
		uint32_t indirectCommandStride{0};
	};

	struct SurfaceTargets
	{
		rhi::TextureFormat sceneDepthFormat{rhi::TextureFormat::undefined};
		rhi::TextureHandle sceneDepthImage{};
		rhi::TextureViewHandle sceneDepthView{};
		rhi::Extent2D sceneDepthExtent{};
		std::array<rhi::TextureHandle, kPackedGBufferTargetCount> gbufferImages{};
		std::array<rhi::TextureViewHandle, kPackedGBufferTargetCount> gbufferViews{};
		rhi::TextureHandle outputImage{};
		rhi::TextureViewHandle outputView{};
		rhi::TextureHandle sceneColorHdrImage{};
		rhi::TextureViewHandle sceneColorHdrView{};
	};

	struct TemporalTargets
	{
		rhi::TextureHandle velocityImage{};
		rhi::TextureViewHandle velocityView{};
		rhi::TextureHandle sceneColorHistoryReadImage{};
		rhi::TextureViewHandle sceneColorHistoryReadView{};
		rhi::TextureHandle sceneColorHistoryWriteImage{};
		rhi::TextureViewHandle sceneColorHistoryWriteView{};
	};

	struct GPUDrivenFrameTargets
	{
		SurfaceTargets surface{};
		TemporalTargets temporal{};
	};

	struct PostProcessTargets
	{
		rhi::TextureViewHandle bloomHalfView{};
		rhi::TextureViewHandle bloomQuarterView{};
		rhi::TextureViewHandle bloomEighthView{};
		rhi::TextureViewHandle bloomSixteenthView{};
		rhi::TextureViewHandle bloomThirtySecondView{};
		rhi::TextureViewHandle bloomUpsampleSixteenthView{};
		rhi::TextureViewHandle bloomUpsampleEighthView{};
		rhi::TextureViewHandle bloomUpsampleQuarterView{};
		rhi::TextureViewHandle bloomOutputView{};
		rhi::TextureViewHandle colorGradingLutView{};
	};

#if !defined(__ANDROID__)
	// CPU-owned, revision-bound editor overlay input. The app retains this value
	// for the synchronous IRenderer::record() call; the RHI pass copies its
	// spans into the authoritative frame slot before recording begins.
	struct EditorOverlayFrameSnapshot final
	{
		std::uint64_t frameSerial{0u};
		std::uint64_t documentRevision{0u};
		std::uint64_t selectionRevision{0u};
		std::uint64_t mappingEpoch{0u};
		editor::EditorViewportMetrics viewport{};
		editor::OverlayMatrix4 viewProjection{};
		bool gridVisible{false};
		editor::GridDrawPacket grid{};
		std::vector<editor::GridLinePacket> gridLines{};
		std::vector<editor::GridLinePacket> gridAxes{};
		bool gizmoVisible{false};
		editor::GizmoDrawPacket gizmo{};
	};
#endif

	struct RenderParams
	{
		std::span<const DebugDrawCommand> debugDraw{};
		rhi::Extent2D viewportSize{};
		float deltaTime{0.0F};
		float timeSeconds{0.0F};
		MaterialHandle materialHandle{};
		std::optional<editor::SceneMaterialColorPreview> editorMaterialColorPreview;
		rhi::ClearColorValue clearColor{0.2F, 0.2F, 0.3F, 1.0F};
		std::function<void()> recordUi;
		bool renderUi{false};
		ImDrawData* preparedUi{nullptr}; // Frame-owned on the worker, borrowed only for inline replay.
		glm::vec4 viewportImageRect{0.0f}; // x, y, width, height in ImGui screen space
		// glTF model data for rendering
		const SceneUploadResult* gltfModel{nullptr};
		// Camera data (pointer to App-owned CameraUniforms)
		const shaderio::CameraUniforms* cameraUniforms{nullptr};
		// Optional Timberdoodle-style observer override: when non-null, GPU frustum/Hi-Z culling,
		// CSM cascade fitting, and debug frustum overlays freeze to this camera while the viewport
		// renders from `cameraUniforms`.
		const shaderio::CameraUniforms* cullingCameraUniforms{nullptr};
		// True when the caller has already prepared the CSM matrices for this frame.
		bool csmCascadeMatricesPrepared{false};
		DirectionalLightSettings lightSettings{};
		std::span<const SceneLight> sceneLights{};
		std::span<const SceneNode> sceneLightSceneNodes{};
		std::span<const GltfNodeData> sceneLightGltfNodes{};
		DebugPassOptions debugOptions{};
		// Optional app-authored label recorded inside a stable renderer pass marker.
		// This stays backend-agnostic and does not require RenderDoc headers.
		std::string automationDebugMarker{};
		const GPUDrivenSceneView* gpuDrivenSceneView{nullptr};
		const GPUDrivenVisibilityInputs* visibilityInputs{nullptr};
		const GPUDrivenFrameTargets* frameTargets{nullptr};
#if !defined(__ANDROID__)
		const editor::EditorViewportMetrics* editorViewportMetrics{nullptr};
		const EditorOverlayFrameSnapshot* editorOverlayFrame{nullptr};
#endif
		// Explicit discontinuity. Invalidates content without changing texture layouts.
		// A serial survives dropped render packets and failed frame preparation.
		uint64_t cameraCutSerial{0};
	};

#if !defined(__ANDROID__)
	struct EditorHighlightShaderPushConstants
	{
		std::array<uint32_t, 4> viewport{};
		std::array<uint32_t, 4> counts{};
		std::array<float, 4> color{1.0f, 0.72f, 0.08f, 1.0f};
	};
	static_assert(sizeof(EditorHighlightShaderPushConstants) == 48u);
	static_assert(offsetof(EditorHighlightShaderPushConstants, viewport) == 0u);
	static_assert(offsetof(EditorHighlightShaderPushConstants, counts) == 16u);
	static_assert(offsetof(EditorHighlightShaderPushConstants, color) == 32u);

	struct EditorPickingShaderPushConstants
	{
		uint32_t drawIndex{0u};
		uint32_t framebufferToken{0u};
	};
	static_assert(sizeof(EditorPickingShaderPushConstants) == 8u);
	static_assert(offsetof(EditorPickingShaderPushConstants, drawIndex) == 0u);
	static_assert(offsetof(EditorPickingShaderPushConstants, framebufferToken) == 4u);
#endif

	[[nodiscard]] constexpr bool shouldUpdateCSMCascadeMatrices(const RenderParams& params) noexcept
	{
		return params.cameraUniforms != nullptr && !params.csmCascadeMatricesPrepared;
	}

	// Builds the camera contract consumed by CPU shadow fitting. Temporal rendering may
	// overwrite projection/viewProjection with jittered matrices while preserving the
	// physical camera projection in unjitteredViewProjection. Reconstruct projection
	// from that stable VP and inverse(view); if the optional temporal field is absent or
	// invalid, retain the coherent legacy projection * view pair.
	[[nodiscard]] inline shaderio::CameraUniforms makeUnjitteredShadowFitCamera(
		const shaderio::CameraUniforms& camera) noexcept
	{
		const auto matrixIsFinite = [](const glm::mat4& matrix) noexcept
		{
			for (uint32_t column = 0; column < 4; ++column)
			{
				for (uint32_t row = 0; row < 4; ++row)
				{
					if (!std::isfinite(matrix[column][row]))
					{
						return false;
					}
				}
			}
			return true;
		};
		const auto matrixIsInvertible = [&](const glm::mat4& matrix) noexcept
		{
			if (!matrixIsFinite(matrix))
			{
				return false;
			}
			const float determinant = glm::determinant(matrix);
			return std::isfinite(determinant) && determinant != 0.0f;
		};
		const auto matrixIsIdentity = [](const glm::mat4& matrix) noexcept
		{
			constexpr float epsilon = 1.0e-6f;
			for (uint32_t column = 0; column < 4; ++column)
			{
				for (uint32_t row = 0; row < 4; ++row)
				{
					const float expected = column == row ? 1.0f : 0.0f;
					if (std::abs(matrix[column][row] - expected) > epsilon)
					{
						return false;
					}
				}
			}
			return true;
		};

		shaderio::CameraUniforms shadowFitCamera = camera;
		if (!matrixIsInvertible(camera.view))
		{
			return shadowFitCamera;
		}

		const glm::mat4 inverseView = glm::inverse(camera.view);
		const glm::mat4 fallbackViewProjection = camera.projection * camera.view;
		const bool identityTemporalSentinel =
			matrixIsIdentity(camera.unjitteredViewProjection)
			&& !matrixIsIdentity(fallbackViewProjection);
		const bool hasValidUnjitteredViewProjection =
			matrixIsInvertible(camera.unjitteredViewProjection)
			&& !identityTemporalSentinel;
		const glm::mat4 selectedViewProjection = hasValidUnjitteredViewProjection
			? camera.unjitteredViewProjection
			: fallbackViewProjection;
		if (!matrixIsInvertible(selectedViewProjection))
		{
			return shadowFitCamera;
		}

		const glm::mat4 shadowFitProjection = selectedViewProjection * inverseView;
		if (!matrixIsFinite(shadowFitProjection))
		{
			return shadowFitCamera;
		}

		shadowFitCamera.projection = shadowFitProjection;
		shadowFitCamera.viewProjection = selectedViewProjection;
		shadowFitCamera.inverseViewProjection = glm::inverse(selectedViewProjection);
		shadowFitCamera.unjitteredViewProjection = selectedViewProjection;
		shadowFitCamera.unjitteredInverseViewProjection = shadowFitCamera.inverseViewProjection;
		return shadowFitCamera;
	}

	struct SceneUploadResult
	{
			struct SceneDrawRecord
		{
			uint32_t instanceIndex{UINT32_MAX};
			uint32_t meshIndex{UINT32_MAX};
			uint32_t materialIndex{UINT32_MAX};
			MeshHandle meshHandle{kNullMeshHandle};
			MaterialHandle materialHandle{kNullMaterialHandle};
			glm::mat4 worldTransform{1.0f};
			glm::vec4 boundsSphere{0.0f};
			uint32_t alphaMode{0u};
				float alphaCutoff{0.5f};
				bool doubleSided{false};
#if !defined(__ANDROID__)
				editor::RenderOccurrenceId occurrence{};
				editor::FramebufferPickToken pickToken{};
#endif
		};

		std::vector<MeshHandle> meshes;
		std::vector<MaterialHandle> materials;
		std::vector<TextureHandle> textures;
		std::vector<SceneDrawRecord> drawRecords;
		std::vector<uint32_t> instanceToDrawRecord;
		// Valid only for the topology returned by commitSceneUploadPlan.
		uint64_t runtimeTopology{0};
		std::weak_ptr<const RuntimeSceneIndex> runtimeIndex;
		std::vector<uint32_t> drawCommandToDrawRecord;
		std::vector<MeshHandle> drawMeshHandles;
		std::vector<size_t> opaqueDrawIndices;
		std::vector<size_t> alphaTestDrawIndices;
		std::vector<size_t> transparentDrawIndices;
		std::vector<size_t> shadowCasterDrawIndices;
		std::vector<float> transparentDrawDistances;

		// Pre-built mesh lists for each pass type
		std::vector<size_t> opaqueMeshIndices; // Indices into meshes for OPAQUE
		std::vector<size_t> alphaTestMeshIndices; // Indices into meshes for MASK
		std::vector<size_t> transparentMeshIndices; // Indices into meshes for BLEND
		std::vector<size_t> shadowCasterIndices; // OPAQUE + MASK (skip BLEND)

		// Cached sorting data for transparent meshes
		std::vector<float> transparentDistances; // Distance from last camera position
		glm::vec3 lastSortCameraPos{0.0f}; // Camera position used for last sort
		bool transparentSortDirty{true}; // Force re-sort on first frame

		UploadBufferRecord shadowPackedVertexBuffer{};
		UploadBufferRecord shadowPackedIndexBuffer{};
		std::vector<demo::ShadowPackedMesh> shadowPackedMeshes;
	};

	using GltfUploadResult = SceneUploadResult;

#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
	struct RendererSceneTransactionInitialState
	{
		editor::RendererSceneInitialState publication;
		SceneAsset activeAsset;
		SceneUploadPlan activePlan;
		editor::SceneProjectionOwnerCapability ownerCapability;
	};

	struct ApplyFullSceneSnapshotRequest
	{
		editor::ApplySceneChangeRequest transaction;
		SceneAsset candidateAsset;
		SceneUploadPlan candidatePlan;
		editor::SceneProjectionOwnerCapability ownerCapability;
	};

	struct RendererSceneTransactionInitializationResult
	{
		bool initialized{false};
		editor::SceneApplyError error{editor::SceneApplyError::InvalidState};
		std::string message;
	};

	struct RendererSceneStateSnapshot
	{
		bool initialized{false};
		std::optional<editor::RendererTargetFence> fence;
		editor::SceneDigest activeGenerationDigest{};
		uint64_t generation{0};
		uint64_t descriptorGeneration{0};
		size_t mappingEntryCount{0};
		size_t meshCount{0};
		size_t textureCount{0};
		size_t materialCount{0};
			size_t nodeCount{0};
			uint64_t occurrenceGeneration{0};
			size_t occurrenceCount{0};

		bool operator==(const RendererSceneStateSnapshot&) const = default;
	};
#endif

	struct PassProfileIdentity
	{
		uint64_t frameNumber{};
		uint64_t executionSerial{};
		uint32_t slot{};
		rhi::SubmissionToken submission{};
	};

	struct RuntimeProfileSnapshot
	{
		PassProfileIdentity identity{};
		std::vector<uint8_t> gpuPassAvailable;
		std::vector<std::string> passNames;
		std::vector<double> cpuPassDurationsMs;
		std::vector<double> gpuPassDurationsMs;
		bool gpuValid{false};
	};

	struct GPUCullOverlayObject
	{
		glm::vec3 center{0.0f};
		float radius{0.0f};
		uint32_t flags{0u};
		uint32_t result{shaderio::LGPUCullResultVisible};
	};

	enum class DebugViewportLayout : uint32_t
	{
		Off = 0u,
		Single = 1u,       // Full viewport replaced by quadrantModes[0]
		Split2Up = 2u,     // Left / Right 2-way split (quadrantModes[0] | quadrantModes[1])
		Quad2x2 = 3u,      // 2x2 4-way split (quadrantModes[0..3])
		FiveWayInset = 4u, // 2x2 outer quadrants + centered FinalColor inset
		WipeCompare = 5u,  // Interactive vertical wipe (quadrantModes[0] left vs quadrantModes[1] right)
	};

	struct PTDebugQuadConfig
	{
		bool enabled{false};
		DebugViewportLayout layout{DebugViewportLayout::FiveWayInset};
		// 0=Depth, 1=WorldNormal, 2=Albedo, 3=Roughness/Metallic, 4=RTGI, 5=RTReflection,
		// 6=RTDirectDiffuse, 7=MotionVectors, 8=MaterialAO, 9=HistoryLength, 10=RTDirectSpecular,
		// 11=SceneHDR, 12=SHaRCCache, 13=SHaRCVoxelGrid, 14=RTGIRaw, 15=RTReflectionRaw,
		// 16=RTAO, 17=ReferencePT, 18=ReferenceDiffHeatmap, 19=CSMCascades, 20=EntityID
		std::array<uint32_t, 4> quadrantModes{0u, 1u, 2u, 3u};
		float exposure{1.0f};
		float wipePosition{0.5f};
		float diffGain{4.0f};
	};
} // namespace demo
