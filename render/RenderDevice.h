#pragma once

#include "ImGuiRhiRenderer.h"
#include "../common/Handles.h"
#include "../common/HandlePool.h"
#include "../common/AtomicSharedPtr.h"
#include "ArgumentTables.h"
#include "DrawStream.h"
#include "DrawStreamDecoder.h"
#include "PassExecutor.h"
#include "MeshPool.h"
#include "LightResources.h"
#include "../loader/GltfLoader.h"
#include "../scene/SceneAsset.h"
#include "../scene/SceneUploadPlan.h"
#include "SceneResources.h"
#include "CSMShadowResources.h"
#include "DDGIConfig.h"
#include "rt/intro/IntroHybridPipeline.h"
#include "TransientAllocator.h"
#include "UploadUtils.h"
#include "RenderTypes.h"
#include "FrameScheduler.h"
#include "UploadManager.h"
#include "../rhi/RHIDevice.h"
#include "../rhi/RHIFactory.h"
#include "../rhi/RHIBindlessTypes.h"
#include "../rhi/RHIPipeline.h"
#include "../rhi/RHISwapchain.h"
#include "../rhi/RHISurface.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace demo
{
	struct FeatureSchedule;
	class GPUDrivenSceneTransactionBridge;
	class RenderDevice
	{
	public:
		struct StaticPassTextureStates
		{
			std::array<rhi::ResourceState, 3> gbuffer{
				rhi::ResourceState::General,
				rhi::ResourceState::General,
				rhi::ResourceState::General,
			};
			rhi::ResourceState sceneColorHdr{rhi::ResourceState::General};
			rhi::ResourceState velocity{rhi::ResourceState::General};
			rhi::ResourceState csmShadow{rhi::ResourceState::General};
		};

		using FrameSlotReadyCallback = std::function<void(uint32_t)>;

		// Bindless slots 0/1 are renderer-owned defaults; glTF textures start at slot 2.
		static constexpr uint32_t kDemoMaterialSlotCount = 2;

		explicit RenderDevice(rhi::BackendType backend = rhi::defaultBackend())
			: m_backend(backend)
		{
		}
		explicit RenderDevice(std::unique_ptr<rhi::Device> sceneTransactionDevice)
			: m_backend(sceneTransactionDevice != nullptr
				? sceneTransactionDevice->getBackendInfo().type
				: rhi::defaultBackend())
		{
			m_device.device = std::move(sceneTransactionDevice);
		}

		void init(void* window, rhi::Surface& surface, bool vSync);
		[[nodiscard]] std::unique_ptr<rhi::Surface> createSurface() const;
		void shutdown(rhi::Surface& surface);
		void setVSync(bool enabled);
		[[nodiscard]] bool getVSync() const { return m_swapchainDependent.vSync; }
		void setFullscreen(bool enabled, void* platformHandle = nullptr);
		[[nodiscard]] const char* getSwapchainPresentModeName() const;
		void resize(rhi::Extent2D size);
		void beginUiFrame();
		// Invokes onFrameSlotReady synchronously after prepareFrameResources has waited/
		// begun the authoritative slot and before beginCommandRecording()/drawFrame().
		[[nodiscard]] bool renderWithPassExecutor(
			const RenderParams& params,
			PassExecutor& passExecutor,
			const FrameSlotReadyCallback& onFrameSlotReady = {});

		// Pass execution helpers (wrappers for per-pass commands)
		void executeImGuiPass(rhi::CommandBuffer& cmdBuffer, const RenderParams& params);
		[[nodiscard]] rhi::ResourceIndex getSceneBindlessResourceIndex() const { return kSceneBindlessInfoIndex; }

		TextureHandle getViewportTextureHandle() const;
		ImTextureID getViewportTextureID(TextureHandle handle) const;
		ImGuiRhiRenderer::TextureID registerDebugTexture(rhi::TextureViewHandle view);
		void unregisterDebugTexture(ImGuiRhiRenderer::TextureID textureId);
		MaterialHandle getMaterialHandle(uint32_t slot) const;

		// glTF model support
		GltfUploadResult uploadGltfModel(const GltfModel& model, rhi::CommandBuffer& cmd);
		SceneUploadResult commitSceneUploadPlan(const SceneAsset& asset, const SceneUploadPlan& plan,
		                                        rhi::CommandBuffer& cmd);
		void uploadGltfModelBatch(const GltfModel& model,
		                          std::span<const uint32_t> textureIndices,
		                          std::span<const uint32_t> materialIndices,
		                          std::span<const uint32_t> meshIndices,
		                          GltfUploadResult& ioResult,
		                          rhi::CommandBuffer& cmd);
		void initializeGltfUploadResult(const GltfModel& model, GltfUploadResult& outResult) const;
		void destroyGltfResources(const GltfUploadResult& result);
		void updateMeshTransform(MeshHandle handle, const glm::mat4& transform);

#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		[[nodiscard]] rhi::BackendType sceneTransactionBackend() const noexcept { return m_backend; }
		[[nodiscard]] bool sceneTransactionDeviceInitialized() const noexcept
		{
			return m_device.device != nullptr;
		}
		[[nodiscard]] bool isMaterialHandleLive(MaterialHandle handle) const noexcept;
		[[nodiscard]] bool updateMaterialParameters(
			MaterialHandle handle,
			const editor::SceneMaterialParametersValue& parameters) noexcept;
		[[nodiscard]] bool updateMaterialTextureBinding(
			MaterialHandle handle,
			editor::SceneTextureSemantic semantic,
			TextureHandle texture) noexcept;
		[[nodiscard]] const MeshRecord* tryGetSceneTransactionMesh(
			MeshHandle handle) const noexcept;
		void waitForIdle(editor::SceneDeviceIdleReason reason);
		[[nodiscard]] const std::array<uint64_t, editor::kSceneDeviceIdleReasonCount>&
		getSceneDeviceIdleCounts() const noexcept
		{
			return m_sceneDeviceIdleCounts;
		}
#endif

		// Execute upload commands with internal command buffer management
		void executeUploadCommand(std::function<void(rhi::CommandBuffer&)> uploadFn);

		MeshPool& getMeshPool() { return m_meshPool; }
		const MeshPool& getMeshPool() const { return m_meshPool; }
		SceneResources& getSceneResources() { return m_swapchainDependent.sceneResources; }
		void bindStaticPassResources(PassExecutor& passExecutor,
		                             const StaticPassTextureStates& textureStates) const;
		void waitForIdle();
		// Render-resolution extent of the scene targets (drives scene/velocity/AO/HiZ).
		[[nodiscard]] rhi::Extent2D getSceneExtent() const { return m_swapchainDependent.sceneResources.getRenderExtent(); }
		// Display-resolution extent (post/output/present).
		[[nodiscard]] rhi::Extent2D getDisplayExtent() const { return m_swapchainDependent.sceneResources.getSize(); }
		void setSceneRenderScale(float scale);
		void configureFrameGeneration(bool enabled, const rhi::Swapchain::FrameGenerationDesc& desc);

		// LightPass support
		PipelineHandle getLightPipelineHandle() const;
		PipelineHandle getGPUDrivenLightHdrPipelineHandle() const;
		PipelineHandle getGPUDrivenSkyboxPipelineHandle() const;
		PipelineHandle getBloomPrefilterPipelineHandle() const;
		PipelineHandle getBloomDownsamplePipelineHandle() const;
		PipelineHandle getFinalColorPipelineHandle() const;
		PipelineHandle getVelocityPipelineHandle() const;
		PipelineHandle getTAAResolvePipelineHandle() const;
		PipelineHandle getDepthPrepassOpaquePipelineHandle() const;
		PipelineHandle getDepthPrepassAlphaTestPipelineHandle() const;
		PipelineHandle getDepthPrepassOpaqueMDIPipelineHandle() const;
		PipelineHandle getDepthPrepassAlphaTestMDIPipelineHandle() const;
		PipelineHandle getGBufferOpaquePipelineHandle() const;
		PipelineHandle getGBufferAlphaTestPipelineHandle() const;
		PipelineHandle getGBufferOpaqueMDIPipelineHandle() const;
		PipelineHandle getGBufferAlphaTestMDIPipelineHandle() const;
		PipelineHandle getForwardPipelineHandle() const;
		PipelineHandle getForwardMDIPipelineHandle() const;
		PipelineHandle getShadowPipelineHandle() const;
		PipelineHandle getDebugPipelineHandle() const;
		PipelineHandle getGPUCullingDebugPipelineHandle() const;
		PipelineHandle getGPUCullingPipelineHandle() const;
		PipelineHandle getCSMShadowOpaquePipelineHandle() const;
		PipelineHandle getCSMShadowPipelineHandle() const; // CSM shadow depth pipeline
		PipelineHandle getShadowCullingPipelineHandle() const;
		void updateGPUCullingDepthPyramidArgumentTable(uint32_t frameIndex,
		                                               const rhi::TextureViewHandle* mipViews,
		                                               uint32_t mipCount);

		[[nodiscard]] rhi::ArgumentTableHandle getGPUCullingArgumentTable(uint32_t frameIndex) const
		{
			return frameIndex < m_device.gpuCullingArgumentTables.size()
				       ? m_device.gpuCullingArgumentTables[frameIndex]
				       : rhi::ArgumentTableHandle{};
		}

		[[nodiscard]] rhi::ArgumentTableHandle getShadowCullingArgumentTable(uint32_t frameIndex) const
		{
			return frameIndex < m_device.shadowCullingArgumentTables.size()
				       ? m_device.shadowCullingArgumentTables[frameIndex]
				       : rhi::ArgumentTableHandle{};
		}
		[[nodiscard]] uint32_t getShadowCullingMeshCapacity(uint32_t frameIndex) const;
		[[nodiscard]] uint32_t getGPUCullingObjectCount(uint32_t frameIndex) const;
		// RHI handle variants of the per-frame culling buffers (Option B). Consumed by
		// RenderEncoder-based geometry passes; previous-frame variants index the same
		// stable handle ring at (frameIndex + frameCount - 1) % frameCount.
		[[nodiscard]] rhi::BufferHandle getGPUCullingIndirectBufferRHIHandle(uint32_t frameIndex) const;
		[[nodiscard]] rhi::BufferHandle getGPUCullingDrawCountBufferRHIHandle(uint32_t frameIndex) const;
		[[nodiscard]] rhi::BufferHandle getGPUCullingStatsBufferRHIHandle(uint32_t frameIndex) const;
		[[nodiscard]] rhi::BufferHandle getGPUCullingResultBufferRHIHandle(uint32_t frameIndex) const;
		[[nodiscard]] rhi::BufferHandle getGPUCullingStatsStagingHandle(uint32_t frameIndex) const;
		[[nodiscard]] rhi::BufferHandle getGPUCullingDrawCountStagingHandle(uint32_t frameIndex) const;
		[[nodiscard]] rhi::BufferHandle getGPUCullingResultStagingHandle(uint32_t frameIndex) const;
		[[nodiscard]] uint32_t getGPUCullingResultCount(uint32_t frameIndex) const;
		[[nodiscard]] rhi::BufferHandle getPreviousGPUCullingIndirectBufferRHIHandle(uint32_t currentFrameIndex) const;
		[[nodiscard]] rhi::BufferHandle getPreviousGPUCullingDrawCountBufferRHIHandle(uint32_t currentFrameIndex) const;
		[[nodiscard]] rhi::BufferHandle getGPUDrivenPersistentIndirectStreamBufferRHIHandle(uint32_t frameIndex) const;
		[[nodiscard]] rhi::BufferHandle getPreviousGPUDrivenPersistentIndirectStreamBufferRHIHandle(
			uint32_t currentFrameIndex) const;
		[[nodiscard]] rhi::BufferHandle getShadowCullingIndirectBufferRHIHandle(uint32_t frameIndex) const;
		[[nodiscard]] uint32_t getPreviousGPUCullingObjectCount(uint32_t currentFrameIndex,
		                                                        const SceneUploadResult* gltfModel) const;

		[[nodiscard]] uint32_t getGPUCullingIndirectCommandStride() const
		{
			const uint32_t drawArgumentSize =
				static_cast<uint32_t>(sizeof(shaderio::GPUCullIndirectCommand));
			return m_backend == rhi::BackendType::d3d12
				       ? drawArgumentSize + static_cast<uint32_t>(sizeof(uint32_t))
				       : drawArgumentSize;
		}

		[[nodiscard]] uint32_t getCurrentFrameIndexHint() const;
		[[nodiscard]] const shaderio::GPUCullStats& getLastGPUCullingStats() const { return m_lastGPUCullingStats; }

		[[nodiscard]] const shaderio::GPUCullDrawCounts& getLastGPUCullingDrawCounts() const
		{
			return m_lastGPUCullingDrawCounts;
		}

		[[nodiscard]] bool isGPUCullingStatsValid() const { return m_statsValid; }
		[[nodiscard]] uint32_t getGPUCullingStatsReadFailureCount() const { return m_statsReadFailures; }

		// --dump-frame. requestOutputTextureDump records the path; flushPendingOutputTextureDump
		// copies the final-color output through the upload manager's own submission, waits for
		// the queue to drain, and writes an 8-bit PNG. Used to give rendering changes a pixel
		// baseline: the contract tests only see code shape, not what the frame looks like.
		void requestOutputTextureDump(const char* path);
		bool flushPendingOutputTextureDump();

		// Linear-HDR frame dump (feature 001-hybrid-rt-gi). Writes the linear scene colour, i.e. the
		// image *before* the display transform, as a PFM. Comparing two renders in linear light is
		// the only way to evaluate lighting without a tone curve in the way: doing it in display
		// space produced three separate retracted verdicts on this feature.
		void requestOutputTextureHdrDump(const char* path);
		bool flushPendingOutputTextureHdrDump();

		[[nodiscard]] const std::vector<GPUCullOverlayObject>& getLastGPUCullingOverlayObjects() const
		{
			return m_lastGPUCullingOverlayObjects;
		}

		[[nodiscard]] RuntimeProfileSnapshot getRuntimeProfileSnapshot() const;
		[[nodiscard]] rhi::RHIHotPathCounters getRhiHotPathCounters() const noexcept
		{
			return m_device.device != nullptr
				       ? m_device.device->getHotPathCounters()
				       : rhi::RHIHotPathCounters{};
		}
		void resetRhiHotPathCounters() noexcept
		{
			if (m_device.device != nullptr)
			{
				m_device.device->resetHotPathCounters();
			}
		}

		// DDGI (Wave D1-2): master config access for the DDGI / Global SDF passes.
		// enabled defaults to false so default rendering behavior is unchanged.
		[[nodiscard]] const DDGIConfig& getDDGIConfig() const { return m_ddgiConfig; }
		[[nodiscard]] DDGIConfig& getDDGIConfig() { return m_ddgiConfig; }

		CSMShadowResources& getCSMShadowResources() { return m_csmShadowResources; }
		// Per-cascade depth render-target view as an RHI handle (created via the texture-view
		// registry in init). Replaces the previous per-layer image-view resources.
		[[nodiscard]] rhi::TextureViewHandle getCSMCascadeViewHandle(uint32_t cascadeIndex) const
		{
			return cascadeIndex < m_csmCascadeViewHandles.size()
				       ? m_csmCascadeViewHandles[cascadeIndex]
				       : rhi::TextureViewHandle{};
		}

		const shaderio::CameraUniforms& getShadowCameraUniforms() const { return m_frameLightingState.shadowCamera; }
		const shaderio::LightParams& getLightPassParams() const { return m_frameLightingState.lightParams; }
		[[nodiscard]] shaderio::ShadowCullPushConstants buildShadowCullPushConstants(
			uint32_t cascadeIndex, uint32_t objectCount) const;
		const std::vector<shaderio::DebugLineVertex>& getDebugLineVertices() const { return m_debugDrawList.vertices; }
		uint32_t getFrameResourceCount() const; // Number of per-frame resource slots
		[[nodiscard]] rhi::ArgumentTableHandle getGraphicsMaterialArgumentTable() const;
		[[nodiscard]] bool getIBLEnvironmentLoaded() const;
		[[nodiscard]] bool getIBLUsingFallback() const;
		[[nodiscard]] rhi::TextureFormat getIBLEnvironmentFormat() const;
		[[nodiscard]] rhi::Extent2D getIBLEnvironmentExtent() const;
		[[nodiscard]] uint32_t getIBLEnvironmentMipCount() const;
		[[nodiscard]] uint64_t getIBLEnvironmentEstimatedBytes() const;
		[[nodiscard]] const std::string& getIBLEnvironmentPath() const;
		[[nodiscard]] const std::string& getIBLEnvironmentStatus() const;
		void updateLightCoarseCullingResources(uint32_t frameIndex,
		                                       const shaderio::LightCoarseCullingUniforms& uniforms);
		[[nodiscard]] rhi::GpuPtr getGPUCullingObjectBufferAddress(uint32_t frameIndex) const;
		[[nodiscard]] rhi::GpuPtr getGPUCullingResultBufferAddress(uint32_t frameIndex) const;

		// Per-frame argument table accessors for dynamic uniform buffers.
		rhi::ArgumentTableHandle getCameraArgumentTable(uint32_t frameIndex) const;
		rhi::ArgumentTableHandle getDrawArgumentTable(uint32_t frameIndex) const;
		rhi::ArgumentTableHandle getMDIDrawArgumentTable(uint32_t frameIndex) const;
		rhi::ArgumentTableHandle getGBufferMDIDrawArgumentTable(uint32_t frameIndex) const;
		// Per-draw uniform buffer (indexed by draw/instance id) used by RTGI hit shading.
		rhi::BufferHandle getGBufferMdiDrawDataBufferRHIHandle(uint32_t frameIndex) const;
		rhi::ArgumentTableHandle getDepthMDIDrawArgumentTable(uint32_t frameIndex) const;
		rhi::ArgumentTableHandle getCSMShadowMDIDrawArgumentTable(uint32_t frameIndex, uint32_t cascadeIndex) const;
		void ensureGPUDrivenPersistentIndirectStream(uint32_t frameIndex, uint32_t requiredDrawCount);
		void uploadMDIDrawData(uint32_t frameIndex, std::span<const shaderio::DrawUniforms> drawData);
		void uploadMDIDrawDataRange(uint32_t frameIndex, uint32_t firstDrawIndex,
		                            std::span<const shaderio::DrawUniforms> drawData);
		void uploadGBufferMDIDrawData(uint32_t frameIndex, std::span<const shaderio::DrawUniforms> drawData);
		void uploadGBufferMDIDrawDataRange(uint32_t frameIndex, uint32_t firstDrawIndex,
		                                   std::span<const shaderio::DrawUniforms> drawData);
		void uploadDepthMDIDrawData(uint32_t frameIndex, std::span<const shaderio::DrawUniforms> drawData);
		void uploadDepthMDIDrawDataRange(uint32_t frameIndex, uint32_t firstDrawIndex,
		                                 std::span<const shaderio::DrawUniforms> drawData);

		// Argument table creation.
		rhi::ArgumentLayoutHandle createArgumentLayout(const ArgumentLayoutDesc& desc);
		void destroyArgumentTable(rhi::ArgumentTableHandle handle);
		rhi::ArgumentTableHandle createPersistentArgumentTable(rhi::ArgumentLayoutHandle layout, const char* debugName);
		void updateArgumentTable(rhi::ArgumentTableHandle handle,
		                         const rhi::ArgumentWrite* writes,
		                         uint32_t writeCount) const;


		// --- Texture views as RHI handles (the only thing business/pass code should hold) ---
		// Texture views are exposed to renderer/pass code only as RHI handles.
		rhi::TextureViewHandle createTextureView(const rhi::TextureViewCreateDesc& desc);
		void destroyTextureView(rhi::TextureViewHandle handle);

		// Frame-lifetime argument table. Allocates a fresh
		// descriptor set from the given layout, writes it, and returns a handle valid only
		// for the current frame Ã¢â‚¬â€ it is destroyed automatically when this frame index is
		// recorded again (after its fence). Callers must NOT cache the handle across frames.
		rhi::ArgumentTableHandle createTemporaryArgumentTable(rhi::ArgumentLayoutHandle layout,
		                                                      const rhi::ArgumentWrite* writes,
		                                                      uint32_t writeCount,
		                                                      ArgumentSlot slot,
		                                                      const char* debugName);

		// Get material baseColorFactor and texture info for glTF rendering
		glm::vec4 getMaterialBaseColorFactor(MaterialHandle handle) const;
		int32_t getMaterialBaseColorTextureIndex(MaterialHandle materialHandle,
		                                         const SceneUploadResult* gltfModel) const;

		// Material texture indices struct for GBuffer rendering
		struct MaterialTextureIndices
		{
			int32_t baseColor = -1;
			int32_t normal = -1;
			int32_t metallicRoughness = -1;
			int32_t occlusion = -1;
			int32_t emissive = -1;
			float metallicFactor = 1.0f;
			float roughnessFactor = 1.0f;
			float normalScale = 1.0f;
			float occlusionStrength = 1.0f;
			glm::vec3 emissiveFactor{0.0f};
			int32_t alphaMode = 0; // 0=OPAQUE, 1=MASK, 2=BLEND
			float alphaCutoff = 0.5f;
		};

		MaterialTextureIndices getMaterialTextureIndices(MaterialHandle materialHandle,
		                                                 const SceneUploadResult* gltfModel) const;

		// RHI accessors (replacing native accessors)
		rhi::TextureViewHandle getCurrentSwapchainView() const;
		rhi::TextureViewHandle getGBufferView(uint32_t index) const;
		rhi::TextureViewHandle getDepthView() const;
		rhi::ArgumentTableHandle getGlobalBindlessGroup() const;
		// Wave 8: current frame's transient allocator buffer as an RHI handle (for ArgumentWrites).
		[[nodiscard]] rhi::BufferHandle getCurrentTransientBufferHandle() const;
		[[nodiscard]] rhi::BufferHandle getTransientBufferHandle(uint32_t frameIndex) const;

		void updateBindlessTexture(uint32_t index, TextureHandle textureHandle);
		void invalidateBindlessTexture(uint32_t index);
		// Get the base index for glTF textures in the bindless array
		static constexpr uint32_t getGltfTextureBaseIndex() { return kDemoMaterialSlotCount; }

		rhi::Extent2D getSwapchainExtent() const
		{
			return {m_swapchainDependent.windowSize.width, m_swapchainDependent.windowSize.height};
		}

		uint32_t getSwapchainImageCount() const { return m_swapchainDependent.swapchain->getRequestedImageCount(); }
		rhi::TextureHandle getCurrentSwapchainTextureHandle() const;
		rhi::TextureViewHandle getOrRegisterSwapchainViewHandle(uint32_t idx) const;
		rhi::TextureFormat getSceneDepthFormat() const { return m_swapchainDependent.sceneResources.getDepthFormat(); }
		rhi::TextureHandle getSceneDepthImage() const { return m_swapchainDependent.sceneResources.getDepthImage(); }

		rhi::TextureViewHandle getSceneDepthImageView() const
		{
			return m_swapchainDependent.sceneResources.getDepthImageView();
		}

		rhi::TextureHandle getSceneGBufferImage(uint32_t index) const
		{
			return m_swapchainDependent.sceneResources.getColorImage(index);
		}

		rhi::TextureViewHandle getSceneGBufferImageView(uint32_t index) const
		{
			return m_swapchainDependent.sceneResources.getGBufferImageView(index);
		}

		rhi::TextureHandle getOutputTextureImage() const
		{
			return m_swapchainDependent.sceneResources.getOutputTextureImage();
		}

		rhi::TextureViewHandle getOutputTextureView() const;

		rhi::TextureFormat getOutputTextureFormat() const
		{
			return m_swapchainDependent.sceneResources.getOutputTextureFormat();
		}

		uint64_t getOutputTextureEstimatedBytes() const
		{
			return m_swapchainDependent.sceneResources.getOutputTextureEstimatedBytes();
		}

		rhi::TextureHandle getSceneColorHdrImage() const
		{
			return m_swapchainDependent.sceneResources.getSceneColorHdrImage();
		}

		rhi::TextureViewHandle getSceneColorHdrView() const
		{
			return m_swapchainDependent.sceneResources.getSceneColorHdrView();
		}

		rhi::TextureFormat getSceneColorHdrFormat() const
		{
			return m_swapchainDependent.sceneResources.getSceneColorHdrFormat();
		}

		uint64_t getSceneColorHdrEstimatedBytes() const
		{
			return m_swapchainDependent.sceneResources.getSceneColorHdrEstimatedBytes();
		}

		rhi::TextureHandle getBloomHalfImage() const { return m_swapchainDependent.sceneResources.getBloomHalfImage(); }

		rhi::TextureViewHandle getBloomHalfView() const
		{
			return m_swapchainDependent.sceneResources.getBloomHalfView();
		}

		rhi::Extent2D getBloomHalfExtent() const { return m_swapchainDependent.sceneResources.getBloomHalfExtent(); }

		rhi::TextureHandle getBloomQuarterImage() const
		{
			return m_swapchainDependent.sceneResources.getBloomQuarterImage();
		}

		rhi::TextureViewHandle getBloomQuarterView() const
		{
			return m_swapchainDependent.sceneResources.getBloomQuarterView();
		}

		rhi::Extent2D getBloomQuarterExtent() const
		{
			return m_swapchainDependent.sceneResources.getBloomQuarterExtent();
		}

		rhi::TextureHandle getBloomEighthImage() const
		{
			return m_swapchainDependent.sceneResources.getBloomEighthImage();
		}

		rhi::TextureViewHandle getBloomEighthView() const
		{
			return m_swapchainDependent.sceneResources.getBloomEighthView();
		}

		rhi::Extent2D getBloomEighthExtent() const
		{
			return m_swapchainDependent.sceneResources.getBloomEighthExtent();
		}

		rhi::TextureHandle getBloomSixteenthImage() const
		{
			return m_swapchainDependent.sceneResources.getBloomSixteenthImage();
		}

		rhi::TextureViewHandle getBloomSixteenthView() const
		{
			return m_swapchainDependent.sceneResources.getBloomSixteenthView();
		}

		rhi::Extent2D getBloomSixteenthExtent() const
		{
			return m_swapchainDependent.sceneResources.getBloomSixteenthExtent();
		}

		rhi::TextureHandle getBloomThirtySecondImage() const
		{
			return m_swapchainDependent.sceneResources.getBloomThirtySecondImage();
		}

		rhi::TextureViewHandle getBloomThirtySecondView() const
		{
			return m_swapchainDependent.sceneResources.getBloomThirtySecondView();
		}

		rhi::Extent2D getBloomThirtySecondExtent() const
		{
			return m_swapchainDependent.sceneResources.getBloomThirtySecondExtent();
		}

		rhi::TextureHandle getBloomUpsampleSixteenthImage() const
		{
			return m_swapchainDependent.sceneResources.getBloomUpsampleSixteenthImage();
		}

		rhi::TextureViewHandle getBloomUpsampleSixteenthView() const
		{
			return m_swapchainDependent.sceneResources.getBloomUpsampleSixteenthView();
		}

		rhi::Extent2D getBloomUpsampleSixteenthExtent() const
		{
			return m_swapchainDependent.sceneResources.getBloomUpsampleSixteenthExtent();
		}

		rhi::TextureHandle getBloomUpsampleEighthImage() const
		{
			return m_swapchainDependent.sceneResources.getBloomUpsampleEighthImage();
		}

		rhi::TextureViewHandle getBloomUpsampleEighthView() const
		{
			return m_swapchainDependent.sceneResources.getBloomUpsampleEighthView();
		}

		rhi::Extent2D getBloomUpsampleEighthExtent() const
		{
			return m_swapchainDependent.sceneResources.getBloomUpsampleEighthExtent();
		}

		rhi::TextureHandle getBloomUpsampleQuarterImage() const
		{
			return m_swapchainDependent.sceneResources.getBloomUpsampleQuarterImage();
		}

		rhi::TextureViewHandle getBloomUpsampleQuarterView() const
		{
			return m_swapchainDependent.sceneResources.getBloomUpsampleQuarterView();
		}

		rhi::Extent2D getBloomUpsampleQuarterExtent() const
		{
			return m_swapchainDependent.sceneResources.getBloomUpsampleQuarterExtent();
		}

		rhi::TextureHandle getBloomOutputImage() const
		{
			return m_swapchainDependent.sceneResources.getBloomOutputImage();
		}

		rhi::TextureViewHandle getBloomOutputView() const
		{
			return m_swapchainDependent.sceneResources.getBloomOutputView();
		}

		rhi::Extent2D getBloomOutputExtent() const
		{
			return m_swapchainDependent.sceneResources.getBloomOutputExtent();
		}

		rhi::TextureHandle getColorGradingLutImage() const
		{
			return m_swapchainDependent.sceneResources.getColorGradingLutImage();
		}

		rhi::TextureViewHandle getColorGradingLutView() const
		{
			return m_swapchainDependent.sceneResources.getColorGradingLutView();
		}

		rhi::Extent2D getColorGradingLutExtent() const
		{
			return m_swapchainDependent.sceneResources.getColorGradingLutExtent();
		}

		uint64_t getBloomEstimatedBytes() const { return m_swapchainDependent.sceneResources.getBloomEstimatedBytes(); }
		rhi::TextureHandle getVelocityImage() const { return m_swapchainDependent.sceneResources.getVelocityImage(); }
		rhi::TextureViewHandle getVelocityView() const { return m_swapchainDependent.sceneResources.getVelocityView(); }
		rhi::TextureFormat getVelocityFormat() const { return m_swapchainDependent.sceneResources.getVelocityFormat(); }

		uint64_t getVelocityEstimatedBytes() const
		{
			return m_swapchainDependent.sceneResources.getVelocityEstimatedBytes();
		}

		rhi::TextureHandle getSceneColorHistoryImage(uint32_t index) const
		{
			return m_swapchainDependent.sceneResources.getSceneColorHistoryImage(index);
		}

		rhi::TextureViewHandle getSceneColorHistoryView(uint32_t index) const
		{
			return m_swapchainDependent.sceneResources.getSceneColorHistoryView(index);
		}

		uint64_t getSceneColorHistoryEstimatedBytes() const
		{
			return m_swapchainDependent.sceneResources.getSceneColorHistoryEstimatedBytes();
		}

		rhi::TextureViewHandle getShadowMapView() const;
		shaderio::ShadowUniforms* getShadowUniformsData();
		[[nodiscard]] rhi::Device& getRHIDevice() const { return *m_device.device; }
		[[nodiscard]] bool hasRHIDevice() const { return m_device.device != nullptr; }
		// Monotonic per-render() frame serial. Same value the PassContext exposes as frameNumber.
		[[nodiscard]] uint64_t getFrameNumber() const { return m_perFrame.frameCounter; }
		// The animated demo point lights (formerly only used by LightCoarseCulling). The RT direct
		// path needs real local lights to exercise RIS/ReSTIR; see GPUDrivenRenderer's light list.
		[[nodiscard]] const std::vector<shaderio::LightData>& getTestPointLights() const noexcept
		{
			return m_testPointLights;
		}
		// Number of in-flight frames the scheduler rings through. Readback code uses it to decide
		// how many frames must pass before a host-visible slot is guaranteed complete.
		[[nodiscard]] uint32_t getFrameRingDepth() const
		{
			return m_perFrame.frameScheduler.frameCount();
		}

	private:
		friend class GPUDrivenSceneTransactionBridge;
		friend class GPUDrivenRenderer;
		// Hybrid RT schedule for the frame being recorded (feature 001-hybrid-rt-gi, T022). Owned by
		// GPUDrivenRenderer for the duration of one render() call; RenderDevice only forwards the
		// pointer into PassContext so passes stop asking the renderer whether their effect is active.
		const FeatureSchedule* m_rtSchedule{nullptr};
		const IntroFrameSchedule* m_introSchedule{nullptr};
		// Created during RenderDevice::init() after feature negotiation.
		// Destroyed during RenderDevice::shutdown() after the backend device is idle.
		// Rebuild trigger: none while device is alive; recreated only on full renderer/device re-init.
		struct DeviceLifetimeResources
		{
			std::unique_ptr<rhi::Device> device;
			std::vector<rhi::BufferHandle> rhiStagingBuffers;
			upload::StaticBufferUploadPolicy staticBufferUploadPolicy{};
			// Shared samplers created through the RHI (rhi::Device::createSampler), held as handles.
			// sceneLinear feeds SceneResources; gbufferLinear feeds the GBuffer descriptor set.
			rhi::SamplerHandle sceneLinearSamplerHandle{};
			rhi::SamplerHandle gbufferLinearSamplerHandle{};

			rhi::BufferHandle vertexBuffer;
			rhi::BufferHandle pointsBuffer;
			// descriptorPool removed (D-05): ArgumentTable backend lazy-pool now handles all
			// descriptor set allocation; renderer main path no longer holds backend descriptor pool.
			// ImGui descriptors are owned by the backend-neutral ImGui RHI renderer.
			rhi::TextureFormat iblEnvironmentFormat{rhi::TextureFormat::undefined};
			rhi::Extent2D iblEnvironmentExtent{};
			uint32_t iblEnvironmentMipCount{0};
			uint64_t iblEnvironmentEstimatedBytes{0};
			bool iblEnvironmentLoaded{false};
			bool iblUsingFallback{true};
			std::string iblEnvironmentPath;
			std::string iblEnvironmentStatus{"Not initialized"};
			std::vector<rhi::ArgumentTableHandle> gpuCullingArgumentTables;
			std::vector<rhi::ArgumentTableHandle> shadowCullingArgumentTables;
			std::array<rhi::ArgumentLayoutHandle, 2> rasterArgumentLayouts{};
			std::array<rhi::ArgumentLayoutHandle, 3> gbufferArgumentLayouts{};
			std::array<rhi::ArgumentLayoutHandle, 3> mdiArgumentLayouts{};
			std::array<rhi::ArgumentLayoutHandle, 3> csmShadowMdiArgumentLayouts{};
			std::array<rhi::ArgumentLayoutHandle, 2> debugArgumentLayouts{};
			std::array<rhi::ArgumentLayoutHandle, 2> fullscreenArgumentLayouts{};

			struct PrebuiltPipelineVariants
			{
				PipelineHandle graphicsTextured{};
				PipelineHandle graphicsNonTextured{};
				PipelineHandle compute{};
			} prebuiltPipelines;
		};

		// Created during init(), reinitialized whenever swapchain indicates rebuild, and destroyed before device teardown.
		// Rebuild trigger: WSI/surface resize, suboptimal/out-of-date acquire or explicit requestSwapchainRebuild().
		struct SwapchainDependentResources
		{
			std::unique_ptr<rhi::Swapchain> swapchain;
			SceneResources sceneResources;
			rhi::Extent2D windowSize{1920, 1080};
			rhi::Extent2D viewportSize{1920, 1080};
			rhi::TextureFormat swapchainImageFormat{rhi::TextureFormat::bgra8Unorm};
			uint32_t currentImageIndex{0};
			bool hasAcquiredImage{false};
			rhi::SubmitWaitPoint acquireWaitPoint{};
			rhi::SubmitSignalPoint renderCompleteSignal{};
			std::vector<rhi::ResourceState> imageStates; // Track per-image layout state
			bool vSync{true};
		};

		// Created after swapchain frame-count is known.
		// Reset/reuse trigger: every frame-ring iteration waits timeline then resets that slot's command pool.
		// Recreated only if frame-count policy changes (future task) or full renderer re-init.
		struct PerFrameResources
		{
			FrameScheduler frameScheduler;
			UploadManager uploadManager;
			rhi::CommandBuffer* activeCommandBuffer{nullptr};

			struct FrameUserData
			{
				TransientAllocator transientAllocator{};
				rhi::ArgumentTableHandle sceneArgumentTable{};
				rhi::ArgumentTableHandle cameraArgumentTable{};
				rhi::ArgumentTableHandle drawArgumentTable{};
				rhi::ArgumentTableHandle mdiDrawArgumentTable{};
				rhi::ArgumentTableHandle gbufferMdiDrawArgumentTable{};
				rhi::ArgumentTableHandle depthMdiDrawArgumentTable{};
				std::array<rhi::ArgumentTableHandle, shaderio::LCascadeCount> csmShadowMdiDrawArgumentTables{};
				rhi::BufferHandle lightingBuffer{};
				rhi::BufferHandle lightCullingBuffer{};
				rhi::BufferHandle gpuCullingObjectBuffer{};
				rhi::BufferHandle gpuCullingIndirectBuffer{};
				rhi::BufferHandle gpuCullingDrawCountBuffer{};
				rhi::BufferHandle gpuCullingStatsBuffer{};
				rhi::BufferHandle gpuCullingUniformBuffer{};
				rhi::BufferHandle gpuCullingResultBuffer{};
				// gpuToCpu staging copies written by GPUDrivenCullingPass after culling. Readback reads these,
				// never the device-local buffers above, and only once the owning submission is complete.
				rhi::BufferHandle gpuCullingStatsStaging{};
				rhi::BufferHandle gpuCullingDrawCountStaging{};
				rhi::BufferHandle gpuCullingResultStaging{};
				rhi::GpuPtr externalGPUCullingObjectBufferAddress{};
				bool useExternalGPUCullingObjectBuffer{false};
				bool useExternalGPUCullingMeshletData{false};
				const SceneUploadResult* gpuCullingSourceModel{nullptr};
				uint32_t gpuCullingObjectCount{0};
				uint32_t gpuCullingMeshCapacity{0};
				std::vector<uint32_t> gpuCullingResults;
				std::vector<shaderio::GPUCullObject> gpuCullingScratchObjects;
				rhi::BufferHandle shadowCullingObjectBuffer{};
				rhi::BufferHandle shadowCullingIndirectBuffer{};
				rhi::BufferHandle shadowCullingDrawDataBuffer{};
				rhi::BufferHandle mdiDrawDataBuffer{};
				rhi::BufferHandle gbufferMdiDrawDataBuffer{};
				rhi::BufferHandle depthMdiDrawDataBuffer{};
				rhi::BufferHandle gpuDrivenPersistentIndirectStreamBuffer{};
				// Stable RHI handles mirroring the per-frame native buffers above (Option B:
				// allocated once, rebound to the native buffer on each realloc). Consumed by
				// RenderEncoder-based passes via getXxxBufferRHIHandle().
				rhi::BufferHandle gpuCullingIndirectBufferRHI{};
				rhi::BufferHandle gpuCullingDrawCountBufferRHI{};
				// Wave 9 (gpuCulling step 2): stable RHI handles mirroring the remaining native
				// culling buffers (binding 0/2/3/6 owned here, 7/8 the external variants). Rebound
				// on realloc / per-frame external swap; consumed by step 3's updateArgumentTable.
				rhi::BufferHandle gpuCullingObjectBufferRHI{};
				rhi::BufferHandle gpuCullingStatsBufferRHI{};
				rhi::BufferHandle gpuCullingResultBufferRHI{};
				rhi::BufferHandle gpuCullingUniformBufferRHI{};
				rhi::BufferHandle externalGPUCullingObjectBufferRHI{};
				rhi::BufferHandle externalGPUCullingMeshletBufferRHI{};
				rhi::BufferHandle externalGPUCullingSceneObjectBufferRHI{};
				rhi::BufferHandle shadowCullingObjectBufferRHI{};
				rhi::BufferHandle shadowCullingIndirectBufferRHI{};
				rhi::BufferHandle gpuDrivenPersistentIndirectStreamBufferRHI{};
				// Wave 8: stable RHI handles mirroring the per-frame UBO/SSBO buffers consumed by
				// camera/draw/scene/mdi bind groups (Option B rebind on realloc). The transient
				// allocator buffer is registered once and remains stable after init.
				rhi::BufferHandle transientBufferRHI{};
				rhi::BufferHandle lightingBufferRHI{};
				rhi::BufferHandle lightCullingBufferRHI{};
				rhi::BufferHandle mdiDrawDataBufferRHI{};
				rhi::BufferHandle gbufferMdiDrawDataBufferRHI{};
				rhi::BufferHandle depthMdiDrawDataBufferRHI{};
				rhi::BufferHandle shadowCullingDrawDataBufferRHI{};
				uint32_t shadowCullingMeshCapacity{0};
				uint32_t mdiDrawCapacity{0};
				uint32_t gbufferMdiDrawCapacity{0};
				uint32_t depthMdiDrawCapacity{0};
				uint32_t gpuDrivenPersistentIndirectStreamCapacity{0};
				std::vector<shaderio::ShadowCullObject> shadowCullingScratchObjects;
				std::vector<shaderio::DrawUniforms> shadowCullingScratchDrawData;
				// Argument tables created via createTemporaryArgumentTable during this frame index's
				// recording. Recycled (destroyed) the next time this frame index comes around,
				// after its fence has been waited on, so the descriptor sets are safely idle.
				std::vector<rhi::ArgumentTableHandle> transientArgumentTables;
			};

			std::vector<FrameUserData> frameUserData;
			uint64_t frameCounter{1};
		};

		// Pass-scoped scratch and pass-owned descriptors will move here in later tasks.
		// Lifetime trigger: reset each recorded pass; no persistent renderer-owned pass data yet.
		struct PerPassResources
		{
			DrawStream drawStream;
		};


		// glTF support
		MeshPool m_meshPool;

		// Light pipeline
		PipelineHandle m_lightPipeline{};
		PipelineHandle m_gpuDrivenLightHdrPipeline{};
		PipelineHandle m_gpuDrivenSkyboxPipeline{};
		PipelineHandle m_bloomPrefilterPipeline{};
		PipelineHandle m_bloomDownsamplePipeline{};
		PipelineHandle m_finalColorPipeline{};
		PipelineHandle m_velocityPipeline{};
		PipelineHandle m_taaResolvePipeline{};
		PipelineHandle m_depthPrepassOpaquePipeline{};
		PipelineHandle m_depthPrepassAlphaTestPipeline{};
		PipelineHandle m_depthPrepassOpaqueMDIPipeline{};
		PipelineHandle m_depthPrepassAlphaTestMDIPipeline{};
		PipelineHandle m_gpuCullingPipeline{};
		PipelineHandle m_shadowCullingPipeline{};
		PipelineHandle m_gbufferOpaquePipeline{}; // GBuffer Opaque variant
		PipelineHandle m_gbufferAlphaTestPipeline{}; // GBuffer AlphaTest variant
		PipelineHandle m_gbufferOpaqueMDIPipeline{};
		PipelineHandle m_gbufferAlphaTestMDIPipeline{};
		PipelineHandle m_shadowPipeline{}; // Directional shadow depth pass
		PipelineHandle m_csmShadowOpaquePipeline{}; // CSM opaque MDI depth pass
		PipelineHandle m_csmShadowPipeline{}; // CSM cascade MDI depth pass
		CSMShadowResources m_csmShadowResources{}; // CSM cascade texture and uniform buffer
		std::array<rhi::TextureViewHandle, shaderio::LCascadeCount> m_csmCascadeViewHandles{};
		// per-cascade render-target views
		rhi::TextureViewHandle m_csmCascadeArrayViewHandle{}; // full-array sampling view
		PipelineHandle m_forwardPipeline{}; // Forward pass for transparent
		PipelineHandle m_forwardMDIPipeline{}; // Forward MDI pass for transparent
		PipelineHandle m_debugPipeline{}; // Debug line overlay pass
		PipelineHandle m_gpuCullingDebugPipeline{}; // Current-frame GPU culling visualization

		// DDGI (Wave D0-1): config skeleton; enabled=false keeps default rendering unchanged
		// until later waves wire the DDGI passes in.
		DDGIConfig m_ddgiConfig{};

		// GBuffer uniform buffer bind groups (per-frame)

		// Draw-call-scoped transient CPU/GPU data staging bucket.
		// Lifetime trigger: rebuilt per draw packet emission/consumption; currently no persistent owner fields.
		struct PerDrawData
		{
		};

		struct Aabb
		{
			glm::vec3 min{0.0f};
			glm::vec3 max{0.0f};
			bool valid{false};
		};

		struct FrameLightingState
		{
			shaderio::CameraUniforms shadowCamera{};
			shaderio::LightParams lightParams{};
			Aabb sceneBounds{};
			std::array<glm::vec3, 8> viewFrustumCorners{};
			std::array<glm::vec3, 8> shadowFrustumCorners{};
			glm::vec3 lightAnchor{0.0f};
			float shadowDistance{0.0f};
		};

		struct DebugDrawList
		{
			std::vector<shaderio::DebugLineVertex> vertices;

			void clear() { vertices.clear(); }
			void addLine(const glm::vec3& a, const glm::vec3& b, const glm::vec4& color);
			void addAabb(const Aabb& bounds, const glm::vec4& color);
			void addFrustum(const std::array<glm::vec3, 8>& corners, const glm::vec4& color);
			void addSphere(const glm::vec3& center, float radius, const glm::vec4& color, uint32_t segments);
			void addArrow(const glm::vec3& origin, const glm::vec3& direction, float length, const glm::vec4& color);
		};

		struct TestPointLightMotion
		{
			glm::vec3 baseT{0.5f};
			glm::vec3 phase{0.0f};
			glm::vec3 speed{1.0f};
			glm::vec3 amplitude{0.0f};
			float radiusT{1.0f};
			float intensityT{1.0f};
		};

		// Material/texture domain resources.
		// Created during init(), updated when bound material texture set changes, destroyed during shutdown.
		// Rebuild trigger: descriptor/layout recreation policy or material-set growth changes.
		struct MaterialResources
		{
			enum class TextureRuntimeKind
			{
				materialSampled,
				viewportAttachment,
				outputTexture, // OutputTexture for PBR lighting result
			};

			struct TextureHotData
			{
				TextureRuntimeKind runtimeKind{TextureRuntimeKind::materialSampled};
				uint32_t viewportAttachmentIndex{0};
				// RHI view handle used for ArgumentWrite-based material (combinedImageSampler)
				// bindless updates. For material-sampled textures this aliases the owning
				// TextureColdData::ownedTextureView (single owning view, destroyed there).
				rhi::TextureViewHandle sampledViewHandle{};
			};

			struct TextureColdData
			{
				rhi::TextureHandle ownedTexture{};
				rhi::TextureViewHandle ownedTextureView{};
				rhi::Extent2D sourceExtent{};
				uint32_t mipLevels{1};
			};

			struct TextureRecord
			{
				TextureHotData hot{};
				TextureColdData cold{};
			};

			struct MaterialRecord
			{
				// PBR Texture handles (each independent for sharing)
				TextureHandle baseColorTexture{kNullTextureHandle};
				TextureHandle metallicRoughnessTexture{kNullTextureHandle};
				TextureHandle normalTexture{kNullTextureHandle};
				TextureHandle occlusionTexture{kNullTextureHandle};
				TextureHandle emissiveTexture{kNullTextureHandle};

				// Legacy compatibility
				TextureHandle sampledTexture{};

				// PBR Factors (fallback when texture missing)
				glm::vec4 baseColorFactor{1.0f};
				float metallicFactor{1.0f};
				float roughnessFactor{1.0f};
				float normalScale{1.0f};
				float occlusionStrength{1.0f};
				glm::vec3 emissiveFactor{0.0f};

				// Alpha properties
				int32_t alphaMode = 0; // 0=OPAQUE, 1=MASK, 2=BLEND
				float alphaCutoff = 0.5f; // for MASK mode
				bool doubleSided{false};

				// Bindless descriptor slot
				rhi::ResourceIndex descriptorIndex{0};
				const char* debugName{"material"};
			};

			HandlePool<TextureHandle, TextureRecord> texturePool;
			HandlePool<MaterialHandle, MaterialRecord> materialPool;
			// Track device-created tables and their layouts for deterministic teardown.
			std::vector<rhi::ArgumentTableHandle> ownedArgumentTables;
			std::vector<rhi::ArgumentLayoutHandle> ownedArgumentLayouts;
			MaterialHandle sampleMaterials[kDemoMaterialSlotCount]{};
			TextureHandle viewportTextureHandle{};
			rhi::ArgumentTableHandle materialArgumentTable{};
			rhi::SamplerHandle materialSamplerHandle{}; // Wave 8: shared sampler for combinedImageSampler ArgumentWrite
			std::vector<rhi::ArgumentTableHandle> materialArgumentTables;
			// Per-slot view handles for the bindless material array.
			std::vector<rhi::TextureViewHandle> materialDescriptorViews;
			std::vector<uint8_t> materialDescriptorValid;
			std::vector<uint64_t> materialArgumentTableGenerations;
			uint64_t materialDescriptorGeneration{0};
			uint32_t maxTextures{10000};
		};

#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		// A complete resource generation constructed away from all legacy pools.
		// The bridge publishes one shared pointer only after the immutable renderer
		// generation has been accepted, so readers never observe partial tables.
		struct SceneTransactionResources
		{
			struct FrameUseState
			{
				rhi::QueueIdentity queue{};
				std::atomic<uint64_t> latestSubmissionValue{0u};
				std::atomic<uint32_t> recordingCount{0u};
			};

			struct MeshEntry
			{
				MeshHandle handle{};
				MeshRecord record{};
			};
			struct TextureEntry
			{
				TextureHandle handle{};
				MaterialResources::TextureRecord record{};
			};
			struct MaterialEntry
			{
				MaterialHandle handle{};
				MaterialResources::MaterialRecord record{};
			};

			std::vector<MeshEntry> meshes;
			// O(1) lookup for the per-draw mesh resolve, keyed by packed handle
			// (generation << 32 | index). The per-draw linear scan over `meshes` made
			// the direct-draw recording O(draws * meshes).
			std::unordered_map<uint64_t, size_t> meshIndexByHandle;
			std::vector<TextureEntry> textures;
			std::vector<MaterialEntry> materials;
			rhi::ArgumentLayoutHandle descriptorLayout{};
			rhi::ArgumentTableHandle descriptorTable{};
			rhi::SamplerHandle sampler{};
			uint64_t descriptorGeneration{0u};
			uint64_t publicationGeneration{0u};
			std::shared_ptr<FrameUseState> frameUse;
		};

		AtomicSharedPtr<SceneTransactionResources> m_sceneTransactionResources;
		std::atomic<uint64_t> m_sceneTransactionPublishedGeneration{0u};
		AtomicSharedPtr<SceneTransactionResources> m_sceneTransactionFrameResources;
		rhi::SubmissionToken m_lastSubmittedFrameToken{};
		[[nodiscard]] std::shared_ptr<SceneTransactionResources>
			loadPublishedSceneTransactionResources() const noexcept;
		void acquireSceneTransactionFrameResources(
			std::shared_ptr<SceneTransactionResources> resources) noexcept;
		void releaseSceneTransactionFrameResources(
			rhi::SubmissionToken token) noexcept;
#endif

		void createFrameSubmission(uint32_t numFrames);
		void rebuildSwapchainDependentResources(std::optional<rhi::Extent2D> requestedViewportSize = std::nullopt);
		bool prepareFrameResources();
		bool acquireSwapchainImageForPresent();
		rhi::CommandBuffer& beginCommandRecording();
		void drawFrame(rhi::CommandBuffer& cmdBuffer, const RenderParams& params, PassExecutor& passExecutor);
		void endFrame(rhi::CommandBuffer& cmdBuffer);
		void updateLightingUniformBuffer(uint32_t frameIndex, const shaderio::LightingUniforms& lightingUniforms);
		void updateLightCullingUniformBuffer(uint32_t frameIndex,
		                                     const shaderio::LightCullingUniforms& cullingUniforms);
		void prebuildRequiredPipelineVariants();
		void createPrebuiltGraphicsPipelineVariants();
		void createPrebuiltComputePipelineVariant();
		void createLightResources();
		void createGPUCullingResources();
		void updateGPUCullingArgumentTable(uint32_t frameIndex);
		void createGPUCullingPipeline();
		void waitForAllFrameSlots();
		void ensureGPUCullingBuffers(PerFrameResources::FrameUserData& frameUserData, uint32_t requiredMeshCount);
		void updateGPUCullingBuffers(uint32_t frameIndex, const RenderParams& params);
		void createShadowCullingResources();
		void updateShadowCullingArgumentTable(uint32_t frameIndex);
		void updateShadowCullingDrawDataArgumentTable(uint32_t frameIndex);
		void updateMdiDrawDataArgumentTable(uint32_t frameIndex);
		void updateGBufferMdiDrawDataArgumentTable(uint32_t frameIndex);
		void updateDepthMdiDrawDataArgumentTable(uint32_t frameIndex);
		void createShadowCullingPipeline();
		void ensureShadowCullingBuffers(PerFrameResources::FrameUserData& frameUserData, uint32_t requiredMeshCount);
		void ensureMdiDrawDataBuffer(PerFrameResources::FrameUserData& frameUserData, uint32_t requiredDrawCount);
		void ensureGBufferMdiDrawDataBuffer(PerFrameResources::FrameUserData& frameUserData,
		                                    uint32_t requiredDrawCount);
		void ensureDepthMdiDrawDataBuffer(PerFrameResources::FrameUserData& frameUserData, uint32_t requiredDrawCount);
		void ensureGPUDrivenPersistentIndirectStreamBuffer(PerFrameResources::FrameUserData& frameUserData,
		                                                   uint32_t requiredDrawCount);
		void updateShadowCullingBuffers(uint32_t frameIndex, const RenderParams& params);
		void cacheGPUCullingStats(uint32_t frameIndex, bool readOverlayObjects);
		void drawGPUInfoOverlay(const RenderParams& params) const;
		void drawGPUCullingOverlay(const RenderParams& params) const;
		void createPassGpuProfileResources(const PassExecutor& passExecutor);
		void destroyPassGpuProfileResources();
		void resolvePassGpuProfileResults(uint32_t frameIndex);
		void resetPassGpuProfileQueries(rhi::CommandBuffer& cmdBuffer, uint32_t frameIndex);
		void writePassGpuProfileTimestamp(const PassContext& context, uint32_t passIndex, bool isBegin) const;
		void drawPassGpuProfileOverlay(const RenderParams& params) const;
		void initImGui(void* window);
		void createMaterialArgumentTable(); // Create material argument table early for pipeline layout
		void createGraphicsArgumentTables();
		void updateGraphicsArgumentTables();
		void syncMaterialArgumentTable(uint32_t frameIndex);
		rhi::ArgumentTableHandle getCurrentMaterialArgumentTable() const;
		void flushPendingUploadCommands(bool waitForCompletion);
		void createIBLResources(rhi::CommandBuffer& cmd);
		void destroyIBLResources();
		void destroyArgumentTablesAndLayouts();
		// Owning RHI handle pair produced by uploadRawRgba8Image.
		struct UploadedImageHandles
		{
			rhi::TextureHandle texture{};
			rhi::TextureViewHandle view{};
			uint32_t width{0};
			uint32_t height{0};
		};
		UploadedImageHandles uploadRawRgba8Image(rhi::CommandBuffer& cmd,
		                                        std::span<const uint8_t> rgba8Pixels,
		                                        uint32_t width,
		                                        uint32_t height,
		                                        const char* debugName);
		const MaterialResources::MaterialRecord* tryGetMaterial(MaterialHandle handle) const;
		MaterialResources::MaterialRecord* tryGetMaterial(MaterialHandle handle);
		const MaterialResources::TextureHotData* tryGetTextureHot(TextureHandle handle) const;
		const MaterialResources::TextureColdData* tryGetTextureCold(TextureHandle handle) const;
		// Build an ArgumentTable from a layout, track it for teardown, and return the handle.
		rhi::ArgumentTableHandle createArgumentTable(ArgumentTableDesc desc);
		rhi::ArgumentLayoutHandle createArgumentLayoutFromBindings(std::span<const rhi::ArgumentBinding> bindings,
		                                                           const char* debugName);
		// destroyArgumentTable is provided by public RHI interface
		void destroyPipelines();
		static std::optional<uint32_t> mapSetSlotToLegacyShaderSet(ArgumentSlot slot);
		[[nodiscard]] Aabb computeSceneBounds(const SceneUploadResult* gltfModel,
		                                      const GPUDrivenSceneView* gpuDrivenSceneView) const;
		[[nodiscard]] UploadBufferRecord createShadowPackedUploadBuffer(rhi::CommandBuffer& cmd,
		                                                                std::span<const std::byte> data,
		                                                                rhi::BufferUsageFlags usage,
		                                                                const char* debugName);
		void rebuildShadowPackedBuffers(const GltfModel& model, GltfUploadResult& result, rhi::CommandBuffer& cmd);
		void rebuildShadowPackedBuffers(const SceneAsset& asset, SceneUploadResult& result, rhi::CommandBuffer& cmd);
		[[nodiscard]] FrameLightingState buildFrameLightingState(const RenderParams& params) const;
		void ensureTestPointLights(const RenderParams& params);
	bool applyScriptedLightEvent(const RenderParams& params);
	char m_scriptedLightState{'\0'};
		[[nodiscard]] shaderio::LightCullingUniforms buildLightCullingUniforms(const RenderParams& params) const;
		[[nodiscard]] shaderio::GPUCullingUniforms buildGPUCullingUniforms(
			const RenderParams& params, uint32_t objectCount) const;
		[[nodiscard]] std::array<glm::vec3, 8> computePerspectiveFrustumCorners(
			const shaderio::CameraUniforms& cameraUniforms,
			float nearDistance,
			float farDistance) const;
		[[nodiscard]] std::array<glm::vec3, 8> computeOrthoFrustumCorners(const glm::mat4& inverseViewProjection) const;
		void buildDebugDrawList(const RenderParams& params);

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
			explicit PassProfilingHooks(RenderDevice* owner)
				: renderer(owner)
			{
			}

			void beforePass(const PassContext& context, const PassNode& pass, uint32_t passIndex) const override;
			void afterPass(const PassContext& context, const PassNode& pass, uint32_t passIndex) const override;

			RenderDevice* renderer{nullptr};
		};

		DeviceLifetimeResources m_device;
		rhi::BackendType m_backend{rhi::defaultBackend()};
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		std::array<uint64_t, editor::kSceneDeviceIdleReasonCount> m_sceneDeviceIdleCounts{};
#endif
		SwapchainDependentResources m_swapchainDependent;
		float m_sceneRenderScale{1.0f};
		PerFrameResources m_perFrame;
		PerPassResources m_perPass;
		PerDrawData m_perDraw;
		MaterialResources m_materials;
		LightResources m_lightResources;
		std::vector<shaderio::LightData> m_testPointLights;
		std::vector<TestPointLightMotion> m_testPointLightMotions;
		Aabb m_testPointLightSceneBounds{};
		std::vector<shaderio::LightData> m_testSpotLights;
		FrameLightingState m_frameLightingState;
		DebugDrawList m_debugDrawList;
		shaderio::GPUCullStats m_lastGPUCullingStats{};
		shaderio::GPUCullDrawCounts m_lastGPUCullingDrawCounts{};
		// m_statsValid: false until the first successful staging readback. While false, UI must show
		// "No data" rather than zero. Failed reads keep the previous values and bump the failure counter.
		bool m_statsValid{false};
		uint32_t m_statsReadFailures{0};
		// --dump-frame state: a pending path means the next flush copies and writes it.
		std::string m_pendingFrameDumpPath;
		std::string m_pendingFrameHdrDumpPath;
		// Submit token of each frame slot's most recent submission. Used to gate staging readback.
		std::vector<rhi::SubmissionToken> m_frameSlotSubmissions;
		const shaderio::GPUCullObject* m_externalGPUCullingOverlayObjects{nullptr};
		uint32_t m_externalGPUCullingOverlayObjectCount{0};
		std::vector<GPUCullOverlayObject> m_lastGPUCullingOverlayObjects;
		PassGpuProfileState m_passGpuProfile;
		PassProfilingHooks m_passProfilingHooks{this};
		ImGuiRhiRenderer m_imguiRenderer;
	};
} // namespace demo
