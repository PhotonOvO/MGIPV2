#pragma once

#include "GPUDrivenRenderer.h"
#include "DebugResourceRegistry.h"
#include "ISceneTransactions.h"
#if !defined(__ANDROID__)
#include "editor/ScenePicking.h"
#endif
#include <limits>

namespace demo
{
	class ISurfaceFactory
	{
	public:
		virtual ~ISurfaceFactory() = default;
		virtual std::unique_ptr<rhi::Surface> createSurface() const = 0;
	};

	class IRendererUi
	{
	public:
		virtual ~IRendererUi() = default;
		virtual void beginUiFrame() = 0;
		virtual void prepareUi(const RenderParams& params) = 0;
		virtual TextureHandle getViewportTextureHandle() const = 0;
		virtual uint64_t getViewportTextureID(TextureHandle handle) const = 0;
	};

#if !defined(__ANDROID__)
	class IScenePicking
	{
	public:
		virtual ~IScenePicking() = default;
		virtual std::optional<std::pair<editor::EditorPickFence, uint64_t>> editorPickPublication() const noexcept = 0;
		virtual std::optional<editor::RenderOccurrenceRecord> editorResolveOccurrence(
			const editor::EditorPickFence& fence,
			uint64_t occurrenceGeneration,
			editor::RenderOccurrenceId occurrence) const noexcept = 0;
		virtual std::optional<editor::RenderOccurrenceRecord> editorResolveOccurrence(
			const editor::EditorPickFence& fence,
			uint64_t occurrenceGeneration,
			editor::PrimitiveOccurrenceKey occurrence) const noexcept = 0;
		virtual bool editorNodeHighlightEligible(
			const editor::EditorPickFence& fence,
			uint64_t occurrenceGeneration,
			editor::NodeId node) const noexcept = 0;
		virtual editor::PickSubmitResult enqueueEditorPick(const editor::EditorPickRequest& request) = 0;
		virtual void pollEditorPickResults(std::vector<editor::EditorPickResult>& out) = 0;
		virtual void cancelEditorPicks() noexcept = 0;
		virtual bool editorPickingBusy() const noexcept = 0;
		virtual EditorGpuInteractionDiagnostics editorInteractionDiagnostics() const noexcept = 0;
		virtual bool editorOverlayAvailable() const noexcept = 0;
		virtual EditorOverlayPassDiagnostics editorOverlayDiagnostics() const noexcept = 0;
		virtual bool setEditorHighlight(
			const editor::SceneSelectionValue& selection,
			editor::SelectionRevision revision) noexcept = 0;
	};
#endif

	class ISceneUpload
	{
	public:
		virtual ~ISceneUpload() = default;
		virtual void initializeGltfUploadResult(const GltfModel& model, GltfUploadResult& outResult) const = 0;
		virtual void uploadGltfModelBatch(
			const GltfModel& model,
			std::span<const uint32_t> textureIndices,
			std::span<const uint32_t> materialIndices,
			std::span<const uint32_t> meshIndices,
			GltfUploadResult& ioResult,
			rhi::CommandBuffer& cmd) = 0;
		virtual SceneUploadResult commitSceneUploadPlan(const SceneAsset&, const SceneUploadPlan&,
		                                              rhi::CommandBuffer&) = 0;
		virtual void waitForRuntimeSceneReaders() = 0;
		[[nodiscard]] virtual const char* updateRuntimeScene(SceneAsset& asset, const SceneUploadResult& binding,
		                                                   RuntimeSceneUpdate changes) = 0;
		virtual void executeUploadCommand(std::function<void(rhi::CommandBuffer&)> uploadFn) = 0;
		virtual void setSceneRenderingSuspended(bool suspended) = 0;
		virtual void destroyGltfResources(const GltfUploadResult& result) = 0;
		virtual MaterialHandle getMaterialHandle(uint32_t slot) const = 0;
		virtual void waitForIdle() = 0;
	};

#if !defined(__ANDROID__)
	class IDisplayControl
	{
	public:
		virtual ~IDisplayControl() = default;
		virtual void setVSync(bool enabled) = 0;
		virtual bool getVSync() const = 0;
		virtual void setFullscreen(bool enabled, void* platformHandle) = 0;
		virtual const char* getSwapchainPresentModeName() const = 0;
		virtual uint32_t getSwapchainImageCount() const = 0;
		virtual rhi::Extent2D getDisplayExtent() const = 0;
		virtual bool supportsTemporalUpscaling() const = 0;
	};

	class IGiDebug
	{
	public:
		virtual ~IGiDebug() = default;
		virtual DDGIConfig getDDGIConfig() const = 0;
		virtual void setDDGIConfig(const DDGIConfig& config) = 0;
		virtual void setDDGIEnabled(bool enabled) = 0;
		virtual bool loadDDGIMeshSDF(const std::filesystem::path& path, std::string& outError) = 0;
		virtual FlaxGIDebugSnapshot getFlaxGIDebugSnapshot() const = 0;
		virtual FlaxGIDebugViewSet getFlaxGIDebugViewSet() const = 0;
		virtual bool supportsRayQueryInCompute() = 0;
	};

	class IReferenceControl
	{
	public:
		virtual ~IReferenceControl() = default;
		virtual void setIntroSchedule(const IntroFrameSchedule& schedule) = 0;
		virtual IntroFrameSchedule getIntroSchedule() const = 0;
		virtual bool isIntroReferenceAvailable() const = 0;
		virtual ReferenceAccumulatorState getIntroReferenceState() const = 0;
		virtual void setIntroReferenceTargetSamples(uint32_t samples) = 0;
		virtual void setIntroReferenceMaxBounces(uint32_t bounces) = 0;
		virtual void resetIntroReferenceAccumulation() = 0;
		virtual void setPTDebugQuadConfig(const PTDebugQuadConfig& config) = 0;
		virtual ScreenOverlay::TextureID getPTDebugQuadTextureId() const = 0;
		virtual uint32_t getActivePTDebugSignalMask() const = 0;
	};

	class IShadowDebug
	{
	public:
		virtual ~IShadowDebug() = default;
		virtual const shaderio::ShadowUniforms* getShadowUniformsData() const = 0;
		virtual uint32_t getCascadeResolution() const = 0;
	};

	class ITelemetry
	{
	public:
		virtual ~ITelemetry() = default;
		virtual const shaderio::GPUCullStats& getLastGPUCullingStats() const = 0;
		virtual bool isGPUCullingStatsValid() const = 0;
		virtual RuntimeProfileSnapshot getRuntimeProfileSnapshot() const = 0;
		virtual rhi::RHIHotPathCounters getRhiHotPathCounters() const noexcept = 0;
		virtual HybridTelemetrySnapshot getHybridTelemetrySnapshot() const noexcept = 0;
		virtual const RTSubstituteCounters& getSubstituteCounters() const noexcept = 0;
		virtual void resetSubstituteCounters() noexcept = 0;
		virtual void resetRhiHotPathCounters() noexcept = 0;
		virtual uint32_t frameSlotCount() const = 0;
		virtual VisibilityDiagnostics visibilityDiagnostics() const = 0;
		virtual GPUDrivenRuntimeStats getGPUDrivenRuntimeStats() const = 0;
		virtual bool isExperimentalMeshletPathEnabled() const = 0;
		virtual RayScheduler::ReflectionTileStats getReflectionTileStats() const = 0;
	};

	class ISceneValidation
	{
	public:
		virtual ~ISceneValidation() = default;
		virtual void validateSceneRegistry() = 0;
	};
#endif

} // namespace demo

namespace demo::legacy
{
	class LegacySurfaceFactory final : public ISurfaceFactory
	{
		GPUDrivenRenderer& gpu;

	public:
		explicit LegacySurfaceFactory(GPUDrivenRenderer& renderer) : gpu(renderer) {}

		std::unique_ptr<rhi::Surface> createSurface() const override
		{ return gpu.createSurface(); }
	};

	class LegacyRendererUi final : public IRendererUi
	{
		GPUDrivenRenderer& gpu;

	public:
		explicit LegacyRendererUi(GPUDrivenRenderer& renderer) : gpu(renderer) {}

		void prepareUi(const RenderParams& params) override { gpu.prepareUi(params); }
		void beginUiFrame() override
		{ gpu.beginUiFrame(); }

		TextureHandle getViewportTextureHandle() const override
		{ return gpu.getViewportTextureHandle(); }

		uint64_t getViewportTextureID(TextureHandle handle) const override
		{ return gpu.getViewportTextureID(handle); }
	};

#if !defined(__ANDROID__)
	class LegacyScenePicking final : public IScenePicking, private editor::IScenePickingTerminalSink
	{
		GPUDrivenRenderer& gpu;
		uint64_t m_shutdownPickTerminalCount{};
		editor::ScenePicking m_scenePicking;

	public:
		explicit LegacyScenePicking(GPUDrivenRenderer& renderer) : gpu(renderer), m_scenePicking(renderer, *this) {}

		std::optional<std::pair<editor::EditorPickFence, uint64_t>> editorPickPublication() const noexcept override
		{ return gpu.editorPickPublication(); }

		std::optional<editor::RenderOccurrenceRecord> editorResolveOccurrence(
			const editor::EditorPickFence& fence,
			uint64_t occurrenceGeneration,
			editor::RenderOccurrenceId occurrence) const noexcept override
		{
			return gpu.editorResolveOccurrence(
				fence, occurrenceGeneration, occurrence);
		}

		std::optional<editor::RenderOccurrenceRecord> editorResolveOccurrence(
			const editor::EditorPickFence& fence,
			uint64_t occurrenceGeneration,
			editor::PrimitiveOccurrenceKey occurrence) const noexcept override
		{
			return gpu.editorResolveOccurrence(
				fence, occurrenceGeneration, occurrence);
		}

		bool editorNodeHighlightEligible(
			const editor::EditorPickFence& fence,
			uint64_t occurrenceGeneration,
			editor::NodeId node) const noexcept override
		{
			return gpu.editorNodeHighlightEligible(
				fence, occurrenceGeneration, node);
		}

		editor::PickSubmitResult enqueueEditorPick(const editor::EditorPickRequest& request) override
		{
			editor::SceneRenderOccurrenceSnapshot snapshot =
				gpu.editorOccurrenceSnapshot(request);
			return snapshot
				? m_scenePicking.submit(request, std::move(snapshot))
				: editor::PickSubmitResult{
					editor::PickSubmitStatus::rejectedSnapshot, request.serial};
		}

		void pollEditorPickResults(std::vector<editor::EditorPickResult>& out) override
		{
			out.reserve(out.size() + m_scenePicking.pendingCount());
			m_scenePicking.poll(out);
		}

		void cancelEditorPicks() noexcept override
		{ m_scenePicking.cancelAll(); }

		bool editorPickingBusy() const noexcept override
		{ return gpu.editorPickingBusy(); }

		EditorGpuInteractionDiagnostics editorInteractionDiagnostics() const noexcept override
		{ return gpu.editorInteractionDiagnostics(); }

		bool editorOverlayAvailable() const noexcept override
		{ return gpu.editorOverlayAvailable(); }

		EditorOverlayPassDiagnostics editorOverlayDiagnostics() const noexcept override
		{ return gpu.editorOverlayDiagnostics(); }

		bool setEditorHighlight(
			const editor::SceneSelectionValue& selection,
			editor::SelectionRevision revision) noexcept override
		{ return gpu.setEditorHighlight(selection, revision); }

		void onTerminal(const editor::EditorPickResult& result) noexcept override
		{
			(void)result;
			if (m_shutdownPickTerminalCount !=
				std::numeric_limits<uint64_t>::max())
			{
				++m_shutdownPickTerminalCount;
			}
		}

		void cancelAuthority(editor::EditorDocumentAuthority authority) noexcept
		{ m_scenePicking.cancelAuthority(authority); }

		void invalidateForViewChange()
		{
			m_scenePicking.cancelAll();
			gpu.invalidateEditorPickingPublication();
		}

		void drainForShutdown()
		{
			m_scenePicking.cancelAll();
			try
			{
				std::vector<editor::EditorPickResult> terminals;
				terminals.reserve(m_scenePicking.pendingCount());
				m_scenePicking.poll(terminals);
				for (const editor::EditorPickResult& terminal : terminals)
				{
					onTerminal(terminal);
				}
			}
			catch (...)
			{
				// ScenePicking's noexcept destructor accounts for any still-buffered
				// terminals through the allocation-free shutdown sink.
			}
			gpu.clearEditorHighlight();
		}
	};
#endif

	class LegacySceneUpload final : public ISceneUpload
	{
		GPUDrivenRenderer& gpu;
#if !defined(__ANDROID__)
		LegacyScenePicking& picks;
#endif

	public:
		explicit LegacySceneUpload(GPUDrivenRenderer& renderer
#if !defined(__ANDROID__)
			, LegacyScenePicking& picking
#endif
		) : gpu(renderer)
#if !defined(__ANDROID__)
			, picks(picking)
#endif
		{}

		void initializeGltfUploadResult(const GltfModel& model, GltfUploadResult& outResult) const override
		{ gpu.initializeGltfUploadResult(model, outResult); }

		void uploadGltfModelBatch(
			const GltfModel& model,
			std::span<const uint32_t> textureIndices,
			std::span<const uint32_t> materialIndices,
			std::span<const uint32_t> meshIndices,
			GltfUploadResult& ioResult,
			rhi::CommandBuffer& cmd) override
		{ gpu.uploadGltfModelBatch(model, textureIndices, materialIndices, meshIndices, ioResult, cmd); }

		SceneUploadResult commitSceneUploadPlan(const SceneAsset& asset, const SceneUploadPlan& plan,
		                                        rhi::CommandBuffer& commands) override
		{ return gpu.commitSceneUploadPlan(asset, plan, commands); }

		void waitForRuntimeSceneReaders() override { gpu.waitForRuntimeSceneReaders(); }

		const char* updateRuntimeScene(SceneAsset& asset, const SceneUploadResult& binding,
		                               RuntimeSceneUpdate changes) override
		{ return gpu.applyRuntimeUpdate(asset, binding, changes); }

		void executeUploadCommand(std::function<void(rhi::CommandBuffer&)> uploadFn) override
		{ gpu.executeUploadCommand(std::move(uploadFn)); }

		void setSceneRenderingSuspended(bool suspended) override
		{
#if !defined(__ANDROID__)
			if (suspended)
				picks.invalidateForViewChange();
#endif
			gpu.setSceneRenderingSuspended(suspended);
		}

		void destroyGltfResources(const GltfUploadResult& result) override
		{ gpu.destroyGltfResources(result); }

		MaterialHandle getMaterialHandle(uint32_t slot) const override
		{ return gpu.getMaterialHandle(slot); }

		void waitForIdle() override
		{ gpu.waitForIdle(); }
	};

#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
	class LegacySceneTransactions final : public ISceneTransactions
	{
		GPUDrivenRenderer& gpu;
#if !defined(__ANDROID__)
		LegacyScenePicking& picks;
#endif

	public:
		explicit LegacySceneTransactions(GPUDrivenRenderer& renderer
#if !defined(__ANDROID__)
			, LegacyScenePicking& picking
#endif
		) : gpu(renderer)
#if !defined(__ANDROID__)
			, picks(picking)
#endif
		{}

		RendererSceneTransactionInitializationResult initializeSceneTransactions(
			RendererSceneTransactionInitialState initialState) noexcept override
		{ return gpu.initializeSceneTransactions(std::move(initialState)); }

		void resetSceneTransactions() noexcept override
		{
#if !defined(__ANDROID__)
			picks.cancelEditorPicks();
			gpu.clearEditorHighlight();
			gpu.invalidateEditorPickingPublication();
#endif
			gpu.resetSceneTransactions();
		}

		editor::SceneApplyResult applySceneChanges(const editor::ApplySceneChangeRequest& request) noexcept override
		{
#if !defined(__ANDROID__)
			picks.cancelAuthority(request.expectedTarget.authority);
			gpu.invalidateEditorPickingPublication();
#endif
			return gpu.applySceneChanges(request);
		}

		editor::SceneApplyResult applyFullSceneSnapshot(
			const ApplyFullSceneSnapshotRequest& request) noexcept override
		{
#if !defined(__ANDROID__)
			picks.cancelAuthority(request.transaction.expectedTarget.authority);
			gpu.invalidateEditorPickingPublication();
#endif
			return gpu.applyFullSceneSnapshot(request);
		}

		RendererSceneStateSnapshot activeSceneState() const noexcept override
		{ return gpu.activeSceneState(); }

		editor::RendererInstanceId editorRendererIdentity() const noexcept override
		{ return gpu.editorRendererIdentity(); }

		editor::RendererDeviceId editorDeviceIdentity() const noexcept override
		{ return gpu.editorDeviceIdentity(); }
	};
#endif

#if !defined(__ANDROID__)
	class LegacyDisplayControl final : public IDisplayControl
	{
		GPUDrivenRenderer& gpu;

	public:
		explicit LegacyDisplayControl(GPUDrivenRenderer& renderer) : gpu(renderer) {}

		void setVSync(bool enabled) override
		{ gpu.setVSync(enabled); }

		bool getVSync() const override
		{ return gpu.getVSync(); }

		void setFullscreen(bool enabled, void* platformHandle) override
		{ gpu.setFullscreen(enabled, platformHandle); }

		const char* getSwapchainPresentModeName() const override
		{ return gpu.getSwapchainPresentModeName(); }

		uint32_t getSwapchainImageCount() const override
		{ return gpu.getSwapchainImageCount(); }

		rhi::Extent2D getDisplayExtent() const override
		{ return gpu.getDisplayExtent(); }

		bool supportsTemporalUpscaling() const override
		{ return gpu.getRHIDevice().supportsTemporalUpscaling(); }
	};

	class LegacyGiDebug final : public IGiDebug
	{
		GPUDrivenRenderer& gpu;

	public:
		explicit LegacyGiDebug(GPUDrivenRenderer& renderer) : gpu(renderer) {}

		DDGIConfig getDDGIConfig() const override
		{ return gpu.getEditableDDGIConfig(); }

		void setDDGIConfig(const DDGIConfig& config) override
		{ gpu.setEditableDDGIConfig(config); }

		void setDDGIEnabled(bool enabled) override
		{ gpu.setDDGIEnabled(enabled); }

		bool loadDDGIMeshSDF(const std::filesystem::path& path, std::string& outError) override
		{ return gpu.loadDDGIMeshSDF(path, outError); }

		FlaxGIDebugSnapshot getFlaxGIDebugSnapshot() const override
		{ return gpu.getFlaxGIDebugSnapshot(); }

		FlaxGIDebugViewSet getFlaxGIDebugViewSet() const override
		{ return gpu.getFlaxGIDebugViewSet(); }

		bool supportsRayQueryInCompute() override
		{ return gpu.usesHybridGraph() && gpu.getRHIDevice().queryCapabilities().rayQueryInCompute; }
	};

	class LegacyReferenceControl final : public IReferenceControl
	{
		GPUDrivenRenderer& gpu;

	public:
		explicit LegacyReferenceControl(GPUDrivenRenderer& renderer) : gpu(renderer) {}

		void setIntroSchedule(const IntroFrameSchedule& schedule) override
		{ gpu.setIntroSchedule(schedule); }

		IntroFrameSchedule getIntroSchedule() const override
		{ return gpu.getIntroSchedule(); }

		bool isIntroReferenceAvailable() const override
		{ return gpu.isIntroReferenceAvailable(); }

		ReferenceAccumulatorState getIntroReferenceState() const override
		{ return gpu.getIntroReferenceState(); }

		void setIntroReferenceTargetSamples(uint32_t samples) override
		{ gpu.setIntroReferenceTargetSamples(samples); }

		void setIntroReferenceMaxBounces(uint32_t bounces) override
		{ gpu.setIntroReferenceMaxBounces(bounces); }

		void resetIntroReferenceAccumulation() override
		{ gpu.resetIntroReferenceAccumulation(); }

		void setPTDebugQuadConfig(const PTDebugQuadConfig& config) override
		{ gpu.setPTDebugQuadConfig(config); }

		ScreenOverlay::TextureID getPTDebugQuadTextureId() const override
		{ return gpu.getPTDebugQuadTextureId(); }

		uint32_t getActivePTDebugSignalMask() const override
		{ return gpu.getActivePTDebugSignalMask(); }
	};

	class LegacyShadowDebug final : public IShadowDebug
	{
		GPUDrivenRenderer& gpu;

	public:
		explicit LegacyShadowDebug(GPUDrivenRenderer& renderer) : gpu(renderer) {}

		const shaderio::ShadowUniforms* getShadowUniformsData() const override
		{ return gpu.getShadowUniformsData(); }

		uint32_t getCascadeResolution() const override
		{ return gpu.getCSMShadowResources().getCascadeResolution(); }
	};

	class SessionDebugResources final : public DebugResourceRegistry
	{
		GPUDrivenRenderer& gpu;

	public:
		explicit SessionDebugResources(GPUDrivenRenderer& renderer) : gpu(renderer) {}

		bool supports(DebugResource resource) const noexcept override
        {
            return resource == DebugResource::outputLdr || resource == DebugResource::outputHdr
                || (resource == DebugResource::sharcPairs && gpu.usesHybridGraph());
        }

    private:
        bool writeResource(DebugResource resource, const char* path) override
		{
			if(!path || !*path)
				return false;
			switch(resource)
			{
			case DebugResource::outputLdr:
				gpu.requestOutputTextureDump(path);
				return gpu.flushPendingOutputTextureDump();
			case DebugResource::outputHdr:
				gpu.requestOutputTextureHdrDump(path);
				return gpu.flushPendingOutputTextureHdrDump();
			case DebugResource::sharcPairs:
				return gpu.usesHybridGraph() && gpu.getHybridTelemetry().writeSharcPairs(path);
			}
			return false;
		}
	};

	class LegacyTelemetry final : public ITelemetry
	{
		GPUDrivenRenderer& gpu;

	public:
		explicit LegacyTelemetry(GPUDrivenRenderer& renderer) : gpu(renderer) {}

		const shaderio::GPUCullStats& getLastGPUCullingStats() const override
		{ return gpu.getLastGPUCullingStats(); }

		bool isGPUCullingStatsValid() const override
		{ return gpu.isGPUCullingStatsValid(); }

		RuntimeProfileSnapshot getRuntimeProfileSnapshot() const override
		{ return gpu.getRuntimeProfileSnapshot(); }

		rhi::RHIHotPathCounters getRhiHotPathCounters() const noexcept override
		{ return gpu.getRhiHotPathCounters(); }

		HybridTelemetrySnapshot getHybridTelemetrySnapshot() const noexcept override
		{ return gpu.getHybridTelemetry().snapshot(); }

		const RTSubstituteCounters& getSubstituteCounters() const noexcept override
		{ return gpu.getSubstituteCounters(); }

		void resetSubstituteCounters() noexcept override
		{ gpu.resetSubstituteCounters(); }

		void resetRhiHotPathCounters() noexcept override
		{ gpu.resetRhiHotPathCounters(); }

		uint32_t frameSlotCount() const override { return gpu.getFrameSlotCount(); }
		VisibilityDiagnostics visibilityDiagnostics() const override
		{ return gpu.getRenderDevice().getVisibilityDiagnostics(); }

		GPUDrivenRuntimeStats getGPUDrivenRuntimeStats() const override
		{ return gpu.getRuntimeStats(); }

		bool isExperimentalMeshletPathEnabled() const override
		{ return gpu.isExperimentalMeshletPathEnabled(); }

		RayScheduler::ReflectionTileStats getReflectionTileStats() const override
		{ return gpu.getRayScheduler().getLastReflectionTileStats(); }
	};

	class LegacySceneValidation final : public ISceneValidation
	{
		GPUDrivenRenderer& gpu;

	public:
		explicit LegacySceneValidation(GPUDrivenRenderer& renderer) : gpu(renderer) {}

		void validateSceneRegistry() override
		{ gpu.validateSceneRegistry(); }
	};
#endif

} // namespace demo::legacy
