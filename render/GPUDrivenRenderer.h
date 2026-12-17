#pragma once

#include "GPUSceneRegistry.h"
#include "GPUDrivenLightResources.h"
#include "GPUMeshletBuffer.h"
#include "HiZDepthPyramid.h"
#include "IBLResources.h"
#include "MeshletConverter.h"
#include "rt/AccelerationStructureManager.h"
#include "rt/intro/IntroHybridPipeline.h"
#include "rt/intro/ReferenceConstants.h"
#include "rt/intro/ReferenceTarget.h"
#include "rt/intro/SHaRCRenderer.h"
#include "rt/RTHybridTelemetry.h"
#include "rt/RTSubstituteCounters.h"
#include "rt/RTPipeline.h"
#include "rt/RadianceCache.h"
#include "rt/RayScheduler.h"
#include "rt/SignalReconstruction.h"
#include "rt/StochasticDirectLightFeature.h"
#include "scene/GPUGeometryMaterialDB.h"
#include "scene/TemporalSurfaceHistory.h"
#include "passes/GPUDrivenCSMShadowPass.h"
#include "passes/GPUDrivenCullingPass.h"
#include "passes/GPUDrivenDepthPrepass.h"
#include "passes/GPUDrivenDepthPyramidPass.h"
#include "passes/GPUDrivenForwardPass.h"
#include "passes/GPUDrivenGBufferPass.h"
#include "passes/GPUDrivenImguiPass.h"
#include "passes/GPUDrivenClusteredLightCullingPass.h"
#include "passes/GPUDrivenAOPass.h"
#include "passes/GPUDrivenSSRPass.h"
#include "passes/RTGITracePass.h"
#include "passes/SHaRCUpdatePass.h"
#include "passes/SHaRCResolvePass.h"
#include "passes/UnifiedPathTracePass.h"
#include "passes/RTGIDenoisePass.h"
#include "passes/SurfaceHistoryCapturePass.h"
#include "FlaxDDGIResources.h"
#include "FlaxGIDebugModel.h"
#include "passes/GlobalSDFPass.h"
#include "passes/DDGIDebugPass.h"
#include "passes/FlaxDDGIPass.h"
#include "passes/GlobalSurfaceAtlasPass.h"
#include "passes/SurfaceAtlasRasterPass.h"
#include "passes/GPUDrivenShadowAtlasPass.h"
#include "passes/GPUDrivenLightPass.h"
#include "passes/GPUDrivenSkyboxPass.h"
#include "passes/GPUDrivenBloomPrefilterPass.h"
#include "passes/GPUDrivenBloomDownsamplePass.h"
#include "passes/GPUDrivenFinalColorPass.h"
#include "passes/GPUDrivenVelocityPass.h"
#include "passes/GPUDrivenTAAResolvePass.h"
#include "passes/GPUDrivenPresentPass.h"
#include "passes/GPUDrivenVisibilitySortPass.h"
#if !defined(__ANDROID__)
#include "passes/EditorPickingPass.h"
#include "passes/EditorOverlayPass.h"
#endif
#include "PassBindings.h"
#include "DDGIConfig.h"
#include "DrawStream.h"
#include "PassExecutor.h"
#include "PipelineResources.h"
#include "ImGuiOverlayHost.h"
#include "CSMShadowResources.h"
#include "SceneResources.h"
#include "MeshPool.h"
#include "LightResources.h"
#include "VisibilityFrame.h"
#include "VisibilityResources.h"
#include "RenderDevice.h"

#include <imgui.h>

#include "../common/AtomicSharedPtr.h"
#include <array>
#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace demo
{
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
	class GPUDrivenSceneTransactionBridge;
#endif
#if !defined(__ANDROID__)
	struct EditorGpuInteractionDiagnostics final
	{
		uint64_t occurrencePassExecutions{0u};
		uint64_t highlightPassExecutions{0u};
		editor::SelectionRevision lastHighlightSelectionRevision{0u};
		uint32_t lastHighlightOccurrenceCount{0u};
	};
#endif
	enum class GPUDrivenVisibilityOwnership : uint32_t
	{
		cpuBootstrap = 0,
		gpuSortCpuFeedback = 1,
		gpuOwned = 2,
	};

	enum class GPUDrivenOwnershipState : uint32_t
	{
		gpuOwned = 0,
		bridged = 1,
		legacy = 2,
		disabled = 3,
	};

	struct GPUDrivenPassDiagnostic
	{
		std::string name;
		GPUDrivenOwnershipState ownership{GPUDrivenOwnershipState::disabled};
		std::string note;
	};

	struct GPUDrivenResourceOwnershipSummary
	{
		GPUDrivenOwnershipState sceneAttachments{GPUDrivenOwnershipState::disabled};
		GPUDrivenOwnershipState depthPyramid{GPUDrivenOwnershipState::disabled};
		GPUDrivenOwnershipState visibility{GPUDrivenOwnershipState::disabled};
		GPUDrivenOwnershipState lightingResources{GPUDrivenOwnershipState::disabled};
		GPUDrivenOwnershipState shadowResources{GPUDrivenOwnershipState::disabled};
		GPUDrivenOwnershipState materialDescriptors{GPUDrivenOwnershipState::disabled};
	};

	struct GPUDrivenVisibilityDiagnostics
	{
		uint32_t safeObjectCount{0};
		uint32_t currentGPUCullingObjectCount{0};
		uint32_t previousGPUCullingObjectCount{0};
		uint32_t sortInputCount{0};
		uint32_t sortPaddedCount{0};
		uint32_t opaqueCapacity{0};
		uint32_t alphaCapacity{0};
		uint32_t transparentCapacity{0};
		uint32_t sameFrameOpaqueCapacity{0};
		uint32_t sameFrameAlphaCapacity{0};
		uint32_t sameFrameTransparentCapacity{0};
		uint32_t maxMobileTransparentDraws{0};
		bool depthUsesPreviousFrameIndirect{false};
		bool depthUsesSortedBootstrap{false};
		bool gbufferUsesRawCullingStream{false};
		bool gbufferOpaqueAlphaPatchDispatched{false};
		bool transparentPatchDispatched{false};
		bool transparentOrderingCpuSeeded{false};
		bool materialSortKeysCpuSeeded{false};
		bool transparentCapacityOverflow{false};
	};

	struct GPUDrivenHiZDiagnostics
	{
		uint32_t sourceWidth{0};
		uint32_t sourceHeight{0};
		uint32_t pyramidWidth{0};
		uint32_t pyramidHeight{0};
		uint32_t mipCount{0};
		uint32_t fullMipCount{0};
		uint32_t policyDownsampleDivisor{0};
		uint32_t policyMaxMipCount{0};
		uint32_t policyMinMipSize{0};
		uint64_t estimatedMemoryBytes{0};
		uint64_t generation{0};
		bool valid{false};
		bool boundForGpuCulling{false};
		bool frustumCullingEnabled{false};
		bool occlusionCullingEnabled{false};
		bool meshletOcclusionEnabled{false};
		bool meshletConeCullingEnabled{false};
		float depthEpsilon{0.0f};
		float conservativeRadiusScale{0.0f};
		float conservativeRadiusBias{0.0f};
		float nearRejectEpsilon{0.0f};
		float largeObjectFootprintThreshold{0.0f};
		float fastCameraFallbackDistance{0.0f};
		float cameraDeltaDistance{0.0f};
		bool fastCameraFallbackTriggered{false};
	};

	struct GPUDrivenPostProcessDiagnostics
	{
		uint32_t displayWidth{0};
		uint32_t displayHeight{0};
		uint32_t internalWidth{0};
		uint32_t internalHeight{0};
		uint32_t outputWidth{0};
		uint32_t outputHeight{0};
		rhi::TextureFormat outputFormat{rhi::TextureFormat::undefined};
		rhi::TextureFormat sceneColorFormat{rhi::TextureFormat::undefined};
		rhi::TextureFormat recommendedHdrFormat{rhi::TextureFormat::rgba16Sfloat};
		std::string outputFormatName;
		std::string sceneColorFormatName;
		std::string recommendedHdrFormatName;
		uint64_t outputMemoryBytes{0};
		uint64_t sceneColorMemoryBytes{0};
		uint64_t recommendedHdrMemoryBytes{0};
		uint64_t bloomHalfQuarterMemoryBytes{0};
		float fixedExposure{1.0f};
		float adaptiveExposureTarget{0.18f};
		float minAutoExposure{0.25f};
		float maxAutoExposure{4.0f};
		float bloomIntensity{0.35f};
		float bloomThreshold{0.0f};
		float colorSaturation{1.0f};
		float colorContrast{1.0f};
		float colorGamma{1.0f};
		float colorLutStrength{0.0f};
		float vignetteIntensity{0.0f};
		float lensDirtIntensity{0.0f};
		float taaBlendWeight{0.90f};
		float taaJitterScale{1.0f};
		float renderScale{1.0f};
		uint32_t upscaleMode{0};
		bool hdrSceneColorActive{false};
		bool mobileHdrRecommended{true};
		bool toneMapInLightPass{true};
		bool finalColorPassActive{false};
		bool velocityBufferActive{false};
		bool taaPassActive{false};
		bool taaHistoryValid{false};
		bool temporalUpscalingActive{false};
		bool internalRenderScaleBlocked{false};
		bool exposurePassActive{false};
		bool adaptiveExposureActive{false};
		bool bloomPassActive{false};
		bool colorGradingLutActive{false};
		bool lensEffectsActive{false};
	};

	struct GPUDrivenIBLDiagnostics
	{
		uint32_t width{0};
		uint32_t height{0};
		uint32_t mipCount{0};
		rhi::TextureFormat format{rhi::TextureFormat::undefined};
		std::string formatName;
		uint64_t estimatedMemoryBytes{0};
		float intensity{0.0f};
		bool enabled{false};
		bool loaded{false};
		bool fallback{true};
		bool irradianceReady{false};
		bool prefilteredReady{false};
		bool brdfLutReady{false};
		bool splitSumReady{false};
		int debugMode{0};
		std::string path;
		std::string sourceMode;
		std::string status;
	};

	struct GPUDrivenClusteredLightingDiagnostics
	{
		uint32_t gridX{0};
		uint32_t gridY{0};
		uint32_t gridZ{0};
		uint32_t clusterCount{0};
		uint32_t maxLightsPerCluster{0};
		uint32_t activePointLights{0};
		uint32_t activeSpotLights{0};
		uint32_t maxPointLights{0};
		uint32_t maxSpotLights{0};
		uint32_t maxOccupancy{0};
		uint32_t overflowClusterCount{0};
		uint32_t appendedLightReferences{0};
		uint64_t clusterMemoryBytes{0};
		uint64_t lightMemoryBytes{0};
		bool enabled{false};
		bool resourcesOwned{false};
		bool descriptorsReady{false};
		bool fallbackActive{true};
	};

	struct GPUDrivenAOReflectionDiagnostics
	{
		uint32_t aoWidth{0};
		uint32_t aoHeight{0};
		uint32_t ssrWidth{0};
		uint32_t ssrHeight{0};
		uint64_t estimatedMemoryBytes{0};
		bool aoEnabled{false};
		bool aoReady{false};
		bool ssrEnabled{false};
		bool ssrReady{false};
	};

	struct GPUDrivenShadowAtlasDiagnostics
	{
		uint32_t atlasWidth{0};
		uint32_t atlasHeight{0};
		uint32_t tileSize{0};
		uint32_t tileCapacity{0};
		uint32_t allocatedTiles{0};
		uint64_t estimatedMemoryBytes{0};
		bool enabled{false};
		bool ready{false};
		bool fallbackToCSM{true};
		std::string status;
	};

	struct GPUDrivenRuntimeStats
	{
		uint32_t objectCount{0};
		uint32_t indirectDrawCount{0};
		uint32_t indirectCommandStride{0};
		uint32_t meshletCount{0};
		uint32_t meshletTriangleCount{0};
		uint32_t sceneUploadCount{0};
		GPUSceneTotals logicalScene{};
		uint64_t sceneTopologyVersion{};
		GPUSceneRegistry::UploadStats lastSceneUpload{};
		uint32_t pendingSceneUpdates{0};
		GPUDrivenSceneAuthority authority{GPUDrivenSceneAuthority::none};
		GPUDrivenIndirectSourceKind indirectSource{GPUDrivenIndirectSourceKind::none};
		bool usesPersistentCullObjects{false};
		bool ownsFullRenderChain{false};
		bool ownsHiZVisibilityChain{false};
		uint64_t hiZGeneration{0};
		GPUDrivenVisibilityOwnership visibilityOwnership{GPUDrivenVisibilityOwnership::cpuBootstrap};
		shaderio::GPUBatchBuildStats batchStats{};
		GPUDrivenResourceOwnershipSummary resourceOwnership{};
		GPUDrivenVisibilityDiagnostics visibilityDiagnostics{};
		GPUDrivenHiZDiagnostics hiZDiagnostics{};
		GPUDrivenPostProcessDiagnostics postProcessDiagnostics{};
		GPUDrivenIBLDiagnostics iblDiagnostics{};
		GPUDrivenClusteredLightingDiagnostics clusteredLightingDiagnostics{};
		GPUDrivenAOReflectionDiagnostics aoReflectionDiagnostics{};
		GPUDrivenShadowAtlasDiagnostics shadowAtlasDiagnostics{};
		std::vector<GPUDrivenPassDiagnostic> passDiagnostics;
	};

#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
	enum class SceneTransactionFailurePoint : uint8_t
	{
		none = 0,
		cpuStaging,
		resourceAllocation,
		descriptorStaging,
		commandRecording,
		queueSubmission,
		prePublication,
		retirementReservation,
		retirementEnqueue,
	};

	struct SceneTransactionConcreteStateSnapshot
	{
		bool initialized{false};
		bool resourceBearing{false};
		uint64_t generation{0};
		uint64_t descriptorGeneration{0};
		uint64_t resourceCount{0};
		uint64_t pendingRetiredGenerationCount{0};
		uint64_t immediatelyDestroyedResourceCount{0};
		uint64_t eventuallyDestroyedResourceCount{0};
		uint64_t queueSubmissionCount{0};
		rhi::SubmissionToken lastSubmissionToken{};
		std::optional<editor::RendererTargetFence> fence;
		editor::RendererSceneMappingSnapshot mapping;
		std::vector<editor::RendererObjectHandle> meshHandles;
		std::vector<editor::RendererObjectHandle> textureHandles;
		std::vector<editor::RendererObjectHandle> materialHandles;
		std::vector<editor::RendererObjectHandle> sceneObjectHandles;
		std::vector<editor::RendererObjectHandle> cameraHandles;
		std::vector<editor::RendererObjectHandle> lightHandles;
		std::optional<glm::mat4> firstNodeWorldTransform;
		std::optional<bool> firstNodeVisibility;
		std::optional<SceneMaterial> firstMaterial;
		std::optional<int32_t> firstPrimitiveMaterialIndex;
		std::optional<SceneCamera> firstCamera;
		std::optional<SceneLight> firstLight;
		uint32_t rendererObjectCount{0};
		uint32_t rendererDrawCount{0};
		uint32_t deferredRegistryUpdateCount{0};
		std::optional<glm::mat4> firstRendererWorldTransform;
		std::optional<bool> firstRendererVisibility;
		std::optional<uint32_t> firstRendererMaterialIndex;
		std::optional<uint32_t> firstPlanInstanceMaterialIndex;
		std::optional<uint32_t> firstPlanDrawMaterialIndex;
		bool rendererStateMatchesGeneration{false};
	};
#endif

	class GPUDrivenRenderer
#if !defined(__ANDROID__)
		: public editor::IEditorPickingPassBackend
#endif
	{
	public:
		explicit GPUDrivenRenderer(rhi::BackendType backend = rhi::defaultBackend());
		explicit GPUDrivenRenderer(std::unique_ptr<rhi::Device> sceneTransactionDevice);
		~GPUDrivenRenderer();

		[[nodiscard]] std::unique_ptr<rhi::Surface> createSurface() const { return m_renderer.createSurface(); }
		void init(void* window, rhi::Surface& surface, bool vSync);
		// H04: initialize the full pipeline graph without a window/Surface/Swapchain;
		// Present and ImGui passes are disabled.
		void initHeadless(rhi::Extent2D extent, rhi::TextureFormat format);
		void shutdown(rhi::Surface& surface);
		void shutdownHeadless();
		void setVSync(bool enabled) { m_renderer.setVSync(enabled); }
		[[nodiscard]] bool getVSync() const { return m_renderer.getVSync(); }

		void setFullscreen(bool enabled, void* platformHandle = nullptr)
		{
			m_renderer.setFullscreen(enabled, platformHandle);
		}

		[[nodiscard]] const char* getSwapchainPresentModeName() const
		{
			return m_renderer.getSwapchainPresentModeName();
		}

		[[nodiscard]] uint32_t getSwapchainImageCount() const { return m_renderer.getSwapchainImageCount(); }
		[[nodiscard]] uint32_t getFrameSlotCount() const { return m_renderer.getFrameResourceCount(); }
		void resize(rhi::Extent2D size);
		void beginUiFrame() { m_imguiHost.beginFrame(); }
		void render(const RenderParams& params);
		void setSceneRenderingSuspended(bool suspended) { m_suspendSceneRendering = suspended; }
		[[nodiscard]] bool isSceneRenderingSuspended() const { return m_suspendSceneRendering; }
		ImGuiRhiRenderer::TextureID registerDebugTexture(rhi::TextureViewHandle view)
		{
			return m_imguiHost.registerDebugTexture(view);
		}
		void unregisterDebugTexture(ImGuiRhiRenderer::TextureID textureId)
		{
			m_imguiHost.unregisterDebugTexture(textureId);
		}

		TextureHandle getViewportTextureHandle() const { return m_renderer.getViewportTextureHandle(); }
		ImTextureID getViewportTextureID(TextureHandle handle) const
		{
			const RenderDevice::ViewportTextureRef ref = m_renderer.resolveViewportTexture(handle);
			switch (ref.kind)
			{
			case RenderDevice::ViewportTextureRef::Kind::viewportAttachment:
				return static_cast<ImTextureID>(m_sceneResources.getImTextureID(ref.attachmentIndex));
			case RenderDevice::ViewportTextureRef::Kind::outputTexture:
				return static_cast<ImTextureID>(m_sceneResources.getOutputTextureImID());
			case RenderDevice::ViewportTextureRef::Kind::none:
			default:
				return ImTextureID{};
			}
		}
		MaterialHandle getMaterialHandle(uint32_t slot) const { return m_renderer.getMaterialHandle(slot); }
		GltfUploadResult uploadGltfModel(const GltfModel& model, rhi::CommandBuffer& cmd);
		SceneUploadResult commitSceneUploadPlan(const SceneAsset& asset, const SceneUploadPlan& plan,
		                                        rhi::CommandBuffer& cmd);
		void uploadGltfModelBatch(const GltfModel& model,
		                          std::span<const uint32_t> textureIndices,
		                          std::span<const uint32_t> materialIndices,
		                          std::span<const uint32_t> meshIndices,
		                          GltfUploadResult& ioResult,
		                          rhi::CommandBuffer& cmd);

		void initializeGltfUploadResult(const GltfModel& model, GltfUploadResult& outResult) const
		{
			m_renderer.initializeGltfUploadResult(model, outResult);
		}

		void destroyGltfResources(const GltfUploadResult& result);
		void updateMeshTransform(MeshHandle handle, const glm::mat4& transform);
		void updateSceneInstanceTransform(uint32_t instanceIndex, const glm::mat4& transform);
		[[nodiscard]] bool removeSceneInstance(uint32_t instanceIndex);
		void syncActiveSceneRuntimeState(SceneUploadResult& ioResult) const;

#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		[[nodiscard]] RendererSceneTransactionInitializationResult
		initializeSceneTransactions(RendererSceneTransactionInitialState initialState) noexcept;
		// Scene replacement is the only production boundary allowed to tear down
		// the transaction publisher. The implementation drains in-flight readers
		// before releasing a published private generation.
		void resetSceneTransactions() noexcept;
		[[nodiscard]] editor::SceneApplyResult
		applySceneChanges(const editor::ApplySceneChangeRequest& request) noexcept;
		[[nodiscard]] editor::SceneApplyResult
		applyFullSceneSnapshot(const ApplyFullSceneSnapshotRequest& request) noexcept;
		[[nodiscard]] RendererSceneStateSnapshot activeSceneState() const noexcept;
		[[nodiscard]] editor::SceneDeltaCounterSnapshot sceneDeltaCounters() const noexcept;
		[[nodiscard]] SceneTransactionConcreteStateSnapshot
		sceneTransactionConcreteState() const;
		void setSceneTransactionFailurePoint(
			SceneTransactionFailurePoint point,
			uint32_t submissionIndex = 0u) noexcept;
		[[nodiscard]] uint64_t collectSceneTransactionGarbage() noexcept;
		[[nodiscard]] uint64_t sceneTransactionVisibleGeneration() const noexcept;
		[[nodiscard]] editor::RendererInstanceId editorRendererIdentity() const noexcept
		{
			return m_editorRendererIdentity;
		}
		[[nodiscard]] editor::RendererDeviceId editorDeviceIdentity() const noexcept
		{
			return m_editorDeviceIdentity;
		}
#endif

#if !defined(__ANDROID__)
		[[nodiscard]] editor::EditorPickingBackendSubmission
		enqueue(const editor::EditorPickRequest& request) noexcept override;
		[[nodiscard]] std::optional<editor::EditorPickingBackendReadback>
		pollOne() noexcept override;
		void cancel(editor::EditorPickingPassTicket ticket) noexcept override;
		void retireReadback(editor::EditorPickingPassTicket ticket,
		                    rhi::SubmissionToken submission) noexcept override;
		[[nodiscard]] std::optional<std::pair<editor::EditorPickFence, uint64_t>>
		editorPickPublication() const noexcept;
		[[nodiscard]] editor::SceneRenderOccurrenceSnapshot
		editorOccurrenceSnapshot(
			const editor::EditorPickRequest& request) const noexcept;
		[[nodiscard]] std::optional<editor::RenderOccurrenceRecord>
		editorResolveOccurrence(const editor::EditorPickFence& fence,
		                        uint64_t occurrenceGeneration,
		                        editor::RenderOccurrenceId occurrence) const noexcept;
		[[nodiscard]] std::optional<editor::RenderOccurrenceRecord>
		editorResolveOccurrence(const editor::EditorPickFence& fence,
		                        uint64_t occurrenceGeneration,
		                        editor::PrimitiveOccurrenceKey occurrence) const noexcept;
		[[nodiscard]] bool editorNodeHighlightEligible(
			const editor::EditorPickFence& fence,
			uint64_t occurrenceGeneration, editor::NodeId node) const noexcept;
		[[nodiscard]] bool editorPickingBusy() const noexcept;
		[[nodiscard]] EditorGpuInteractionDiagnostics
		editorInteractionDiagnostics() const noexcept;
		[[nodiscard]] bool editorOverlayAvailable() const noexcept;
		[[nodiscard]] EditorOverlayPassDiagnostics
		editorOverlayDiagnostics() const noexcept;
		[[nodiscard]] bool setEditorHighlight(
			const editor::SceneSelectionValue& selection,
			editor::SelectionRevision revision) noexcept;
		void clearEditorHighlight() noexcept;
		void invalidateEditorPickingPublication() noexcept;
		void executeEditorOccurrencePass(const PassContext& context);
		void executeEditorHighlightPass(const PassContext& context);
#endif

		void executeUploadCommand(std::function<void(rhi::CommandBuffer&)> uploadFn)
		{
			m_sceneUploadRecorded = false;
			try
			{
				m_renderer.executeUploadCommand(std::move(uploadFn));
			}
			catch (...)
			{
				if (m_sceneUploadRecorded)
					m_sceneUploadPending = true;
				m_sceneUploadRecorded = false;
				throw;
			}
			if (m_sceneUploadRecorded)
			{
				m_sceneRegistry.commitUpdates();
				m_runtimeStats.lastSceneUpload = m_sceneRegistry.lastUpload();
				m_sceneUploadRecorded = false;
			}
		}

		void waitForIdle();
		[[nodiscard]] bool loadDDGIMeshSDF(const std::filesystem::path& path, std::string& outError);
		void setDDGIEnabled(bool enabled);
		[[nodiscard]] bool isDDGIEnabled() const { return getDDGIConfig().enabled; }
		[[nodiscard]] bool isFlaxStyleDDGIRequested() const
		{
			return getDDGIConfig().enabled;
		}
		[[nodiscard]] bool isDDGIProbeDataPathEnabled() const
		{
			// RTGI and Reference PT both replace the DDGI probe data path (FlaxDDGI / global SDF);
			// keep FlaxDDGI only as the non-RT software fallback.
			if (isRTGIEnabled() || m_introSchedule.mode == IntroMode::Reference)
				return false;
			return getDDGIConfig().enabled;
		}
		[[nodiscard]] bool isGlobalSurfaceAtlasRequested() const
		{
			if (isRTGIEnabled())
				return false;
			const DDGIConfig& config = getDDGIConfig();
			return config.enabled && config.enableGlobalSurfaceAtlas;
		}
		[[nodiscard]] bool hasDDGIMeshSDF() const { return m_ddgiMeshSDFLoaded; }
		void resetDDGIHistory();
		[[nodiscard]] DDGIConfig getEditableDDGIConfig() const { return getDDGIConfig(); }
		void setEditableDDGIConfig(const DDGIConfig& config);
		[[nodiscard]] FlaxGIDebugStatus getFlaxGIDebugStatus() const;
		[[nodiscard]] FlaxGIDebugSnapshot getFlaxGIDebugSnapshot() const;
		[[nodiscard]] FlaxGIDebugViewSet getFlaxGIDebugViewSet() const;
		[[nodiscard]] FlaxGIOutputSelection getFlaxDDGIPublishedOutputSelection() const;
		[[nodiscard]] FlaxDDGIResources& getFlaxDDGIResources() { return m_flaxDDGIResources; }
		[[nodiscard]] const FlaxDDGIResources& getFlaxDDGIResources() const { return m_flaxDDGIResources; }
		[[nodiscard]] const std::vector<DDGICascadeDesc>& getFlaxDDGICascadeDescs() const { return m_flaxDDGICascades; }
		[[nodiscard]] GlobalSurfaceAtlasPass* getSurfaceAtlasPass() { return &m_surfaceAtlasPass; }
		[[nodiscard]] const GlobalSurfaceAtlasPass* getSurfaceAtlasPass() const { return &m_surfaceAtlasPass; }
	[[nodiscard]] const glm::vec3& getFlaxLastCameraPosition() const { return m_flaxLastCameraPosition; }
	[[nodiscard]] const glm::vec3& getCachedLightDirection() const { return m_cachedLightDirection; }
	[[nodiscard]] const glm::vec3& getCachedLightColor() const { return m_cachedLightColor; }
	[[nodiscard]] const std::vector<shaderio::FlaxDDGIRadianceSource>& getFlaxRadianceSources() const
	{
		return m_flaxRadianceSources;
	}
	void disarmFlaxSingleStep();
	void rebuildSurfaceAtlasObjects();

		[[nodiscard]] const shaderio::GPUCullStats& getLastGPUCullingStats() const
		{
			return m_renderer.getLastGPUCullingStats();
		}

		[[nodiscard]] const shaderio::GPUCullDrawCounts& getLastGPUCullingDrawCounts() const
		{
			return m_renderer.getLastGPUCullingDrawCounts();
		}

		[[nodiscard]] bool isGPUCullingStatsValid() const { return m_renderer.isGPUCullingStatsValid(); }

		// Forwards to the render device, which owns the output texture and the staging path.
		void requestOutputTextureDump(const char* path) { m_renderer.requestOutputTextureDump(path); }
		void requestOutputTextureHdrDump(const char* path) { m_renderer.requestOutputTextureHdrDump(path); }
		bool flushPendingOutputTextureHdrDump() { return m_renderer.flushPendingOutputTextureHdrDump(); }
		bool flushPendingOutputTextureDump() { return m_renderer.flushPendingOutputTextureDump(); }

		[[nodiscard]] const std::vector<GPUCullOverlayObject>& getLastGPUCullingOverlayObjects() const
		{
			return m_renderer.getLastGPUCullingOverlayObjects();
		}

		// Capture only, after the measured window and before another frame can reuse its slot.
		void reportSubmittedSceneStats() const;
		[[nodiscard]] const GPUDrivenRuntimeStats& getRuntimeStats() const { return m_runtimeStats; }
		[[nodiscard]] bool isTAAHistoryValid() const { return m_taaHistoryValid; }
		[[nodiscard]] bool isMetalFxHistoryValid() const { return m_metalFxHistoryValid; }
		void setMetalFxHistoryValid(bool valid) { m_metalFxHistoryValid = valid; }
		[[nodiscard]] bool didTAAResolveWriteHistoryThisFrame() const
		{
			return m_taaHistoryWrittenThisFrame;
		}

		void markTAAResolveHistoryWrittenThisFrame();

		[[nodiscard]] RuntimeProfileSnapshot getRuntimeProfileSnapshot() const;
		[[nodiscard]] rhi::RHIHotPathCounters getRhiHotPathCounters() const noexcept
		{
			return m_renderer.getRhiHotPathCounters();
		}
		void resetRhiHotPathCounters() noexcept
		{
			m_renderer.resetRhiHotPathCounters();
		}

		[[nodiscard]] const std::vector<shaderio::DebugLineVertex>& getDebugLineVertices() const
		{
			return m_renderer.getDebugLineVertices();
		}

		[[nodiscard]] rhi::BufferHandle getTransientBufferHandle(uint32_t frameIndex) const
		{
			return m_renderer.getTransientBufferHandle(frameIndex);
		}

		[[nodiscard]] shaderio::ShadowUniforms* getShadowUniformsData()
		{
			return m_csmShadowResources.getShadowUniformsData();
		}
		[[nodiscard]] const shaderio::ShadowUniforms* getShadowUniformsData() const
		{
			return m_csmShadowResources.getShadowUniformsData();
		}
		[[nodiscard]] CSMShadowResources& getCSMShadowResources() { return m_csmShadowResources; }
		[[nodiscard]] const CSMShadowResources& getCSMShadowResources() const { return m_csmShadowResources; }

		[[nodiscard]] rhi::TextureViewHandle getCSMCascadeViewHandle(uint32_t cascadeIndex) const
		{
			return cascadeIndex < m_csmCascadeViewHandles.size()
				       ? m_csmCascadeViewHandles[cascadeIndex]
				       : rhi::TextureViewHandle{};
		}

		[[nodiscard]] rhi::TextureViewHandle getShadowMapView() const
		{
			return m_csmCascadeArrayViewHandle;
		}

		[[nodiscard]] uint32_t getPersistentObjectCount() const { return m_visibilityInputs.objectCount; }
		[[nodiscard]] bool isExperimentalMeshletPathEnabled() const { return m_enableExperimentalMeshletPath; }

		[[nodiscard]] bool isMeshletRenderingActive() const
		{
			return m_enableExperimentalMeshletPath && m_meshletBuffer.getMeshletCount() > 0u
				&& m_meshletBuffer.getMeshletIndexBufferRHIHandle().isValid();
		}

		[[nodiscard]] rhi::BufferHandle getMeshletIndexBufferRHIHandle() const
		{
			return m_meshletBuffer.getMeshletIndexBufferRHIHandle();
		}

		// Stable RHI handles for the scene's shadow packed vertex/index buffers (rebound
		// when the active upload result changes). Consumed by CSM / shadow-atlas passes.
		[[nodiscard]] rhi::BufferHandle getShadowPackedVertexBufferRHIHandle() const
		{
			return m_shadowPackedVertexBufferRHI;
		}

		[[nodiscard]] rhi::BufferHandle getShadowPackedIndexBufferRHIHandle() const
		{
			return m_shadowPackedIndexBufferRHI;
		}

		[[nodiscard]] bool tryGetMeshDrawIndex(MeshHandle handle, uint32_t& outDrawIndex) const;
		[[nodiscard]] bool tryGetMeshHandleForDrawIndex(uint32_t drawIndex, MeshHandle& outHandle) const;
		[[nodiscard]] std::span<const uint32_t> getOpaqueDrawIndices() const;
		[[nodiscard]] std::span<const uint32_t> getAlphaTestDrawIndices() const;
		[[nodiscard]] std::span<const uint32_t> getTransparentDrawIndices() const;
		// Transaction generations own private geometry buffers and cannot use the
		// legacy shared-arena MDI stream. Raster passes use these immutable views to
		// submit one direct draw per active transaction occurrence.
		[[nodiscard]] bool hasActiveSceneTransactionState() const noexcept;
		[[nodiscard]] std::span<const SceneUploadResult::SceneDrawRecord>
		getActiveSceneTransactionDrawRecords() const noexcept;
		[[nodiscard]] const MeshRecord*
		tryGetActiveSceneTransactionMesh(MeshHandle handle) const noexcept;

		// Builds the scene BLAS/TLAS plus the unified RT geometry/material DB from one
		// scene upload. `isSceneTransaction` selects the mesh lookup and texture-view
		// source used by the packed material records. Returns true when the TLAS exists.
		bool rebuildRayTracingScene(const SceneUploadResult& upload, bool isSceneTransaction,
		                            const char* logTag);
		[[nodiscard]] GPUGeometryMaterialDB::MaterialResolve resolveRTMaterialForDraw(
			const SceneUploadResult::SceneDrawRecord& drawRecord, const MeshRecord& mesh,
			const SceneUploadResult* upload) const;
		[[nodiscard]] std::span<const shaderio::DrawUniforms>
		getActivePersistentDrawUniforms() const noexcept;
		[[nodiscard]] MeshPool& getMeshPool() { return m_sceneMeshPool; }
		[[nodiscard]] const MeshPool& getMeshPool() const { return m_sceneMeshPool; }
		[[nodiscard]] SceneResources& getSceneResources() { return m_sceneResources; }
		[[nodiscard]] const SceneResources& getSceneResources() const { return m_sceneResources; }

		[[nodiscard]] PipelineHandle getDepthPrepassOpaquePipelineHandle() const
		{
			return m_pipelineResources.getDepthPrepassOpaquePipelineHandle();
		}

		[[nodiscard]] PipelineHandle getDepthPrepassAlphaTestPipelineHandle() const
		{
			return m_pipelineResources.getDepthPrepassAlphaTestPipelineHandle();
		}

		[[nodiscard]] PipelineHandle getDepthPrepassOpaqueMDIPipelineHandle() const
		{
			return m_pipelineResources.getDepthPrepassOpaqueMDIPipelineHandle();
		}

		[[nodiscard]] PipelineHandle getDepthPrepassAlphaTestMDIPipelineHandle() const
		{
			return m_pipelineResources.getDepthPrepassAlphaTestMDIPipelineHandle();
		}

		[[nodiscard]] PipelineHandle getGBufferOpaquePipelineHandle() const
		{
			return m_pipelineResources.getGBufferOpaquePipelineHandle();
		}

		[[nodiscard]] PipelineHandle getGBufferAlphaTestPipelineHandle() const
		{
			return m_pipelineResources.getGBufferAlphaTestPipelineHandle();
		}

		[[nodiscard]] PipelineHandle getGBufferOpaqueMDIPipelineHandle() const
		{
			return m_pipelineResources.getGBufferOpaqueMDIPipelineHandle();
		}

		[[nodiscard]] PipelineHandle getGBufferAlphaTestMDIPipelineHandle() const
		{
			return m_pipelineResources.getGBufferAlphaTestMDIPipelineHandle();
		}

		[[nodiscard]] PipelineHandle getLightPipelineHandle() const { return m_gpuDrivenLightHdrPipeline; }

		[[nodiscard]] PipelineHandle getGPUDrivenLightHdrPipelineHandle() const
		{
			return m_gpuDrivenLightHdrPipeline;
		}

		[[nodiscard]] PipelineHandle getGPUDrivenSkyboxPipelineHandle() const
		{
			return m_gpuDrivenSkyboxPipeline;
		}

		[[nodiscard]] PipelineHandle getBloomPrefilterPipelineHandle() const
		{
			return m_gpuDrivenBloomPrefilterPipeline;
		}

		[[nodiscard]] PipelineHandle getBloomDownsamplePipelineHandle() const
		{
			return m_gpuDrivenBloomDownsamplePipeline;
		}

		[[nodiscard]] PipelineHandle getBloomUpsamplePipelineHandle() const
		{
			return m_gpuDrivenBloomUpsamplePipeline;
		}

		[[nodiscard]] PipelineHandle getFinalColorPipelineHandle() const
		{
			return m_gpuDrivenFinalColorPipeline;
		}

		[[nodiscard]] PipelineHandle getVelocityPipelineHandle() const
		{
			return m_gpuDrivenVelocityPipeline;
		}

		[[nodiscard]] PipelineHandle getTAAResolvePipelineHandle() const
		{
			// Bloom/Final use this handle as the current-frame TAA source gate.
			// Do not expose the history-writing pipeline until the resolve draw has
			// actually been recorded for this frame.
			return m_taaHistoryWrittenThisFrame ? m_gpuDrivenTAAResolvePipeline : PipelineHandle{};
		}

		[[nodiscard]] PipelineHandle getTAAResolveExecutionPipelineHandle() const
		{
			return m_gpuDrivenTAAResolvePipeline;
		}


		[[nodiscard]] PipelineHandle getForwardMDIPipelineHandle() const
		{
			return m_pipelineResources.getForwardMDIPipelineHandle();
		}

		[[nodiscard]] PipelineHandle getCSMShadowPipelineHandle() const
		{
			return m_pipelineResources.getCSMShadowPipelineHandle();
		}

		[[nodiscard]] PipelineHandle getCSMShadowOpaquePipelineHandle() const
		{
			return m_pipelineResources.getCSMShadowOpaquePipelineHandle();
		}

		[[nodiscard]] PipelineHandle getShadowCullingPipelineHandle() const
		{
			return m_pipelineResources.getShadowCullingPipelineHandle();
		}

		[[nodiscard]] PipelineHandle getDebugPipelineHandle() const
		{
			return m_pipelineResources.getDebugPipelineHandle();
		}

		[[nodiscard]] PipelineHandle getGPUCullingDebugPipelineHandle() const
		{
			return m_pipelineResources.getGPUCullingDebugPipelineHandle();
		}

		[[nodiscard]] PipelineHandle getGPUCullingPipelineHandle() const
		{
			return m_pipelineResources.getGPUCullingPipelineHandle();
		}

		[[nodiscard]] rhi::ArgumentTableHandle getGPUCullingArgumentTable(uint32_t frameIndex) const
		{
			return m_renderer.getGPUCullingArgumentTable(frameIndex);
		}

		[[nodiscard]] rhi::ArgumentTableHandle getShadowCullingArgumentTable(uint32_t frameIndex) const
		{
			return m_renderer.getShadowCullingArgumentTable(frameIndex);
		}

		[[nodiscard]] rhi::ArgumentTableHandle getGraphicsMaterialArgumentTable() const
		{
			return m_renderer.getGraphicsMaterialArgumentTable();
		}

		[[nodiscard]] bool getIBLEnvironmentLoaded() const { return m_iblEnvironmentLoaded; }
		[[nodiscard]] bool getIBLUsingFallback() const { return m_iblUsingFallback; }
		[[nodiscard]] rhi::TextureViewHandle getIBLEnvironmentView() const { return m_iblEnvironmentView; }
		[[nodiscard]] bool isIBLEnvironmentEnabledForFlax() const { return m_cachedIBLEnvironmentEnabled; }
		[[nodiscard]] float getIBLEnvironmentIntensityForFlax() const { return m_cachedIBLEnvironmentIntensity; }
		[[nodiscard]] rhi::TextureFormat getIBLEnvironmentFormat() const;

		[[nodiscard]] rhi::Extent2D getIBLEnvironmentExtent() const
		{
			return rhi::Extent2D{m_iblEnvironmentExtent.width, m_iblEnvironmentExtent.height};
		}

		[[nodiscard]] uint32_t getIBLEnvironmentMipCount() const { return m_iblEnvironmentMipCount; }
		[[nodiscard]] uint64_t getIBLEnvironmentEstimatedBytes() const { return m_iblEnvironmentEstimatedBytes; }
		[[nodiscard]] const std::string& getIBLEnvironmentPath() const { return m_iblEnvironmentPath; }
		[[nodiscard]] const std::string& getIBLEnvironmentStatus() const { return m_iblEnvironmentStatus; }

		[[nodiscard]] rhi::ArgumentTableHandle getLightCoarseCullingArgumentTable(uint32_t frameIndex) const
		{
			return frameIndex < m_lightCoarseCullingArgumentTables.size()
				       ? m_lightCoarseCullingArgumentTables[frameIndex]
				       : rhi::ArgumentTableHandle{};
		}

		[[nodiscard]] rhi::ArgumentTableHandle getCurrentLightCullingArgumentTable() const;

		[[nodiscard]] PipelineHandle getClusteredLightCullingPipelineHandle() const
		{
			return m_clusteredLightCullingPipeline;
		}

		[[nodiscard]] rhi::BufferHandle getClusterStatsReadbackBufferHandle(
			uint32_t frameIndex) const
		{
			return m_lightResources.getClusterStatsReadbackBuffer(frameIndex);
		}

		// Stats buffer (binding 8) registered as owned=false handle alongside the coarse-culling table.
		[[nodiscard]] rhi::BufferHandle getClusterStatsBufferHandle(uint32_t frameIndex) const
		{
			const size_t idx = static_cast<size_t>(frameIndex) * 9u + 8u;
			return idx < m_lightCoarseCullingBufferHandles.size()
				       ? m_lightCoarseCullingBufferHandles[idx]
				       : rhi::BufferHandle{};
		}

		[[nodiscard]] rhi::Extent2D getPhase7HalfExtent() const
		{
			return rhi::Extent2D{m_phase7HalfExtent.width, m_phase7HalfExtent.height};
		}

		[[nodiscard]] rhi::Extent2D getSceneViewDepthExtent() const { return m_frameTargets.surface.sceneDepthExtent; }
		[[nodiscard]] rhi::TextureHandle getAORawImageHandle() const { return m_aoRawImage; }
		[[nodiscard]] rhi::TextureHandle getAODenoisedImageHandle() const { return m_aoDenoisedImage; }

		// --- Pure ray-traced GI (RTGI) ---
		[[nodiscard]] rhi::TextureViewHandle getRTGIView() const { return m_rtgiDiffuseRawView; }
		// P0-2: emissive instances available for area-light NEE (0 = feature off, hit emission only).
		[[nodiscard]] uint32_t getEmissiveLightCount() const
		{
			return m_geometryMaterialDB.getEmissiveLightCount();
		}
		[[nodiscard]] rhi::BufferHandle getEmissiveLightBuffer() const
		{
			return m_geometryMaterialDB.getEmissiveLightBuffer();
		}
		[[nodiscard]] rhi::Extent2D getRTGITraceExtent() const { return m_rtgiTraceExtent; }
		[[nodiscard]] PipelineHandle getRTGIPipelineHandle() const { return m_rtgiPipeline; }
		[[nodiscard]] PipelineHandle getRTReflectionPipelineHandle() const { return m_rtReflectionPipeline; }
		// Step 6 unified indirect (T027). Null when the offline MSC kernel was not built.
		[[nodiscard]] PipelineHandle getIntroIndirectPipelineHandle() const
		{
			return m_introIndirectPipeline;
		}
		[[nodiscard]] rhi::TextureViewHandle getRTReflectionRawView() const { return m_rtReflectionRawView; }
		[[nodiscard]] TemporalSurfaceHistory& getTemporalSurfaceHistory() { return m_temporalSurfaceHistory; }
		[[nodiscard]] const TemporalSurfaceHistory& getTemporalSurfaceHistory() const { return m_temporalSurfaceHistory; }
		[[nodiscard]] rhi::TextureViewHandle getRTGIPrevDepthView() const
		{
			return m_temporalSurfaceHistory.getPrevDepthView();
		}
		[[nodiscard]] const SignalReconstruction& getSignalReconstruction() const { return m_signalReconstruction; }
		[[nodiscard]] SignalReconstruction& getSignalReconstruction() { return m_signalReconstruction; }
		[[nodiscard]] const RadianceCache& getRadianceCache() const { return m_radianceCache; }
		[[nodiscard]] RadianceCache& getRadianceCache() { return m_radianceCache; }
		[[nodiscard]] const RayScheduler& getRayScheduler() const { return m_rayScheduler; }
		[[nodiscard]] RayScheduler& getRayScheduler() { return m_rayScheduler; }
		[[nodiscard]] const StochasticDirectLightFeature& getStochasticDirectLightFeature() const
		{
			return m_stochasticDirectLightFeature;
		}
		[[nodiscard]] StochasticDirectLightFeature& getStochasticDirectLightFeature()
		{
			return m_stochasticDirectLightFeature;
		}
		[[nodiscard]] bool isHybridRTDirectLightingActive() const
		{
			return m_introSchedule.mode != IntroMode::Reference
				&& getDDGIConfig().hybridRTDirectLightingEnabled
				&& m_stochasticDirectLightFeature.isDirectLightReady()
				&& m_asManager.isValid()
				&& !isRTGIFurnaceEnabled();
		}
		[[nodiscard]] bool isRTAOActive() const
		{
			return m_introSchedule.mode != IntroMode::Reference
				&& getDDGIConfig().rtaoEnabled
				&& !isRTGIEnabled()
				&& m_stochasticDirectLightFeature.isRTAOReady()
				&& m_asManager.isValid();
		}
		// Bitmask of debug signals actively available for the in-viewport DebugView compositor:
		// bit0 = RTGI diffuse, bit1 = RT reflections, bit2 = Stochastic RT direct lighting,
		// bit3 = SHaRC cache, bit4 = RTAO, bit5 = Reference PT accumulator, bit6 = Entity/Occurrence ID,
		// bit7 = analytic local lights present (DebugView modes 21..23).
		[[nodiscard]] uint32_t getActivePTDebugSignalMask() const
		{
			uint32_t mask = 0u;
			if (!m_introReferenceTarget.view().isNull() && m_introReferenceState.accumulatedSamples > 0u)
			{
				mask |= 32u;
			}
			if (m_editorPickingTarget && !m_editorPickingTarget->tokenView.isNull()
			    && m_editorPickingTarget->tokenState == rhi::ResourceState::ShaderRead)
			{
				mask |= 64u;
			}
			// Local analytic light diagnostics (DebugView modes 21..23, T008/FR-003). Set before the
			// Reference early-out because Reference mode samples the same light list.
			if (getActivePointLightCount() + getActiveSpotLightCount() > 0u)
			{
				mask |= 128u;
			}
			if (m_introSchedule.mode == IntroMode::Reference)
			{
				return mask;
			}
			if (isRTGIEnabled())
			{
				mask |= 1u;
				if (getDDGIConfig().rtgiReflectionsEnabled && !m_rtReflectionResolvedView.isNull())
				{
					mask |= 2u;
				}
			}
			if (isHybridRTDirectLightingActive())
			{
				mask |= 4u;
			}
			if (isSHaRCActive() && m_sharcRenderer.isReady())
			{
				mask |= 8u;
				if (m_introSchedule.runs(IntroPass::UnifiedIndirect) && !getIntroIndirectPipelineHandle().isNull()
					&& !m_rtReflectionRawView.isNull() && m_hybridTelemetry.isReady())
					mask |= 256u;
			}
			if (isRTAOActive())
			{
				mask |= 16u;
			}
			return mask;
		}
		[[nodiscard]] bool sharcPairViewRequested() const;
		[[nodiscard]] bool isSHaRCActive() const
		{
			return m_introSchedule.mode != IntroMode::Reference
				&& getDDGIConfig().radianceCacheEnabled
				&& isRTGIEnabled()
				&& !isRTGIFurnaceEnabled();
		}
		// Feature 002 T024/T026: creates the SHaRC cache buffers/pipelines. Must run at a frame boundary
		// (no command buffer recording) because it allocates persistent GPU objects and argument tables.
		bool ensureSHaRCResources();
		// Substitute accounting (SC-007 / SC-009): passes report whether the frame schedule let
		// them record. Cumulative for the session; the metrics window diffs nothing because the
		// question ("does Step N run the raster shadow pass at all?") is answered by 0 vs non-zero.
		void noteSubstituteExecuted(RTSubstituteWork substitute) noexcept
		{
			++m_substituteCounters.executed[static_cast<uint32_t>(substitute)];
		}
		void noteSubstituteSuppressed(RTSubstituteWork substitute) noexcept
		{
			++m_substituteCounters.suppressed[static_cast<uint32_t>(substitute)];
		}
		[[nodiscard]] const RTSubstituteCounters& getSubstituteCounters() const noexcept
		{
			return m_substituteCounters;
		}
		// The metrics window reports work done *inside the window*, not including the startup
		// frame that is recorded before the automation schedule is applied.
		void resetSubstituteCounters() noexcept { m_substituteCounters = {}; }

		[[nodiscard]] RTHybridTelemetry& getHybridTelemetry() noexcept { return m_hybridTelemetry; }
		[[nodiscard]] const RTHybridTelemetry& getHybridTelemetry() const noexcept
		{
			return m_hybridTelemetry;
		}
		[[nodiscard]] SHaRCRenderer& getSHaRCRenderer() { return m_sharcRenderer; }
		[[nodiscard]] const SHaRCRenderer& getSHaRCRenderer() const { return m_sharcRenderer; }

		// True when at least one active pass traces rays against the scene acceleration
		// structure this frame (RTGI diffuse/specular, Stochastic RT direct lighting,
		// RTAO, or FlaxDDGI hardware-RT probes). A plain raster/software-GI session keeps
		// this false so it never pays BLAS compaction, TLAS builds, or RT geometry packing
		// -- and GPU captures of such a frame contain no acceleration-structure work for
		// external tools to choke on.
		[[nodiscard]] bool needsRayTracingScene() const
		{
			if (isRTGIFurnaceEnabled())
			{
				return true;
			}
			// Feature 002: Reference mode traces its own paths, so it needs the scene acceleration
			// structure even though every realtime substitute is suppressed (suppressed=0x1F). Without
			// this the reference pass had no TLAS to trace against and silently never dispatched.
			if (m_introSchedule.mode == IntroMode::Reference)
			{
				return true;
			}
			const DDGIConfig& cfg = getDDGIConfig();
			return cfg.rtgiEnabled || cfg.hybridRTDirectLightingEnabled
				|| cfg.rtaoEnabled || cfg.flaxGIHardwareRayTracing;
		}
		[[nodiscard]] RenderDevice& getRenderDevice() { return m_renderer; }
		[[nodiscard]] rhi::TextureViewHandle getRTGIHistoryView(uint32_t i) const { return m_rtgiDiffuseHistoryView[i]; }
		[[nodiscard]] rhi::TextureViewHandle getRTReflectionHistoryView(uint32_t i) const { return m_rtReflectionHistoryView[i]; }
		[[nodiscard]] rhi::TextureViewHandle getRTGIDiffuseResolvedView() const { return m_rtgiDiffuseResolvedView; }
		[[nodiscard]] rhi::TextureViewHandle getRTReflectionResolvedView() const { return m_rtReflectionResolvedView; }
		[[nodiscard]] rhi::TextureHandle getRTGIDiffuseRawImage() const { return m_rtgiDiffuseRaw; }
		[[nodiscard]] rhi::TextureHandle getRTReflectionRawImage() const { return m_rtReflectionRaw; }
		[[nodiscard]] rhi::TextureHandle getRTGIHistoryImage(uint32_t i) const { return m_rtgiDiffuseHistory[i]; }
		[[nodiscard]] rhi::TextureHandle getRTReflectionHistoryImage(uint32_t i) const { return m_rtReflectionHistory[i]; }
		[[nodiscard]] rhi::TextureHandle getRTGIDiffuseResolvedImage() const { return m_rtgiDiffuseResolved; }
		[[nodiscard]] rhi::TextureHandle getRTReflectionResolvedImage() const { return m_rtReflectionResolved; }
		[[nodiscard]] rhi::SamplerHandle getLinearClampSampler() const { return m_linearClampSamplerHandle; }
		[[nodiscard]] rhi::SamplerHandle getLinearRepeatSampler() const { return m_linearRepeatSamplerHandle; }
		[[nodiscard]] bool isRTGIEnabled() const;
		struct RTGITraceTables
		{
			rhi::ArgumentTableHandle srv{};
			rhi::ArgumentTableHandle uav{};
			rhi::ArgumentTableHandle sampler{};
			rhi::ArgumentTableHandle cbv{};
		};
		[[nodiscard]] RTGITraceTables acquireRTGITraceArgumentTables(
			uint32_t frameIndex,
			uint32_t passVariantIndex,
			rhi::TextureViewHandle environmentView,
			rhi::TextureViewHandle gbufferPackedView,
			rhi::TextureViewHandle sceneDepthView,
			rhi::BufferHandle instanceShadingBuffer,
			rhi::TextureViewHandle gbuffer0View,
			rhi::BufferHandle vertexArenaBuffer,
			rhi::BufferHandle indexArenaBuffer,
			rhi::BufferHandle pointLightBuffer,
			rhi::BufferHandle spotLightBuffer,
			rhi::TextureViewHandle prevHDRView,
			rhi::AccelerationStructureHandle tlas,
			rhi::TextureViewHandle prevDepthView,
			rhi::BufferHandle materialBuffer,
			rhi::BufferHandle activeReflectionTilesBuffer,
			rhi::BufferHandle radianceCacheReadBuffer,
			rhi::BufferHandle radianceCacheWriteBuffer,
			rhi::BufferHandle sharcHashEntriesBuffer,
			std::span<const rhi::TextureViewHandle> bindlessMaterialTextures,
			rhi::TextureViewHandle outputView,
			// u3: the unified indirect kernel's specular output (T027). The legacy kernels ignore it,
			// but the shared UAV layout needs a valid binding.
			rhi::TextureViewHandle specularOutputView,
			rhi::SamplerHandle linearSampler,
			rhi::BufferHandle cbvBuffer,
			uint64_t cbvOffset,
			uint64_t cbvSize);
		[[nodiscard]] AccelerationStructureManager& getASManager() { return m_asManager; }
		[[nodiscard]] const AccelerationStructureManager& getASManager() const { return m_asManager; }
		[[nodiscard]] rhi::BufferHandle getRTGIInstanceBuffer() const;
		[[nodiscard]] uint32_t getRTGIInstanceCount() const { return m_rtgiInstanceCount; }
		[[nodiscard]] rhi::BufferHandle getRTGeometryVertexArena() const;
		[[nodiscard]] rhi::BufferHandle getRTGeometryIndexArena() const;
		[[nodiscard]] const GPUGeometryMaterialDB& getGeometryMaterialDB() const { return m_geometryMaterialDB; }

		// White-furnace energy check (MGIP_RTGI_FURNACE=1). Traces against a uniform
		// white environment with the sun off and a near-zero ray length so every ray
		// misses; the irradiance estimator must then return E = PI * L on every shaded
		// pixel. Verifies the T0.1 cosine-sampling PI convention end to end on the GPU.
		[[nodiscard]] bool isRTGIFurnaceEnabled() const;
		// "hit" variant: rays hit real geometry whose instance albedo is forced to
		// white, so a white hit must return the same radiance as the white sky (E=PI).
		[[nodiscard]] bool isRTGIFurnaceHitMode() const;
		// "hitgray" diagnostic: hit geometry with albedo forced to 0.5 (E must drop below PI).
		[[nodiscard]] bool isRTGIFurnaceGrayAlbedo() const;
		// "normal" diagnostic: real env/sun/instance buffer, no furnace overrides.
		[[nodiscard]] bool isRTGIFurnaceNormalMode() const;
		// 0 = real material albedo, 1 = forced white, 2 = forced strongly tinted. Drives the
		// white / coloured furnace checks (env MGIP_RTGI_FURNACE=hitcolor or RTGI debug view).
		[[nodiscard]] uint32_t getRTGIFurnaceAlbedoOverride() const;
		[[nodiscard]] rhi::TextureViewHandle getRTGIFurnaceEnvironmentView();
		[[nodiscard]] rhi::BufferHandle getRTGIFurnaceWhiteInstanceBuffer();
		void maybeRecordRTGIFurnaceReadback(rhi::CommandBuffer& cmd, uint64_t frameNumber);

		[[nodiscard]] PipelineHandle getAOTracePipelineHandle() const { return m_gtaoPipelineHandle; }
		[[nodiscard]] PipelineHandle getAODenoisePipelineHandle() const { return m_aoDenoisePipelineHandle; }

		[[nodiscard]] rhi::ArgumentTableHandle getAOArgumentTable(uint32_t frameIndex) const
		{
			return frameIndex < m_aoArgumentTables.size() ? m_aoArgumentTables[frameIndex] : rhi::ArgumentTableHandle{};
		}

		[[nodiscard]] rhi::ArgumentTableHandle getAODenoiseArgumentTable(uint32_t frameIndex) const
		{
			return frameIndex < m_aoDenoiseArgumentTables.size()
				       ? m_aoDenoiseArgumentTables[frameIndex]
				       : rhi::ArgumentTableHandle{};
		}

		[[nodiscard]] rhi::TextureHandle getSSRRawImageHandle() const { return m_ssrRawImage; }
		[[nodiscard]] rhi::TextureHandle getSSRDenoisedImageHandle() const { return m_ssrDenoisedImage; }

		[[nodiscard]] PipelineHandle getSSRTracePipelineHandle() const { return m_ssrTracePipelineHandle; }
		[[nodiscard]] PipelineHandle getSSRDenoisePipelineHandle() const { return m_ssrDenoisePipelineHandle; }

		[[nodiscard]] rhi::ArgumentTableHandle getSSRDenoiseArgumentTable(uint32_t frameIndex) const
		{
			return frameIndex < m_ssrDenoiseArgumentTables.size()
				       ? m_ssrDenoiseArgumentTables[frameIndex]
				       : rhi::ArgumentTableHandle{};
		}
		// Builds the SSR compute set (gbuffer/depth/history sampled images + ssrRaw storage image
		// + the caller's camera UBO slice). The returned handle is a persistent per-frame-slot
		// ArgumentTable that is only rewritten when a binding source changes, so repeated steady
		// frames allocate nothing. Safe to hold for the slot's lifetime; the device owns the table.
		[[nodiscard]] rhi::ArgumentTableHandle
		acquireSSRTempArgumentTable(rhi::BufferHandle cameraBuffer, uint32_t cameraOffset);

		// Opaque snapshot of the per-frame bitonic visibility-sort resources, so the
		// visibility-sort pass can record without reaching into renderer internals.
		// CPU mirror of VisibilitySortKeygenPushConstants in shaders/shader.visibility_sort_keygen.slang.
		struct VisibilitySortKeygenPushConstants
		{
			glm::vec4 cameraPosition{0.0f}; // xyz = camera world position
			uint32_t activeCount{0};
			uint32_t paddedCount{0};
			uint32_t sceneObjectCount{0};
			uint32_t _padding0{0};
		};
		static_assert(sizeof(VisibilitySortKeygenPushConstants) == 32u);

		struct VisibilitySortDispatch
		{
			PipelineHandle pipelineHandle{};
			rhi::ArgumentTableHandle argumentTable{};
			PipelineHandle keygenPipelineHandle{};
			rhi::ArgumentTableHandle keygenArgumentTable{};
			VisibilitySortKeygenPushConstants keygenPushConstants{};
			rhi::BufferHandle uploadKeyBufferHandle{};
			rhi::BufferHandle uploadValueBufferHandle{};
			rhi::BufferHandle keyBufferHandle{};
			rhi::BufferHandle valueBufferHandle{};
			uint32_t paddedElementCount{0};
			bool valid{false};
		};

		[[nodiscard]] VisibilitySortDispatch getVisibilitySortDispatch(uint32_t frameIndex) const
		{
			VisibilitySortDispatch info{};
			if (frameIndex >= m_visibilitySortFrames.size())
			{
				return info;
			}
			const VisibilitySortFrameResources& f = m_visibilitySortFrames[frameIndex];
			info.pipelineHandle = m_visibilitySortPipelineHandle;
			info.argumentTable = f.argumentTable;
			info.uploadKeyBufferHandle = f.uploadKeyBuffer;
			info.uploadValueBufferHandle = f.uploadValueBuffer;
			info.keyBufferHandle = f.keyBuffer;
			info.valueBufferHandle = f.valueBuffer;
			info.paddedElementCount = f.paddedElementCount;
			info.keygenPipelineHandle = m_visibilitySortKeygenPipelineHandle;
			info.keygenArgumentTable = f.keygenArgumentTable;
			info.keygenPushConstants = VisibilitySortKeygenPushConstants{
				.cameraPosition = glm::vec4(f.keygenCameraPosition, 0.0f),
				.activeCount = f.activeElementCount,
				.paddedCount = f.paddedElementCount,
				.sceneObjectCount = f.keygenSceneObjectCount,
			};
			const bool copyBuffersValid =
				!f.uploadKeyBuffer.isNull() && !f.uploadValueBuffer.isNull()
				&& !f.keyBuffer.isNull() && !f.valueBuffer.isNull();
			const bool bitonicDispatchReady =
				f.paddedElementCount <= 1u
				|| (!m_visibilitySortPipelineHandle.isNull() && !f.argumentTable.isNull());
			// Transparent sort keys are always produced on the GPU, so the keygen
			// dispatch is required even for a single element.
			const bool keygenDispatchReady =
				!m_visibilitySortKeygenPipelineHandle.isNull() && !f.keygenArgumentTable.isNull()
				&& !f.boundKeygenSceneObjectBuffer.isNull();
			info.valid =
				f.paddedElementCount > 0u && copyBuffersValid && bitonicDispatchReady && keygenDispatchReady;
			return info;
		}

		[[nodiscard]] rhi::ArgumentTableHandle getCSMShadowMDIDrawArgumentTable(
			uint32_t frameIndex, uint32_t cascadeIndex) const
		{
			return m_renderer.getCSMShadowMDIDrawArgumentTable(frameIndex, cascadeIndex);
		}

		[[nodiscard]] rhi::ArgumentTableHandle getCameraArgumentTable(uint32_t frameIndex) const
		{
			return m_renderer.getCameraArgumentTable(frameIndex);
		}

		[[nodiscard]] rhi::ArgumentTableHandle getDrawArgumentTable(uint32_t frameIndex) const
		{
			return m_renderer.getDrawArgumentTable(frameIndex);
		}

		[[nodiscard]] rhi::ArgumentTableHandle getMDIDrawArgumentTable(uint32_t frameIndex) const
		{
			return m_renderer.getMDIDrawArgumentTable(frameIndex);
		}

		[[nodiscard]] rhi::ArgumentTableHandle getGBufferMDIDrawArgumentTable(uint32_t frameIndex) const
		{
			return m_renderer.getGBufferMDIDrawArgumentTable(frameIndex);
		}

		[[nodiscard]] rhi::ArgumentTableHandle getDepthMDIDrawArgumentTable(uint32_t frameIndex) const
		{
			return m_renderer.getDepthMDIDrawArgumentTable(frameIndex);
		}

		// Previous-frame raw culling is a temporal draw stream, not merely a pair
		// of ring-buffer handles. The package is populated only when the producing
		// frame was recorded for the current scene topology generation.
		struct PreviousRawCullingBootstrap
		{
			rhi::BufferHandle indirectBuffer{};
			rhi::BufferHandle countBuffer{};
			uint32_t objectCount{0};
			bool valid{false};
		};

		[[nodiscard]] PreviousRawCullingBootstrap getPreviousRawCullingBootstrap(uint32_t frameIndex) const;
		[[nodiscard]] rhi::BufferHandle getPreviousGPUCullingIndirectBufferRHIHandle(uint32_t frameIndex) const
		{
			return m_renderer.getPreviousGPUCullingIndirectBufferRHIHandle(frameIndex);
		}

		[[nodiscard]] rhi::BufferHandle getPreviousGPUCullingDrawCountBufferRHIHandle(uint32_t frameIndex) const
		{
			return m_renderer.getPreviousGPUCullingDrawCountBufferRHIHandle(frameIndex);
		}

		[[nodiscard]] uint32_t getPreviousGPUCullingObjectCount(uint32_t frameIndex) const
		{
			return m_renderer.getPreviousGPUCullingObjectCount(frameIndex, nullptr);
		}
		[[nodiscard]] rhi::BufferHandle getGPUCullingIndirectBufferRHIHandle(uint32_t frameIndex) const
		{
			return m_renderer.getGPUCullingIndirectBufferRHIHandle(frameIndex);
		}

		[[nodiscard]] rhi::BufferHandle getGPUCullingDrawCountBufferRHIHandle(uint32_t frameIndex) const
		{
			return m_renderer.getGPUCullingDrawCountBufferRHIHandle(frameIndex);
		}
		[[nodiscard]] rhi::BufferHandle getGPUCullingStatsBufferRHIHandle(uint32_t frameIndex) const
		{
			return m_renderer.getGPUCullingStatsBufferRHIHandle(frameIndex);
		}
		[[nodiscard]] rhi::BufferHandle getGPUCullingResultBufferRHIHandle(uint32_t frameIndex) const
		{
			return m_renderer.getGPUCullingResultBufferRHIHandle(frameIndex);
		}
		[[nodiscard]] rhi::BufferHandle getGPUCullingStatsStagingHandle(uint32_t frameIndex) const
		{
			return m_renderer.getGPUCullingStatsStagingHandle(frameIndex);
		}
		[[nodiscard]] rhi::BufferHandle getGPUCullingDrawCountStagingHandle(uint32_t frameIndex) const
		{
			return m_renderer.getGPUCullingDrawCountStagingHandle(frameIndex);
		}
		[[nodiscard]] rhi::BufferHandle getGPUCullingResultStagingHandle(uint32_t frameIndex) const
		{
			return m_renderer.getGPUCullingResultStagingHandle(frameIndex);
		}
		[[nodiscard]] uint32_t getGPUCullingResultCount(uint32_t frameIndex) const
		{
			return m_renderer.getGPUCullingResultCount(frameIndex);
		}
		[[nodiscard]] rhi::BufferHandle getShadowCullingIndirectBufferRHIHandle(uint32_t frameIndex) const
		{
			return m_renderer.getShadowCullingIndirectBufferRHIHandle(frameIndex);
		}

		[[nodiscard]] uint32_t getShadowCullingMeshCapacity(uint32_t frameIndex) const
		{
			return m_renderer.getShadowCullingMeshCapacity(frameIndex);
		}

		[[nodiscard]] uint32_t getSafePersistentObjectCount() const;

		[[nodiscard]] rhi::TextureHandle getShadowAtlasImageHandle() const { return m_shadowAtlasImage; }
		[[nodiscard]] rhi::TextureViewHandle getShadowAtlasViewHandle() const { return m_shadowAtlasView; }

		[[nodiscard]] rhi::Extent2D getShadowAtlasExtent() const
		{
			return rhi::Extent2D{m_shadowAtlasExtent.width, m_shadowAtlasExtent.height};
		}

		[[nodiscard]] uint32_t getShadowAtlasTileSize() const { return m_shadowAtlasTileSize; }
		void setShadowAtlasAllocatedTiles(uint32_t tiles) { m_shadowAtlasAllocatedTiles = tiles; }

		[[nodiscard]] rhi::GpuPtr getGPUCullingObjectBufferAddress(uint32_t frameIndex) const
		{
			return m_renderer.getGPUCullingObjectBufferAddress(frameIndex);
		}

		[[nodiscard]] rhi::GpuPtr getGPUCullingResultBufferAddress(uint32_t frameIndex) const
		{
			return m_renderer.getGPUCullingResultBufferAddress(frameIndex);
		}

		[[nodiscard]] uint32_t getGPUCullingObjectCount(uint32_t frameIndex) const
		{
			return m_renderer.getGPUCullingObjectCount(frameIndex);
		}

		[[nodiscard]] shaderio::ShadowCullPushConstants buildShadowCullPushConstants(uint32_t cascadeIndex,
			uint32_t objectCount) const;

		[[nodiscard]] uint32_t getGPUCullingIndirectCommandStride() const
		{
			return m_renderer.getGPUCullingIndirectCommandStride();
		}
		[[nodiscard]] rhi::BufferHandle getGPUDrivenPersistentIndirectStreamBufferRHIHandle(uint32_t frameIndex) const
		{
			return m_renderer.getGPUDrivenPersistentIndirectStreamBufferRHIHandle(frameIndex);
		}
		[[nodiscard]] rhi::BufferHandle getPreviousGPUDrivenPersistentIndirectStreamBufferRHIHandle(
			uint32_t frameIndex) const
		{
			return m_renderer.getGPUDrivenPersistentIndirectStreamBufferRHIHandle(getPreviousFrameIndex(frameIndex));
		}

		[[nodiscard]] bool getPreviousSortedBootstrapState(uint32_t frameIndex,
		                                                   uint32_t& outOpaqueCapacity,
		                                                   uint32_t& outAlphaCapacity) const;
		void invalidateSortedBootstrapStateForFrame(uint32_t frameIndex) { invalidateSortedBootstrapState(frameIndex); }

		void publishSortedBootstrapStateForFrame(uint32_t frameIndex, uint32_t opaqueCapacity, uint32_t alphaCapacity)
		{
			recordSortedBootstrapState(frameIndex, opaqueCapacity, alphaCapacity);
		}
		void publishRawCullingBootstrapStateForFrame(uint32_t frameIndex, uint32_t objectCount)
		{
			recordRawCullingBootstrapState(frameIndex, objectCount);
		}

		void recordDepthPrepassVisibilitySource(bool usedPreviousFrameIndirect,
		                                        bool usedSortedBootstrap,
		                                        uint32_t previousObjectCount,
		                                        uint32_t opaqueMaxDrawCount,
		                                        uint32_t alphaMaxDrawCount);
		void recordGBufferRawVisibilitySource(bool usedRawCullingStream, uint32_t objectCount);
		void recordGBufferVisibilityPatch(bool patched, uint32_t opaqueCapacity, uint32_t alphaCapacity);
		void recordForwardVisibilityPatch(bool patched, uint32_t transparentCapacity, uint32_t totalPersistentCapacity);
		[[nodiscard]] uint32_t getActivePointLightCount() const { return m_lightResources.getActivePointLightCount(); }
		[[nodiscard]] uint64_t getLightContentKey() const { return m_lightResources.getLightContentKey(); }
		[[nodiscard]] uint32_t getActiveSpotLightCount() const { return m_lightResources.getActiveSpotLightCount(); }
		// RTGI hit-shading light buffers (T2.3).
		[[nodiscard]] rhi::BufferHandle getRTGIPointLightBuffer(uint32_t frameIndex) const
			{ return m_lightResources.getPointLightBuffer(frameIndex); }
		[[nodiscard]] rhi::BufferHandle getRTGISpotLightBuffer(uint32_t frameIndex) const
			{ return m_lightResources.getSpotLightBuffer(frameIndex); }
		[[nodiscard]] rhi::Extent2D getSceneExtent() const { return m_renderer.getSceneExtent(); }
		[[nodiscard]] rhi::Extent2D getDisplayExtent() const { return m_renderer.getDisplayExtent(); }
		void setSceneRenderScale(float scale) { m_renderer.setSceneRenderScale(scale); }
		// MetalFX temporal upscaling replaces the internal TAA resolve when active.
		[[nodiscard]] bool metalFxTemporalActive() const { return m_metalFxTemporalActive; }
		[[nodiscard]] rhi::TextureFormat getSceneDepthFormat() const { return m_renderer.getSceneDepthFormat(); }
		[[nodiscard]] rhi::TextureHandle getSceneDepthImage() const { return m_renderer.getSceneDepthImage(); }

		[[nodiscard]] rhi::TextureViewHandle getSceneDepthImageView() const
		{
			return m_renderer.getSceneDepthImageView();
		}

		[[nodiscard]] rhi::TextureHandle getSceneGBufferImage(uint32_t index) const
		{
			return m_renderer.getSceneGBufferImage(index);
		}

		[[nodiscard]] rhi::TextureViewHandle getSceneGBufferImageView(uint32_t index) const
		{
			return m_renderer.getSceneGBufferImageView(index);
		}

		[[nodiscard]] rhi::TextureHandle getOutputTextureImage() const { return m_renderer.getOutputTextureImage(); }
		[[nodiscard]] rhi::TextureViewHandle getOutputTextureView() const { return m_renderer.getOutputTextureView(); }
		[[nodiscard]] rhi::TextureFormat getOutputTextureFormat() const { return m_renderer.getOutputTextureFormat(); }

		[[nodiscard]] uint64_t getOutputTextureEstimatedBytes() const
		{
			return m_renderer.getOutputTextureEstimatedBytes();
		}

		[[nodiscard]] rhi::TextureHandle getSceneColorHdrImage() const { return m_renderer.getSceneColorHdrImage(); }
		[[nodiscard]] rhi::TextureViewHandle getSceneColorHdrView() const { return m_renderer.getSceneColorHdrView(); }
		[[nodiscard]] rhi::TextureFormat getSceneColorHdrFormat() const { return m_renderer.getSceneColorHdrFormat(); }

		[[nodiscard]] uint64_t getSceneColorHdrEstimatedBytes() const
		{
			return m_renderer.getSceneColorHdrEstimatedBytes();
		}

		[[nodiscard]] rhi::TextureHandle getBloomHalfImage() const { return m_renderer.getBloomHalfImage(); }
		[[nodiscard]] rhi::TextureViewHandle getBloomHalfView() const { return m_renderer.getBloomHalfView(); }
		[[nodiscard]] rhi::Extent2D getBloomHalfExtent() const { return m_renderer.getBloomHalfExtent(); }
		[[nodiscard]] rhi::TextureHandle getBloomQuarterImage() const { return m_renderer.getBloomQuarterImage(); }
		[[nodiscard]] rhi::TextureViewHandle getBloomQuarterView() const { return m_renderer.getBloomQuarterView(); }
		[[nodiscard]] rhi::Extent2D getBloomQuarterExtent() const { return m_renderer.getBloomQuarterExtent(); }
		[[nodiscard]] rhi::TextureHandle getBloomEighthImage() const { return m_renderer.getBloomEighthImage(); }
		[[nodiscard]] rhi::TextureViewHandle getBloomEighthView() const { return m_renderer.getBloomEighthView(); }
		[[nodiscard]] rhi::Extent2D getBloomEighthExtent() const { return m_renderer.getBloomEighthExtent(); }
		[[nodiscard]] rhi::TextureHandle getBloomSixteenthImage() const { return m_renderer.getBloomSixteenthImage(); }

		[[nodiscard]] rhi::TextureViewHandle getBloomSixteenthView() const
		{
			return m_renderer.getBloomSixteenthView();
		}

		[[nodiscard]] rhi::Extent2D getBloomSixteenthExtent() const { return m_renderer.getBloomSixteenthExtent(); }

		[[nodiscard]] rhi::TextureHandle getBloomThirtySecondImage() const
		{
			return m_renderer.getBloomThirtySecondImage();
		}

		[[nodiscard]] rhi::TextureViewHandle getBloomThirtySecondView() const
		{
			return m_renderer.getBloomThirtySecondView();
		}

		[[nodiscard]] rhi::Extent2D getBloomThirtySecondExtent() const
		{
			return m_renderer.getBloomThirtySecondExtent();
		}

		[[nodiscard]] rhi::TextureHandle getBloomUpsampleSixteenthImage() const
		{
			return m_renderer.getBloomUpsampleSixteenthImage();
		}

		[[nodiscard]] rhi::TextureViewHandle getBloomUpsampleSixteenthView() const
		{
			return m_renderer.getBloomUpsampleSixteenthView();
		}

		[[nodiscard]] rhi::Extent2D getBloomUpsampleSixteenthExtent() const
		{
			return m_renderer.getBloomUpsampleSixteenthExtent();
		}

		[[nodiscard]] rhi::TextureHandle getBloomUpsampleEighthImage() const
		{
			return m_renderer.getBloomUpsampleEighthImage();
		}

		[[nodiscard]] rhi::TextureViewHandle getBloomUpsampleEighthView() const
		{
			return m_renderer.getBloomUpsampleEighthView();
		}

		[[nodiscard]] rhi::Extent2D getBloomUpsampleEighthExtent() const
		{
			return m_renderer.getBloomUpsampleEighthExtent();
		}

		[[nodiscard]] rhi::TextureHandle getBloomUpsampleQuarterImage() const
		{
			return m_renderer.getBloomUpsampleQuarterImage();
		}

		[[nodiscard]] rhi::TextureViewHandle getBloomUpsampleQuarterView() const
		{
			return m_renderer.getBloomUpsampleQuarterView();
		}

		[[nodiscard]] rhi::Extent2D getBloomUpsampleQuarterExtent() const
		{
			return m_renderer.getBloomUpsampleQuarterExtent();
		}

		[[nodiscard]] rhi::TextureHandle getBloomOutputImage() const { return m_renderer.getBloomOutputImage(); }
		[[nodiscard]] rhi::TextureViewHandle getBloomOutputView() const { return m_renderer.getBloomOutputView(); }
		[[nodiscard]] rhi::Extent2D getBloomOutputExtent() const { return m_renderer.getBloomOutputExtent(); }

		[[nodiscard]] rhi::TextureHandle getColorGradingLutImage() const
		{
			return m_renderer.getColorGradingLutImage();
		}

		[[nodiscard]] rhi::TextureViewHandle getColorGradingLutView() const
		{
			return m_renderer.getColorGradingLutView();
		}

		[[nodiscard]] rhi::Extent2D getColorGradingLutExtent() const { return m_renderer.getColorGradingLutExtent(); }
		[[nodiscard]] uint64_t getBloomEstimatedBytes() const { return m_renderer.getBloomEstimatedBytes(); }
		[[nodiscard]] rhi::TextureHandle getVelocityImage() const { return m_renderer.getVelocityImage(); }
		[[nodiscard]] rhi::TextureViewHandle getVelocityView() const { return m_renderer.getVelocityView(); }
		[[nodiscard]] rhi::TextureFormat getVelocityFormat() const { return m_renderer.getVelocityFormat(); }
		[[nodiscard]] uint64_t getVelocityEstimatedBytes() const { return m_renderer.getVelocityEstimatedBytes(); }
		[[nodiscard]] glm::vec2 getCurrentTAAJitterUv() const { return m_currentTAAJitterUv; }
		[[nodiscard]] glm::vec2 getPreviousTAAJitterUv() const { return m_previousTAAJitterUv; }

		[[nodiscard]] rhi::TextureHandle getSceneColorHistoryImage(uint32_t index) const
		{
			return m_renderer.getSceneColorHistoryImage(index);
		}

		[[nodiscard]] rhi::TextureViewHandle getSceneColorHistoryView(uint32_t index) const
		{
			return m_renderer.getSceneColorHistoryView(index);
		}

		[[nodiscard]] uint64_t getSceneColorHistoryEstimatedBytes() const
		{
			return m_renderer.getSceneColorHistoryEstimatedBytes();
		}

		[[nodiscard]] rhi::Extent2D getSwapchainExtent() const { return m_renderer.getSwapchainExtent(); }

		[[nodiscard]] rhi::TextureHandle getCurrentSwapchainTextureRHIHandle() const
		{
			return m_renderer.getCurrentSwapchainTextureHandle();
		}

		[[nodiscard]] rhi::TextureHandle getPassOutputTextureRHIHandle() const
		{
			return m_passExecutor.getTextureRHIHandle(kPassOutputHandle);
		}

		[[nodiscard]] uint32_t getCurrentFrameIndexHint() const { return m_renderer.getCurrentFrameIndexHint(); }
		[[nodiscard]] rhi::Device& getRHIDevice() const { return m_renderer.getRHIDevice(); }
		// DDGI (Wave D1-2): config gate for the FlaxDDGI / Global SDF fallback passes.
		[[nodiscard]] const DDGIConfig& getDDGIConfig() const { return m_ddgiConfig; }
		// Global SDF volume access for FlaxDDGI SDF fallback tracing.
		[[nodiscard]] const GlobalSDFPass* getGlobalSDFPass() const { return m_globalSDFPass.get(); }
		// Monotonically increasing temporal frame counter (never the frames-in-flight ring index).
		[[nodiscard]] uint64_t getTemporalFrameCounter() const { return m_temporalFrameCounter; }
		// ArgumentTable wrapping the per-frame lighting-scene descriptor set (set LSetScene).
		[[nodiscard]] rhi::ArgumentTableHandle getLightingSceneArgumentTable(uint32_t frameIndex) const
		{
			return frameIndex < m_lightingSceneArgumentTables.size()
				       ? m_lightingSceneArgumentTables[frameIndex]
				       : rhi::ArgumentTableHandle{};
		}

		// ArgumentTable wrapping the GBuffer/lighting-input texture set (set LSetTextures).
		[[nodiscard]] rhi::ArgumentTableHandle getLightingInputArgumentTable(uint32_t frameIndex) const
		{
			return frameIndex < m_lightingInputArgumentTables.size()
				       ? m_lightingInputArgumentTables[frameIndex]
				       : rhi::ArgumentTableHandle{};
		}

		// During TAA resolve the history write image is a colour
		// attachment during that pass, so that slot samples the scene colour view instead.
		[[nodiscard]] rhi::ArgumentTableHandle getTAAResolveInputArgumentTable(uint32_t frameIndex) const
		{
			return frameIndex < m_taaResolveInputArgumentTables.size()
			       ? m_taaResolveInputArgumentTables[frameIndex]
			       : rhi::ArgumentTableHandle{};
		}

		// Same layout as getLightingInputArgumentTable, except that the view at
		// kGPUDrivenLightPassSceneColorHdrIndex is a read-only substitute. The lighting
		// pass renders into that target, and its fragment entry point (fragmentHdrMain)
		// never samples that index, so this keeps the descriptor set legal while the
		// target is a live colour attachment.
		[[nodiscard]] rhi::ArgumentTableHandle getLightingOpaqueInputArgumentTable(uint32_t frameIndex) const
		{
			return frameIndex < m_lightOpaqueInputArgumentTables.size()
				       ? m_lightOpaqueInputArgumentTables[frameIndex]
				       : rhi::ArgumentTableHandle{};
		}

		// Same layout again, but only the slots the bloom prefilter actually samples keep
		// their real view (scene colour and the history write image). Everything else that
		// is a render target elsewhere in the frame is a read-only substitute, because that
		// pass renders into the bloom mip this table would otherwise bind as a sample
		// source: a single descriptor imageLayout cannot be both.
		[[nodiscard]] rhi::ArgumentTableHandle getBloomPrefilterInputArgumentTable(uint32_t frameIndex) const
		{
			return frameIndex < m_bloomPrefilterArgumentTables.size()
				       ? m_bloomPrefilterArgumentTables[frameIndex]
				       : getLightingOpaqueInputArgumentTable(frameIndex);
		}

		[[nodiscard]] rhi::ArgumentTableHandle getBloomStepInputArgumentTable(uint32_t frameIndex,
		                                                                  uint32_t stepIndex) const
		{
			if (frameIndex >= m_bloomStepInputArgumentTables.size()
				|| stepIndex >= m_bloomStepInputArgumentTables[frameIndex].size())
			{
				return rhi::ArgumentTableHandle{};
			}
			return m_bloomStepInputArgumentTables[frameIndex][stepIndex];
		}

		[[nodiscard]] rhi::ArgumentTableHandle getFinalColorInputArgumentTable(uint32_t frameIndex) const
		{
			return frameIndex < m_finalColorInputArgumentTables.size()
			       ? m_finalColorInputArgumentTables[frameIndex]
			       : getLightingInputArgumentTable(frameIndex);
		}
		// rhi-typed render targets for the fullscreen screen-space passes (skybox, etc.),
		// so passes consume only public RHI handles from m_frameTargets.
		using ScreenPassTargets = demo::ScreenPassTargets;

		[[nodiscard]] ScreenPassTargets getScreenColorDepthTargets() const
		{
			ScreenPassTargets targets{};
			const bool ready = !m_frameTargets.surface.sceneColorHdrImage.isNull() && !m_frameTargets.surface.sceneColorHdrView.isNull()
				&& !m_frameTargets.surface.sceneDepthImage.isNull() && !m_frameTargets.surface.sceneDepthView.isNull()
				&& m_frameTargets.surface.sceneDepthExtent.width != 0u && m_frameTargets.surface.sceneDepthExtent.height != 0u;
			if (!ready)
			{
				return targets;
			}
			targets.colorView = m_frameTargets.surface.sceneColorHdrView;
			targets.depthView = m_frameTargets.surface.sceneDepthView;
			targets.depthAspect = depthAspectForFormat(m_frameTargets.surface.sceneDepthFormat);
			targets.extent = {m_frameTargets.surface.sceneDepthExtent.width, m_frameTargets.surface.sceneDepthExtent.height};
			targets.valid = true;
			return targets;
		}

		[[nodiscard]] static rhi::TextureAspect depthAspectForFormat(rhi::TextureFormat format)
		{
			switch (format)
			{
			case rhi::TextureFormat::d24UnormS8:
			case rhi::TextureFormat::d32SfloatS8:
				return rhi::TextureAspect::depthStencil;
			default:
				return rhi::TextureAspect::depth;
			}
		}

		void uploadSharedMDIDrawData(uint32_t frameIndex, std::span<const shaderio::DrawUniforms> drawData)
		{
			m_renderer.uploadMDIDrawData(frameIndex, drawData);
		}

		void uploadDepthMDIDrawData(uint32_t frameIndex, std::span<const shaderio::DrawUniforms> drawData)
		{
			m_renderer.uploadDepthMDIDrawData(frameIndex, drawData);
		}

		void uploadGBufferMDIDrawData(uint32_t frameIndex, std::span<const shaderio::DrawUniforms> drawData)
		{
			m_renderer.uploadGBufferMDIDrawData(frameIndex, drawData);
		}

		void ensureGPUDrivenPersistentIndirectStream(uint32_t frameIndex, uint32_t requiredDrawCount)
		{
			m_renderer.ensureGPUDrivenPersistentIndirectStream(frameIndex, requiredDrawCount);
		}

		void bindStaticPassResources();

#if !defined(__ANDROID__)
		struct EditorOverlayPreparedFrame final
		{
			EditorOverlayFrameTicket ticket{};
			rhi::SubmissionToken queueBaseline{};
			uint32_t frameIndex{0u};
		};

		void initEditorOverlayResources(uint32_t frameSlotCount);
		void shutdownEditorOverlayResources() noexcept;
		void prepareEditorOverlayFrame(uint32_t frameIndex,
		                               const RenderParams& params) noexcept;
		// Resolve a prepared overlay ticket without losing ownership when an
		// independent queue submission raced the prepare call. The fallback to a
		// published token is conservative: the pass remains fenced until that
		// token completes and reports a recording failure if no overlay commands
		// were actually recorded.
		[[nodiscard]] bool tryResolveEditorOverlayPreparedFrame(
			bool allowConservativeSubmittedRetire) noexcept;
		void reconcileEditorOverlayFrameAfterRenderAttempt() noexcept;
#endif

		[[nodiscard]] bool submitPassGraph(
			const RenderParams& params,
			GPUSceneRegistry*& recordedRegistry,
			const RenderDevice::FrameSlotReadyCallback& onFrameSlotReady)
		{
#if !defined(__ANDROID__)
			const rhi::SubmissionToken editorSubmissionBefore =
				m_renderer.getRHIDevice().getQueue(rhi::QueueClass::graphics)
					!= nullptr
					? m_renderer.getRHIDevice()
						  .getQueue(rhi::QueueClass::graphics)
						  ->lastSubmittedToken()
					: rhi::SubmissionToken{};
#endif
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
			m_renderer.acquireSceneTransactionFrameResources(
				m_sceneTransactionRendererStateLease != nullptr
					? m_sceneTransactionRendererStateLease->deviceResources
					: nullptr);
#endif
			const auto commitRecorded = [&]() noexcept
			{
				if (recordedRegistry != nullptr)
				{
					recordedRegistry->commitUpdates();
					m_runtimeStats.lastSceneUpload = recordedRegistry->lastUpload();
				}
			};
			bool submitted = false;
			try
			{
				submitted = executePassGraph(params, onFrameSlotReady);
			}
			catch (...)
			{
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
				// Reset on acquisition and set immediately after submit, before present.
				if (m_renderer.m_lastSubmittedFrameToken.isValid())
					commitRecorded();
#endif
#if !defined(__ANDROID__)
					reconcileEditorOverlayFrameAfterRenderAttempt();
					const rhi::SubmissionToken editorSubmissionAfter =
					m_renderer.getRHIDevice().getQueue(rhi::QueueClass::graphics)
						!= nullptr
						? m_renderer.getRHIDevice()
							  .getQueue(rhi::QueueClass::graphics)
							  ->lastSubmittedToken()
						: rhi::SubmissionToken{};
				abandonEditorPickingRecordedFrame(
					editorSubmissionAfter.isValid() &&
					!(editorSubmissionAfter == editorSubmissionBefore)
						? editorSubmissionAfter : rhi::SubmissionToken{});
#endif
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
					m_renderer.releaseSceneTransactionFrameResources(
						m_renderer.getRHIDevice()
							.getQueue(rhi::QueueClass::graphics)
							!= nullptr
							? m_renderer.getRHIDevice()
								  .getQueue(rhi::QueueClass::graphics)
								  ->lastSubmittedToken()
							: rhi::SubmissionToken{});
#endif
				throw;
			}
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
			if (!submitted)
			{
				m_renderer.releaseSceneTransactionFrameResources({});
			}
#endif
			if (submitted)
				commitRecorded();
			return submitted;
		}

		bool prepareAndDispatchVisibilityPatch(rhi::CommandBuffer& cmdBuffer,
		                                       uint32_t frameIndex,
			                                       rhi::BufferHandle targetIndirectBuffer,
			                                       uint32_t categoryValue,
			                                       uint32_t outputOffset,
			                                       uint32_t outputCapacity);

	private:
		struct PassGpuProfileFrame
		{
			rhi::QueryPoolHandle queryPool{};
			std::vector<double> cpuPassDurationsMs;
			std::vector<double> passDurationsMs;
			bool valid{false};
			bool hasRecordedQueries{false};
		};

		struct PassGpuProfileState
		{
			float timestampPeriodNs{0.0f};
			uint32_t queryCount{0};
			std::vector<std::string> passNames;
			std::vector<double> latestCpuPassDurationsMs;
			std::vector<double> latestPassDurationsMs;
			bool latestValid{false};
			std::vector<PassGpuProfileFrame> frames;
			std::vector<uint64_t> currentCpuPassStartNs;
		};

		struct PassProfilingHooks final : PassExecutor::ExecutionHooks
		{
			explicit PassProfilingHooks(GPUDrivenRenderer* owner)
				: renderer(owner)
			{
			}

			void beforePass(const PassContext& context, const PassNode& pass, uint32_t passIndex) const override;
			void afterPass(const PassContext& context, const PassNode& pass, uint32_t passIndex) const override;

			GPUDrivenRenderer* renderer{nullptr};
		};

		[[nodiscard]] bool executePassGraph(
			const RenderParams& params,
			const RenderDevice::FrameSlotReadyCallback& onFrameSlotReady);
		void recordPassGraph(const FrameContext& frame, const RenderParams& params);
		void ensurePassGpuProfileResources();
		void createPassGpuProfileResources();
		void destroyPassGpuProfileResources();
		void resolvePassGpuProfileResults(const FrameContext& frame);
		void resetPassGpuProfileQueries(const FrameContext& frame);
		void writePassGpuProfileTimestamp(const PassContext& context, uint32_t passIndex, bool isBegin) const;

		void initRendererResources();
		void shutdownInternal(rhi::Surface* surface);
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		friend class GPUDrivenSceneTransactionBridge;
#endif
		struct SceneTransactionRendererState
		{

			uint64_t generation{0};
			uint64_t descriptorGeneration{0};
			rhi::GpuPtr objectBufferAddress{};
			rhi::GpuPtr cullBufferAddress{};
			rhi::BufferHandle objectBuffer{};
			rhi::BufferHandle cullBuffer{};
			GPUSceneRegistry* registry{nullptr};
			std::vector<shaderio::GPUCullObject> overlayObjects;
			std::vector<GPUSceneDelta> registryUpdates;
			SceneUploadResult upload;
			std::vector<uint32_t> opaqueDrawIndices;
			std::vector<uint32_t> alphaTestDrawIndices;
			std::vector<uint32_t> transparentDrawIndices;
			editor::SceneRenderOccurrenceSnapshot occurrenceSnapshot;
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
			std::shared_ptr<RenderDevice::SceneTransactionResources> deviceResources;
			// Meshlet payloads travel with the snapshot: the GPU buffer is global, so the
			// renderer rebuilds it whenever the published generation changes.
			const SceneAsset* meshletSourceAsset{nullptr};
			std::vector<glm::mat4> meshletObjectTransforms;
			bool meshletsRequested{false};
#endif
		};
#if !defined(__ANDROID__)
		struct EditorPickingGpuTarget final
		{
			rhi::TextureHandle tokenTexture{};
			rhi::TextureViewHandle tokenView{};
			rhi::TextureHandle depthTexture{};
			rhi::TextureViewHandle depthView{};
			rhi::Extent2D extent{};
			rhi::ResourceState tokenState{rhi::ResourceState::Undefined};
			rhi::ResourceState depthState{rhi::ResourceState::Undefined};
			rhi::SubmissionToken lastRasterSubmission{};
		};

		struct EditorPickingPublishedFrame final
		{
			std::shared_ptr<EditorPickingGpuTarget> target;
			editor::EditorPickFence fence;
			editor::SceneRenderOccurrenceSnapshot snapshot;
			glm::mat4 viewProjection{1.0f};
			editor::EditorProjectionConvention convention;
			rhi::SubmissionToken rasterSubmission{};
			rhi::ResourceState tokenStateBefore{rhi::ResourceState::Undefined};
			rhi::ResourceState depthStateBefore{rhi::ResourceState::Undefined};
		};

		struct EditorPickingTicketResources final
		{
			editor::EditorPickingPassTicket ticket;
			rhi::SubmissionToken submission;
			editor::EditorPickRequest request;
			EditorPickingPublishedFrame frame;
			rhi::Queue* queue{nullptr};
			std::unique_ptr<rhi::CommandAllocator> commandAllocator;
			std::unique_ptr<rhi::CommandBuffer> commandBuffer;
			rhi::ArgumentTableHandle argumentTable{};
			rhi::BufferHandle sampleBuffer{};
			rhi::BufferHandle readbackBuffer{};
			bool cancelled{false};
			bool completionOffered{false};
		};

		struct EditorHighlightFrameResources final
		{
			rhi::BufferHandle tokenMask{};
			rhi::ArgumentTableHandle argumentTable{};
			uint32_t maskCapacity{0u};
			rhi::BufferHandle pickingDrawBuffer{};
			rhi::ArgumentTableHandle pickingDrawTable{};
			uint32_t pickingDrawCapacity{0u};
		};
#endif
		struct DirtyRange
		{
			uint32_t first{0};
			uint32_t count{0};
		};

		struct PersistentDrawIdentity
		{
			uint32_t drawRecordIndex{UINT32_MAX};
			GPUSceneObjectHandle registryObjectHandle{};
			uint32_t sceneObjectIndex{UINT32_MAX};
		};

		struct PersistentDrawFrameUploadState
		{
			std::vector<DirtyRange> dirtyRanges;
			bool fullUploadPending{true};
		};

		struct VisibilitySortFrameResources
		{
			rhi::BufferHandle uploadKeyBuffer{}; // owned, cpuToGpu (persistently mapped)
			rhi::BufferHandle uploadValueBuffer{};
			rhi::BufferHandle keyBuffer{}; // owned, gpuOnly
			rhi::BufferHandle valueBuffer{};
			void* uploadKeyMapped{nullptr};
			void* uploadValueMapped{nullptr};
			rhi::ArgumentTableHandle argumentTable{}; // owned RHI ArgumentTable
			// GPU transparent key generation: keys/values (read-write) + GPUSceneObject buffer.
			rhi::ArgumentTableHandle keygenArgumentTable{}; // owned RHI ArgumentTable
			rhi::BufferHandle boundKeygenKeyBuffer{};
			rhi::BufferHandle boundKeygenValueBuffer{};
			rhi::BufferHandle boundKeygenSceneObjectBuffer{};
			glm::vec3 keygenCameraPosition{0.0f};
			uint32_t keygenSceneObjectCount{0};
			uint32_t capacity{0};
			uint32_t activeElementCount{0};
			uint32_t paddedElementCount{0};
		};

		struct TransparentVisibilityFrameResources
		{
			std::array<rhi::BufferHandle, 2> prefixBuffers{}; // owned, gpuOnly
			std::array<rhi::ArgumentTableHandle, 2> argumentTables{};
			std::array<rhi::BufferHandle, 2> sourceIndirectBufferHandles{};
			std::array<rhi::BufferHandle, 2> targetIndirectBufferHandles{};
			std::array<rhi::BufferHandle, 2> boundSortKeyHandles{};
			std::array<rhi::BufferHandle, 2> boundSortValueHandles{};
			std::array<rhi::BufferHandle, 2> boundSourceIndirectHandles{};
			std::array<rhi::BufferHandle, 2> boundTargetIndirectHandles{};
			std::array<rhi::BufferHandle, 2> boundPrefixAHandles{};
			std::array<rhi::BufferHandle, 2> boundPrefixBHandles{};
			uint32_t prefixCapacity{0};
			// Set after a final patch dispatch has read the ping-pong prefix data.
			// The next patch category in the same command buffer must consume the
			// explicit compute-read -> compute-write reuse barrier before mode 0
			// overwrites prefix buffer A.
			bool prefixReuseBarrierPending{false};
		};

		struct PersistentTextureState
		{
			rhi::TextureHandle texture{};
			rhi::ResourceState state{rhi::ResourceState::General};
		};

		void initCSMShadowResources();
		void shutdownCSMShadowResources();
		void publishShadowLightingSnapshot() noexcept;
		void updateCSMShadowMatrices(const RenderParams& params);
		void initVisibilitySortResources();
		void shutdownVisibilitySortResources();
		void ensureVisibilitySortCapacity(uint32_t frameIndex, uint32_t requiredCount);
		void updateVisibilitySortArgumentTable(uint32_t frameIndex);
		void updateVisibilitySortKeygenArgumentTable(uint32_t frameIndex, rhi::BufferHandle sceneObjectBuffer);
		void prepareVisibilitySortInputs(uint32_t frameIndex);
		void initTransparentVisibilityPatchResources();
		void shutdownTransparentVisibilityPatchResources();
		void updateTransparentVisibilityPatchArgumentTable(uint32_t frameIndex,
		                                                   rhi::BufferHandle sortKeyBuffer,
		                                                   rhi::BufferHandle sortValueBuffer,
		                                                   rhi::BufferHandle sourceIndirectBuffer,
		                                                   rhi::BufferHandle targetIndirectBuffer);
		[[nodiscard]] uint32_t getPreviousFrameIndex(uint32_t frameIndex) const;
		void rebuildGPUDrivenScene(const GltfModel& model, const GltfUploadResult& uploadResult,
		                           rhi::CommandBuffer& cmd);
		void rebuildGPUDrivenScene(const SceneAsset& asset,
		                           const SceneUploadPlan& plan,
		                           const SceneUploadResult& uploadResult,
		                           rhi::CommandBuffer& cmd);
		void appendSceneObjectDraw(uint64_t meshKey, MeshHandle meshHandle, uint32_t drawIndex, SceneDrawBucket bucket);
		void bindPersistentDrawIdentity(uint32_t drawIndex,
		                                uint32_t drawRecordIndex,
		                                GPUSceneObjectHandle registryObjectHandle,
		                                uint32_t sceneObjectIndex);
		void markMeshletMetadataForFullRewrite();
		void beginSceneReplacement();
		[[nodiscard]] bool applySceneObjectDenseRemap(const GPUSceneRemoveResult& removeResult);
		void commitSubmittedSceneTransformHistory();
		void clearGPUDrivenScene();
		void flushPendingMeshletUpload();
		void uploadPendingMeshletsAfterIdle();
		// Rebuilds the global meshlet buffers from a published transaction snapshot. The GPU
		// buffers are single-instance while snapshots are per-generation, so this runs only when
		// the published generation changes and immediately before the upload retires.
		bool rebuildMeshletsFromTransactionAsset(
			const SceneAsset& asset,
			const std::vector<glm::mat4>& objectTransforms,
			const std::vector<shaderio::GPUCullObject>& objectCullObjects);
		void recordSceneUpload(rhi::CommandBuffer& cmd);
		void flushPendingSceneUploads();
		void advanceSceneTopologyVersion();
		void advanceShadowContentVersion();
		void invalidateSortedBootstrapStates();
		void invalidateSortedBootstrapState(uint32_t frameIndex);
		void recordSortedBootstrapState(uint32_t frameIndex, uint32_t opaqueCapacity, uint32_t alphaCapacity);
		void invalidateRawCullingBootstrapStates();
		void invalidateRawCullingBootstrapState(uint32_t frameIndex);
		void recordRawCullingBootstrapState(uint32_t frameIndex, uint32_t objectCount);
		void resetTemporalAndPersistentTextureStates();
		static void trackPersistentTextureIdentity(PersistentTextureState& textureState,
		                                           rhi::TextureHandle texture);
		static void commitPersistentTextureState(PersistentTextureState& textureState,
		                                         rhi::TextureHandle texture,
		                                         rhi::ResourceState terminalState);
		void markPersistentDrawDirty(uint32_t drawIndex);
		[[nodiscard]] std::vector<DirtyRange> buildPersistentDrawDirtyRanges() const;
		void preparePersistentDrawData();
		void uploadPersistentDrawData(uint32_t frameIndex);
		void refreshSceneView();
		void updateOwnershipDiagnostics(uint32_t frameIndex, bool sceneRenderingSuspended, uint32_t safeObjectCount);
		void initLightingResources();
		void shutdownLightingResources();
		void initIBLResources();
		void shutdownIBLResources();
		void updateGPUDrivenLights(const RenderParams& params, uint32_t frameIndex);
		void updateLightingArgumentTable(
			uint32_t frameIndex, const FlaxGIOutputSnapshot& flaxOutput);
		void initLightingPipelines();
		void shutdownLightingPipelines();
		void syncDepthPrepassBindings(uint32_t frameIndex);
		void syncGBufferPassBindings(uint32_t frameIndex);
		void syncClusteredLightCullingPassBindings(uint32_t frameIndex);
		void syncCSMShadowPassBindings(uint32_t frameIndex);
		void syncShadowAtlasPassBindings(uint32_t frameIndex);
		void syncForwardPassBindings(uint32_t frameIndex);
		void syncScreenSpacePassBindings(uint32_t frameIndex);
		void syncPostProcessTemporalBindings();
		void syncPostProcessPassBindings(uint32_t frameIndex);
		void syncGlobalSDFPassBindings();
		void syncDDGIDebugPassBindings();
		void syncSHaRCResolvePassBindings();
		void syncLightingPassBindings();
		void refreshPassBindings(uint32_t frameIndex);
		void initDDGIResources();
		void shutdownDDGIResources();
		void initFlaxDDGIResources();
		void shutdownFlaxDDGIResources();
		void clearDDGIMeshSDF();
		void initPhase7Resources();
		void shutdownPhase7Resources();
		void resizePhase7Resources();
		void bindPhase7PassResources();
		void initPhase7Pipelines();
		void shutdownPhase7Pipelines();
		void updatePhase7Descriptors(uint32_t frameIndex);
		void clearShadowPackedBufferMirrors();
#if !defined(__ANDROID__)
		void initEditorPickingResources();
		void shutdownEditorPickingResources() noexcept;
		void collectEditorPickingResources() noexcept;
		void destroyEditorPickingTicketResources(
			EditorPickingTicketResources& resources) noexcept;
		void destroyEditorPickingTarget(
			EditorPickingGpuTarget& target) noexcept;
		[[nodiscard]] std::shared_ptr<EditorPickingGpuTarget>
		ensureEditorPickingTarget(rhi::Extent2D extent);
		void publishEditorPickingFrameSubmission(
			rhi::SubmissionToken submission) noexcept;
		void abandonEditorPickingRecordedFrame(
			rhi::SubmissionToken submitted = {}) noexcept;
		[[nodiscard]] std::optional<double> editorPickDistance(
			const EditorPickingTicketResources& ticket, float depth) const noexcept;
		void ensureEditorHighlightMaskCapacity(uint32_t frameIndex,
		                                     uint32_t requiredCount);
		void ensureEditorPickingDrawCapacity(uint32_t frameIndex,
		                                    uint32_t requiredCount);
#endif

		class SceneResourceBinding final : public ISceneResourceBinding
		{
		public:
			void attach(GPUDrivenRenderer& owner) noexcept { m_owner = &owner; }
			void create(rhi::Device& device, rhi::CommandBuffer& cmd,
			            const SceneCreateParams& params) override;
			void update(rhi::CommandBuffer& cmd, rhi::Extent2D size, float renderScale) override;
			void destroy() override;
			[[nodiscard]] SceneTargetView getTargetView() const override;

		private:
			GPUDrivenRenderer* m_owner{nullptr};
		};

		class MeshResourceBindingAdapter final : public IMeshResourceBinding
		{
		public:
			void attach(GPUDrivenRenderer& owner) noexcept { m_owner = &owner; }
			void init(rhi::Device* device, const upload::StaticBufferUploadPolicy& policy) override;
			void deinit() override;
			[[nodiscard]] const MeshRecord* tryGet(MeshHandle handle) const override;
			[[nodiscard]] uint64_t nextRetirementId() const noexcept override;
			void markUploadSubmitted(uint64_t firstId, rhi::SubmissionToken token) override;
			void collectCompletedUploads() override;
			void reserve(uint64_t additionalVertexBytes, uint64_t additionalIndexBytes,
			             rhi::CommandBuffer& cmd) override;
			MeshHandle uploadMesh(const GltfMeshData& meshData, rhi::CommandBuffer& cmd,
			                      BatchUploadContext* batchUpload) override;
			MeshHandle uploadMesh(const SceneMeshData& meshData, rhi::CommandBuffer& cmd,
			                      BatchUploadContext* batchUpload) override;
			void setMeshAlphaMode(MeshHandle handle, int32_t alphaMode, float alphaCutoff) override;
			void setMeshMaterialData(MeshHandle handle,
			                         const glm::vec4& baseColorFactor,
			                         int32_t baseColorTextureIndex,
			                         int32_t normalTextureIndex,
			                         int32_t metallicRoughnessTextureIndex,
			                         int32_t occlusionTextureIndex,
			                         int32_t emissiveTextureIndex,
			                         float metallicFactor,
			                         float roughnessFactor,
			                         float normalScale,
			                         float occlusionStrength,
			                         const glm::vec4& emissiveFactor,
			                         int32_t materialWorkflow) override;
			void deferStagingBuffer(rhi::BufferHandle buffer, uint64_t bytes) override;
			void destroyMesh(MeshHandle handle) override;
			void updateTransform(MeshHandle handle, const glm::mat4& transform) override;

		private:
			GPUDrivenRenderer* m_owner{nullptr};
		};

		class LightResourceBindingAdapter final : public ILightResourceBinding
		{
		public:
			void attach(GPUDrivenRenderer& owner) noexcept { m_owner = &owner; }
			void init(rhi::Device& device, const LightCreateParams& params) override;
			void deinit() override;
			void updatePointLights(uint32_t frameIndex,
			                       const std::vector<shaderio::LightData>& lights) override;
			void updateSpotLights(uint32_t frameIndex,
			                      const std::vector<shaderio::LightData>& lights) override;
			void updateCoarseCullingUniforms(
				uint32_t frameIndex, const shaderio::LightCoarseCullingUniforms& uniforms) override;
			[[nodiscard]] rhi::BufferHandle getPointLightBuffer(uint32_t frameIndex) const override;
			[[nodiscard]] rhi::BufferHandle getSpotLightBuffer(uint32_t frameIndex) const override;
			[[nodiscard]] rhi::BufferHandle getPointCoarseBoundsBuffer(uint32_t frameIndex) const override;
			[[nodiscard]] rhi::BufferHandle getSpotCoarseBoundsBuffer(uint32_t frameIndex) const override;
			[[nodiscard]] rhi::BufferHandle getCoarseCullingUniformBuffer(uint32_t frameIndex) const override;

		private:
			GPUDrivenRenderer* m_owner{nullptr};
		};

		void installResourceBindings() noexcept;

		RenderDevice m_renderer;
		// A109: declared after m_renderer so reverse member destruction keeps the
		// underlying rhi::Device alive longer than externalized pipeline/ImGui/CSM/scene hosts.
		PipelineResources m_pipelineResources;
		ImGuiOverlayHost m_imguiHost;
		CSMShadowResources m_csmShadowResources{};
		SceneResources m_sceneResources{};
		MeshPool m_sceneMeshPool{};
		LightResources m_sceneLightResources{};
		SceneResourceBinding m_sceneResourceBinding{};
		MeshResourceBindingAdapter m_sceneMeshResourceBinding{};
		LightResourceBindingAdapter m_sceneLightResourceBinding{};
		std::array<rhi::TextureViewHandle, shaderio::LCascadeCount> m_csmCascadeViewHandles{};
		rhi::TextureViewHandle m_csmCascadeArrayViewHandle{};
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		std::unique_ptr<GPUDrivenSceneTransactionBridge> m_sceneTransactionBridge;
		AtomicSharedPtr<const SceneTransactionRendererState>
			m_sceneTransactionRendererState;
		std::shared_ptr<const SceneTransactionRendererState>
			m_sceneTransactionRendererStateLease;
		uint32_t m_sceneTransactionConcreteObjectGeneration{1u};
		uint64_t m_sceneTransactionRendererStateGeneration{0u};
		uint64_t m_sceneTransactionAppliedRegistryGeneration{0u};
		editor::RendererInstanceId m_editorRendererIdentity{};
		editor::RendererDeviceId m_editorDeviceIdentity{};
		bool m_editorDeviceIdentityInitialized{false};
#endif
		PassExecutor m_passExecutor;
		DrawStream m_drawStream;
		DDGIConfig m_ddgiConfig{};
		PassGpuProfileState m_passGpuProfile;
		PassProfilingHooks m_passProfilingHooks{this};
		GPUSceneRegistry m_sceneRegistry;
		HiZDepthPyramid m_hiZDepthPyramid;
		GPUDrivenLightResources m_lightResources;
		GPUMeshletBuffer m_meshletBuffer;
		rhi::BufferHandle m_shadowPackedVertexBufferRHI{};
		rhi::BufferHandle m_shadowPackedIndexBufferRHI{};
		std::vector<shaderio::Meshlet> m_meshletDataCpu;
		std::vector<uint32_t> m_meshletIndicesCpu;
		std::vector<shaderio::GPUCullObject> m_meshletCullObjectsCpu;
		std::vector<uint32_t> m_visibilitySortInputObjects;
		// GPUSceneObject index per transparent sort input; the GPU keygen derives the key.
		std::vector<uint32_t> m_visibilitySortInputSceneObjects;
		glm::vec3 m_visibilitySortCameraPosition{0.0f};
		std::vector<shaderio::DrawUniforms> m_persistentDrawData;
		std::vector<SceneUploadResult::SceneDrawRecord> m_sceneDrawRecords;
		// Backend-agnostic hardware-RT acceleration structure manager (BLAS compaction + TLAS build/refit + ResidencySet).
		AccelerationStructureManager m_asManager;
		// Unified GPU geometry & material database (packed RT vertex/index arenas + PBR materials).
		GPUGeometryMaterialDB m_geometryMaterialDB;
		std::vector<SubmittedTransformHistory> m_transformHistoryByDrawRecord;
		std::vector<PersistentDrawIdentity> m_drawIdentityByDrawIndex;
		std::vector<std::vector<uint32_t>> m_drawIndicesByDrawRecord;
		std::vector<uint32_t> m_dirtyPersistentDrawIndices;
		std::vector<PersistentDrawFrameUploadState> m_persistentDrawFrameUploads;
		std::optional<editor::SceneMaterialColorPreview>
			m_editorMaterialColorPreview;
		std::unique_ptr<GPUDrivenDepthPrepass> m_depthPrepass;
		// Hybrid RT per-frame schedule (feature 001-hybrid-rt-gi, T022). Computed once per frame;
		// it is the only place that decides which ray-traced features run.
		FeatureSchedule m_rtSchedule{};
		// Feature 002: built by the app (the single owner of CLI/settings) and published into the pass
		// context each frame, exactly like m_rtSchedule.
		IntroFrameSchedule m_introSchedule{};
		// A314: binding environment for the frame being recorded, published into the pass context.
		// Filled once per render() call from the frame-local argument tables and extents.
		PassBindings m_passBindings{};
		// A301: visibility module inputs for the frame being recorded.
		VisibilityFrameData m_visibilityFrame{};
		// A301/A317: renderer-owned visibility module state (bootstrap ring + publication tracking).
		VisibilityResources m_visibilityResources{};
		uint32_t m_rtScheduleLoggedState{0xFFFFFFFFu};

	public:
		[[nodiscard]] const FeatureSchedule& getRTSchedule() const { return m_rtSchedule; }
		// Feature 002: the app owns CLI/settings and builds the schedule once per settings change; the
		// renderer only stores it and republishes it into the pass context each frame.
		// A301: publish the visibility module inputs once the scene view for the frame is refreshed.
		void publishVisibilityFrame(uint32_t frameIndex);
		void setIntroSchedule(const IntroFrameSchedule& schedule);
		[[nodiscard]] const IntroFrameSchedule& getIntroSchedule() const { return m_introSchedule; }
		// A314: the passes read this instead of asking this class for the binding environment.
		[[nodiscard]] const PassBindings& getPassBindings() const { return m_passBindings; }
		// A301: visibility module inputs for the frame being recorded.
		[[nodiscard]] const VisibilityFrameData& getVisibilityFrame() const { return m_visibilityFrame; }
		[[nodiscard]] bool isIntroReferenceAvailable() const;
		[[nodiscard]] ReferenceAccumulatorState getIntroReferenceState() const { return m_introReferenceState; }
		void setIntroReferenceTargetSamples(uint32_t samples);
		void setIntroReferenceMaxBounces(uint32_t bounces);
		void resetIntroReferenceAccumulation() { m_introReferenceState.restartedThisFrame = true; }
		void setPTDebugQuadConfig(const PTDebugQuadConfig& config);
		[[nodiscard]] const PTDebugQuadConfig& getPTDebugQuadConfig() const { return m_ptDebugQuadConfig; }
		[[nodiscard]] ImGuiRhiRenderer::TextureID getPTDebugQuadTextureId() const { return m_ptDebugQuadTextureId; }
		void recordPTDebugQuad(const struct PassContext& context);

		// Feature 002 T016: records the built-in reference path tracer for this frame. Returns false
		// when the pass is not scheduled, converged, or its resources are not ready, so the caller can
		// report an early-out instead of silently dispatching into nothing.
		bool recordIntroReference(const struct PassContext& context);

	private:
		bool initIntroReferenceResources();
		bool m_introReferenceReady{false};
		bool m_introReferenceLogged{false};
		rhi::PipelineHandle m_introReferencePipeline{};
		rhi::ArgumentLayoutHandle m_introRefSrvLayout{};
		rhi::ArgumentLayoutHandle m_introRefUavLayout{};
		rhi::ArgumentLayoutHandle m_introRefSamplerLayout{};
		rhi::ArgumentTableHandle m_introRefSrvTables[3]{};
		rhi::ArgumentTableHandle m_introRefUavTables[3]{};
		rhi::ArgumentTableHandle m_introRefSamplerTables[3]{};
		bool initPTDebugQuadResources();
		bool ensurePTDebugQuadTarget(rhi::Extent2D targetExtent);
		void destroyPTDebugQuadTarget();
		void shutdownPTDebugQuadResources();
		PTDebugQuadConfig m_ptDebugQuadConfig{};
		rhi::Extent2D m_ptDebugQuadExtent{};
		rhi::TextureHandle m_ptDebugQuadImage{};
		rhi::TextureViewHandle m_ptDebugQuadView{};
		rhi::TextureHandle m_ptDebugUintFallbackImage{};
		rhi::TextureViewHandle m_ptDebugUintFallbackView{};
		bool m_ptDebugUintFallbackInitialized{false};
		ImGuiRhiRenderer::TextureID m_ptDebugQuadTextureId{0u};
		rhi::ArgumentLayoutHandle m_ptDebugQuadLayout{};
		std::array<rhi::ArgumentTableHandle, 3> m_ptDebugQuadTables{};
		rhi::PipelineHandle m_ptDebugQuadPipeline{};
		bool m_ptDebugQuadReady{false};
		bool m_ptDebugQuadLayoutInitialized{false};
		ReferenceTarget m_introReferenceTarget{};
		SHaRCRenderer m_sharcRenderer{};
		// T035: GPU counters + non-stalling readback. Created at the frame boundary alongside SHaRC.
		RTHybridTelemetry m_hybridTelemetry{};
		RTSubstituteCounters m_substituteCounters{};
		rhi::TextureHandle m_introReferenceInitializedImage{};
		ReferenceAccumulatorState m_introReferenceState{};
		IntroReferenceConstants m_introReferenceConstants{};

	public:

	private:
		void updateRTSchedule();
		std::unique_ptr<GPUDrivenDepthPyramidPass> m_depthPyramidPass;
		std::unique_ptr<GPUDrivenCullingPass> m_gpuCullingPass;
		std::unique_ptr<GPUDrivenVisibilitySortPass> m_visibilitySortPass;
		std::unique_ptr<GPUDrivenClusteredLightCullingPass> m_clusteredLightCullingPass;
		std::unique_ptr<GPUDrivenCSMShadowPass> m_csmShadowPass;
		std::unique_ptr<GPUDrivenShadowAtlasPass> m_shadowAtlasPass;
		std::unique_ptr<GPUDrivenGBufferPass> m_gbufferPass;
		std::unique_ptr<GPUDrivenLightPass> m_lightPass;
		std::unique_ptr<GPUDrivenSkyboxPass> m_skyboxPass;
		std::unique_ptr<GPUDrivenAOPass> m_aoPass;
		std::unique_ptr<GPUDrivenSSRPass> m_ssrPass;
		std::unique_ptr<SHaRCUpdatePass> m_sharcUpdatePass;
		std::unique_ptr<SHaRCResolvePass> m_sharcResolvePass;
		std::unique_ptr<RTGITracePass> m_rtgiTracePass;
		std::unique_ptr<UnifiedPathTracePass> m_unifiedPathTracePass;
		std::unique_ptr<RTGIDenoisePass> m_rtgiDenoisePass;
		std::unique_ptr<StochasticDirectLightPass> m_stochasticDirectLightPass;
		std::unique_ptr<RTAOPass> m_rtaoPass;
		std::unique_ptr<SurfaceHistoryCapturePass> m_surfaceHistoryCapturePass;
		// DDGI (Wave D1-2): Global SDF clear/compose/mipmap compute pass.
		// Software DDGI fallback (FlaxDDGI + Global SDF).
		std::unique_ptr<GlobalSDFPass> m_globalSDFPass;

		// Flax DDGI (FGI-042): cascaded probe resources + state encoding.
		FlaxDDGIResources m_flaxDDGIResources;
		// Flax GI (FGI-030): Global Surface Atlas textures and buffers.
		GlobalSurfaceAtlasPass m_surfaceAtlasPass;
		// Flax GI (FGI-031/032): tile rasterization and clear pass.
		SurfaceAtlasRasterPass m_surfaceAtlasRasterPass;
		// Flax DDGI cascade descriptors (CPU-computed each frame).
		std::vector<DDGICascadeDesc> m_flaxDDGICascades;
	// Flax GI (FGI-056): per-cascade update scheduling
	static constexpr uint32_t kFlaxCascadeUpdateFrequencies[4] = {2, 3, 5, 7};
	std::vector<uint32_t> m_flaxCascadeFrameCounters;
	glm::vec3 m_flaxLastCameraPosition{0.0f};
	bool m_flaxCascadesNeedUpdate{true};
	glm::vec3 m_cachedLightDirection{0.4f, 0.7f, 0.3f};
	glm::vec3 m_cachedLightColor{0.7f, 0.55f, 0.35f};
	bool m_cachedFlaxLightValid{false};
	[[nodiscard]] glm::vec3 computeFlaxCoverageCenter(const glm::vec3& cameraPosition) const;
	void rebuildFlaxRadianceSources();
	void updateFlaxCascadeScheduling(const glm::vec3& cameraPos);
		GlobalSDFMeshEntry m_ddgiMeshSDFEntry{};
		bool m_ddgiMeshSDFLoaded{false};
		std::string m_ddgiMeshSDFPath;
		// DDGI (Wave D3-2): probe visualization debug draw. Resources are only
		// created for the current DDGI path; the draw additionally
		// requires the ImGui "DDGI Probe Visualize" checkbox (default false).
		std::unique_ptr<DDGIDebugPass> m_ddgiDebugPass;
	std::unique_ptr<FlaxDDGIPass> m_flaxDDGIPass;
		std::unique_ptr<GPUDrivenVelocityPass> m_velocityPass;
		std::unique_ptr<GPUDrivenTAAResolvePass> m_taaResolvePass;
		std::unique_ptr<GPUDrivenBloomPrefilterPass> m_bloomPrefilterPass;
		std::unique_ptr<GPUDrivenBloomDownsamplePass> m_bloomDownsamplePass;
		std::unique_ptr<GPUDrivenFinalColorPass> m_finalColorPass;
		std::unique_ptr<GPUDrivenForwardPass> m_forwardPass;
#if !defined(__ANDROID__)
		std::unique_ptr<RenderPassNode> m_editorOccurrencePass;
		std::unique_ptr<RenderPassNode> m_editorHighlightPass;
		std::unique_ptr<EditorOverlayPass> m_editorOverlayPass;
		std::uint64_t m_lastEditorOverlayInputSerial{0u};
		std::uint64_t m_overlayPassSerial{0u};
#endif
		std::unique_ptr<GPUDrivenPresentPass> m_presentPass;
		std::unique_ptr<GPUDrivenImguiPass> m_imguiPass;
		GPUDrivenSceneView m_sceneView{};
		GPUDrivenVisibilityInputs m_visibilityInputs{};
		GPUDrivenFrameTargets m_frameTargets{};
		PostProcessTargets m_postProcessTargets{};
		GPUDrivenRuntimeStats m_runtimeStats{};
		SceneUploadResult m_activeUploadResultStorage{};
		const SceneUploadResult* m_activeUploadResult{nullptr};
		std::unordered_map<uint64_t, GPUSceneObjectHandle> m_objectHandleByMeshHandle;
		std::unordered_map<uint64_t, std::vector<GPUSceneObjectHandle>> m_objectHandlesByMeshHandle;
		std::unordered_map<uint64_t, uint32_t> m_drawIndexByMeshHandle;
		std::unordered_map<uint64_t, glm::mat4> m_previousTransformByMeshHandle;
		std::unordered_map<uint32_t, glm::mat4> m_previousTransformByDrawIndex;
		std::vector<GPUSceneObjectHandle> m_objectHandleByDrawRecord;
		std::vector<uint32_t> m_drawIndexByDrawRecord;
		std::vector<MeshHandle> m_meshHandleByDrawIndex;
		std::vector<uint32_t> m_opaqueDrawIndices;
		std::vector<uint32_t> m_alphaTestDrawIndices;
		std::vector<uint32_t> m_transparentDrawIndices;

		// Static portion of the visibility sort input, rebuilt only when the scene
		// topology version changes. Owned here because the GPU-driven visibility
		// diagnostic and the sort both consume it.
		std::vector<uint32_t> m_cachedStaticVisibilitySortObjects;
		std::vector<uint32_t> m_cachedStaticVisibilitySortKeys;
		uint64_t m_cachedStaticVisibilitySortTopologyVersion{0};
		rhi::ArgumentLayoutHandle m_visibilitySortArgumentLayout{};
		PipelineHandle m_visibilitySortPipelineHandle{};
		rhi::ArgumentLayoutHandle m_visibilitySortKeygenArgumentLayout{};
		PipelineHandle m_visibilitySortKeygenPipelineHandle{};
		std::vector<VisibilitySortFrameResources> m_visibilitySortFrames;
		PipelineHandle m_transparentVisibilityPatchPipelineHandle{};
		rhi::ArgumentLayoutHandle m_transparentVisibilityPatchArgumentLayout{};
		std::vector<TransparentVisibilityFrameResources> m_transparentVisibilityPatchFrames;
		// Wave 9: lighting-input (set LSetTextures) and lighting-scene (set LSetScene) are RHI
		// ArgumentLayouts + owned ArgumentTables. The coarse-culling set (point/spot + clustered)
		// is likewise RHI; its 9 light-resource buffers are mirrored as owned=false RHI handles.
		rhi::ArgumentLayoutHandle m_lightingArgumentLayout{};
		rhi::ArgumentLayoutHandle m_lightingSceneArgumentLayout{};
		rhi::ArgumentLayoutHandle m_lightCoarseCullingArgumentLayout{};
		std::vector<rhi::BufferHandle> m_lightCoarseCullingBufferHandles;
		// Stable light-resource buffer handles (owned=false) consumed by the lighting-input set.
		std::vector<rhi::BufferHandle> m_lightingInputBufferHandles;
		std::vector<rhi::ArgumentTableHandle> m_lightCoarseCullingArgumentTables;
		std::vector<rhi::ArgumentTableHandle> m_lightingSceneArgumentTables;
		std::vector<rhi::ArgumentTableHandle> m_lightingInputArgumentTables;
		std::vector<rhi::ArgumentTableHandle> m_lightOpaqueInputArgumentTables;
		std::vector<rhi::ArgumentTableHandle> m_bloomPrefilterArgumentTables;
		std::vector<std::array<rhi::ArgumentTableHandle, 4>> m_bloomStepInputArgumentTables;
		std::vector<rhi::ArgumentTableHandle> m_taaResolveInputArgumentTables;
		rhi::ArgumentLayoutHandle m_finalColorInputArgumentLayout{};
		std::vector<rhi::ArgumentTableHandle> m_finalColorInputArgumentTables;
		rhi::SamplerHandle m_linearClampSamplerHandle{};
		rhi::SamplerHandle m_linearRepeatSamplerHandle{};
		rhi::SamplerHandle m_shadowPointClampSamplerHandle{};
		rhi::SamplerHandle m_iblCubeSamplerHandle{};
		rhi::SamplerHandle m_iblLutSamplerHandle{};
		std::array<rhi::ArgumentLayoutHandle, 2> m_lightPipelineArgumentLayouts{};
		std::array<rhi::ArgumentLayoutHandle, 2> m_finalColorPipelineArgumentLayouts{};
		// Fullscreen graphics pipelines now live in the device pipeline registry; only
		// their handles are tracked here.
		PipelineHandle m_gpuDrivenLightHdrPipeline{};
		PipelineHandle m_gpuDrivenSkyboxPipeline{};
		PipelineHandle m_gpuDrivenTAAResolvePipeline{};
		PipelineHandle m_gpuDrivenBloomPrefilterPipeline{};
		PipelineHandle m_gpuDrivenBloomDownsamplePipeline{};
		PipelineHandle m_gpuDrivenBloomUpsamplePipeline{};
		PipelineHandle m_gpuDrivenFinalColorPipeline{};
		PipelineHandle m_gpuDrivenVelocityPipeline{};
		PipelineHandle m_clusteredLightCullingPipeline{};
		// Wave 9: AO/SSR sets are RHI ArgumentLayouts + owned/temporary ArgumentTables.
		rhi::ArgumentLayoutHandle m_aoArgumentLayout{};
		// AO uses persistent argument tables; SSR builds frame-local tables.
		PipelineHandle m_gtaoPipelineHandle{};
		PipelineHandle m_aoDenoisePipelineHandle{};
		PipelineHandle m_ssrTracePipelineHandle{};
		PipelineHandle m_ssrDenoisePipelineHandle{};
		rhi::ArgumentLayoutHandle m_ssrLayoutHandle{};
		std::vector<rhi::ArgumentTableHandle> m_aoArgumentTables;
		std::vector<rhi::ArgumentTableHandle> m_aoDenoiseArgumentTables;
		// SSR denoise reuses m_aoArgumentLayout (2 sampled + 1 storage, compute).
		std::vector<rhi::ArgumentTableHandle> m_ssrDenoiseArgumentTables;
#if !defined(__ANDROID__)
		mutable std::mutex m_editorPickingMutex;
		std::shared_ptr<EditorPickingGpuTarget> m_editorPickingTarget;
		std::vector<std::shared_ptr<EditorPickingGpuTarget>>
			m_retiredEditorPickingTargets;
		std::optional<EditorPickingPublishedFrame> m_editorPickingPublishedFrame;
		std::optional<EditorPickingPublishedFrame> m_editorPickingRecordedFrame;
		std::vector<EditorPickingTicketResources> m_editorPickingTickets;
		std::vector<EditorPickingTicketResources> m_retiredEditorPickingTickets;
		std::vector<EditorPickingTicketResources> m_unfencedEditorPickingTickets;
		std::vector<rhi::ArgumentTableHandle> m_editorPickTablePool;
		std::vector<rhi::ArgumentTableHandle> m_editorPickAvailableTables;
		std::optional<editor::EditorHighlightState> m_editorHighlightState;
		EditorGpuInteractionDiagnostics m_editorInteractionDiagnostics{};
		std::vector<EditorHighlightFrameResources> m_editorHighlightFrames;
		std::optional<EditorOverlayPreparedFrame> m_editorOverlayPreparedFrame;
		uint64_t m_nextEditorPickingTicket{0u};
		bool m_editorPickingFormatsSupported{false};
		rhi::ArgumentLayoutHandle m_editorPickSampleLayout{};
		rhi::ArgumentLayoutHandle m_editorHighlightLayout{};
		// Picking-only draw layout: the editor_picking shader module declares just
		// drawData (set 2 binding 1), so its Metal ABI places drawData at buffer 1.
		// It must NOT reuse mdiDrawLayout, which carries an extra draw binding to
		// preserve the MDI module ABI (drawData at buffer 2) and would leave the
		// picking shader's buffer 1 unset.
		rhi::ArgumentLayoutHandle m_editorPickingDrawLayout{};
		rhi::ShaderLibraryHandle m_editorPickingShaderLibrary{};
		rhi::ShaderLibraryHandle m_editorHighlightShaderLibrary{};
		PipelineHandle m_editorPickingOpaquePipeline{};
		PipelineHandle m_editorPickingAlphaPipeline{};
		PipelineHandle m_editorPickingOpaqueDoubleSidedPipeline{};
		PipelineHandle m_editorPickingAlphaDoubleSidedPipeline{};
		PipelineHandle m_editorPickSamplePipeline{};
		PipelineHandle m_editorHighlightPipeline{};
#endif
		// Phase-7 compute targets: RHI-owned textures + their sampled/storage views.
		rhi::TextureHandle m_aoRawImage{};
		rhi::TextureViewHandle m_aoRawView{};
		// RTGI / RT-reflection targets (T1.2). Raw + temporal history run at the trace
		// resolution (rtgiResolutionScale); the resolved outputs are always full res.
		rhi::TextureHandle m_rtgiDiffuseRaw{};
		rhi::TextureViewHandle m_rtgiDiffuseRawView{};
		rhi::TextureHandle m_rtReflectionRaw{};
		rhi::TextureViewHandle m_rtReflectionRawView{};
		rhi::TextureHandle m_rtgiDiffuseHistory[2]{};
		rhi::TextureViewHandle m_rtgiDiffuseHistoryView[2]{};
		rhi::TextureHandle m_rtReflectionHistory[2]{};
		rhi::TextureViewHandle m_rtReflectionHistoryView[2]{};
		rhi::TextureHandle m_rtgiDiffuseResolved{};
		rhi::TextureViewHandle m_rtgiDiffuseResolvedView{};
		rhi::TextureHandle m_rtReflectionResolved{};
		rhi::TextureViewHandle m_rtReflectionResolvedView{};
		float m_rtgiAppliedResolutionScale{0.0f};
		rhi::Extent2D m_rtgiTraceExtent{};
		// Unified previous-frame surface history (PrevDepth + PrevNormal) shared by
		// all spatiotemporal denoisers and multi-bounce reprojection.
		TemporalSurfaceHistory m_temporalSurfaceHistory;
		SignalReconstruction m_signalReconstruction{};
		RadianceCache m_radianceCache{};
		RayScheduler m_rayScheduler{};
		StochasticDirectLightFeature m_stochasticDirectLightFeature{};
		rhi::ArgumentLayoutHandle m_rtgiSrvLayout{};
		rhi::ArgumentLayoutHandle m_rtgiUavLayout{};
		rhi::ArgumentLayoutHandle m_rtgiSamplerLayout{};
		rhi::ArgumentLayoutHandle m_rtgiCbvLayout{};
		rhi::ArgumentTableHandle m_rtgiSrvTables[3][2]{};
		rhi::ArgumentTableHandle m_rtgiUavTables[3][2]{};
		rhi::ArgumentTableHandle m_rtgiSamplerTables[3][2]{};
		rhi::ArgumentTableHandle m_rtgiCbvTables[3][2]{};
		PipelineHandle m_rtgiPipeline{};
		PipelineHandle m_rtReflectionPipeline{};
		// Step 6 unified indirect (T027).
		PipelineHandle m_introIndirectPipeline{};
		uint32_t m_rtgiInstanceCount{0u};
		// White-furnace test resources (only created when MGIP_RTGI_FURNACE=1).
		rhi::TextureHandle m_rtgiFurnaceEnvImage{};
		rhi::TextureViewHandle m_rtgiFurnaceEnvView{};
		rhi::BufferHandle m_rtgiFurnaceWhiteInstanceBuffer{};
		rhi::BufferHandle m_rtgiFurnaceReadbackBuffer{};
		rhi::BufferHandle m_rtgiFurnaceReflReadbackBuffer{};
		rhi::BufferHandle m_rtgiFurnaceColorBuffer{};
		uint64_t m_rtgiFurnacePendingFrame{0u};
		uint32_t m_rtgiFurnaceAttempts{0u};
		bool m_rtgiFurnaceDone{false};
		rhi::TextureHandle m_aoDenoisedImage{};
		rhi::TextureViewHandle m_aoDenoisedView{};
		rhi::TextureHandle m_ssrRawImage{};
		rhi::TextureViewHandle m_ssrRawView{};
		// Per-frame-slot cache for the SSR argument table. Rebuilt only when a binding source
		// changes; never registered in RenderDevice's transientArgumentTables because those are
		// destroyed at the start of every frame.
		struct SsrTempArgumentTable
		{
			rhi::ArgumentTableHandle table{};
			rhi::TextureViewHandle historyView{};
			rhi::TextureViewHandle depthView{};
			rhi::TextureViewHandle gbufferView0{};
			rhi::TextureViewHandle gbufferView1{};
			rhi::TextureViewHandle rawView{};
			rhi::BufferHandle cameraBuffer{};
			uint32_t cameraOffset{0};
		};
		std::vector<SsrTempArgumentTable> m_ssrTempArgumentTables;
		rhi::TextureHandle m_ssrDenoisedImage{};
		rhi::TextureViewHandle m_ssrDenoisedView{};
		rhi::TextureHandle m_shadowAtlasImage{};
		rhi::TextureViewHandle m_shadowAtlasView{};
		rhi::Extent2D m_phase7HalfExtent{};
		rhi::Extent2D m_shadowAtlasExtent{2048u, 2048u};
		uint32_t m_shadowAtlasTileSize{512u};
		uint32_t m_shadowAtlasAllocatedTiles{0};
		std::vector<shaderio::LightData> m_gpuDrivenPointLights;
		std::vector<shaderio::LightData> m_gpuDrivenSpotLights;
		std::vector<shaderio::FlaxDDGIRadianceSource> m_flaxRadianceSources;
		rhi::TextureHandle m_iblEnvironmentImage{};
		rhi::TextureViewHandle m_iblEnvironmentView{};
		IBLResources m_iblResources{};
		std::vector<rhi::BufferHandle> m_gpuDrivenRhiStagingBuffers;
		rhi::TextureFormat m_iblEnvironmentFormat{rhi::TextureFormat::undefined};
		rhi::Extent2D m_iblEnvironmentExtent{};
		uint32_t m_iblEnvironmentMipCount{0};
		uint64_t m_iblEnvironmentEstimatedBytes{0};
		bool m_iblEnvironmentLoaded{false};
		bool m_iblUsingFallback{true};
		bool m_cachedIBLEnvironmentEnabled{false};
		float m_cachedIBLEnvironmentIntensity{1.0f};
		std::string m_iblEnvironmentPath;
		std::string m_iblEnvironmentStatus{"Not initialized"};
		uint64_t m_sceneTopologyVersion{1};
		// Generation whose meshlet payloads currently back m_meshletBuffer. The GPU buffer is
		// single-instance, so a new published snapshot has to rebuild it.
		uint64_t m_meshletSourceGeneration{0};
		// Transaction-path shadow-packed geometry (CSM / ShadowAtlas). Built once per published
		// generation from the snapshot's SceneAsset so GPUDrivenCSMShadowPass actually has casters
		// on the scene-transaction load path (fixes missing sun shadows in Steps 0-3 / SC-004).
		uint64_t m_transactionShadowPackedGeneration{0};
		SceneUploadResult m_transactionShadowPackedStorage{};
		uint64_t m_shadowContentVersion{1};
		bool m_enableExperimentalMeshletPath{false};
		bool m_suspendSceneRendering{false};
		bool m_meshletUploadDirty{false};
		bool m_meshletMetadataFullRewriteDirty{false};
		bool m_sceneUploadRecorded{false};
		bool m_sceneUploadPending{false};
		bool m_persistentDrawDataDirty{false};
		bool m_previousTransformResetPending{false};
		bool m_hiZCameraHistoryValid{false};
		glm::vec3 m_lastHiZCameraPosition{0.0f};
		float m_lastHiZCameraDeltaDistance{0.0f};
		bool m_lastHiZFastCameraFallbackTriggered{false};
		shaderio::CameraUniforms m_temporalCameraUniforms{};
		shaderio::CameraUniforms m_previousCameraUniforms{};
		glm::mat4 m_previousJitteredViewProjection{1.0f};
		glm::vec2 m_currentTAAJitterUv{0.0f};
		// Set per-frame: MetalFX temporal upscaling is active (replaces TAA resolve).
		bool m_metalFxTemporalActive{false};
		bool m_metalFxHistoryValid{false};
		glm::vec2 m_previousTAAJitterUv{0.0f};
		bool m_previousCameraValid{false};
		bool m_taaHistoryValid{false};
		bool m_taaHistoryWrittenThisFrame{false};
		// Next physical image that a successful TAA resolve will write. This parity
		// advances only after an actual history write; unrelated temporal systems
		// continue to use m_temporalFrameCounter.
		uint32_t m_taaHistoryWriteIndex{0u};
		// Physical history-image terminal states. Logical read/write handles swap each
		// successful TAA resolve, so their next initialState must follow image parity rather
		// than a fixed cross-frame old-layout assumption.
		std::array<PersistentTextureState, 3> m_gbufferResourceStates{};
		PersistentTextureState m_sceneColorHdrResourceState{};
		PersistentTextureState m_velocityResourceState{};
		PersistentTextureState m_csmResourceState{};
		// These arrays are also physical-resource state: resize/lifecycle recreation
		// resets them to SceneResources' real post-create layout (General).
		std::array<rhi::ResourceState, 2> m_sceneColorHistoryStates{
			rhi::ResourceState::General,
			rhi::ResourceState::General,
		};
		// BloomDownsample owns a private nine-image chain (half input plus eight
		// intermediate/output targets). The executor sees each at its stable
		// inter-pass sampled state; the pass temporarily transitions destinations
		// to ColorAttachment and publishes them back to ShaderRead.
		std::array<rhi::ResourceState, 9> m_bloomResourceStates{
			rhi::ResourceState::General,
			rhi::ResourceState::General,
			rhi::ResourceState::General,
			rhi::ResourceState::General,
			rhi::ResourceState::General,
			rhi::ResourceState::General,
			rhi::ResourceState::General,
			rhi::ResourceState::General,
			rhi::ResourceState::General,
		};
		uint64_t m_temporalFrameCounter{0};
	};
} // namespace demo
