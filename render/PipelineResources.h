#pragma once

#include "../common/Handles.h"
#include "../rhi/RHIDevice.h"
#include "../rhi/RHIHandles.h"
#include "../rhi/RHIQueue.h"
#include "ShaderInterop.h"
#include "UploadUtils.h"
#include "scene/MeshRecord.h"

#include <array>
#include <cstdint>
#include <vector>

namespace demo
{
	class BatchUploadContext;
	struct GltfMeshData;
	struct SceneMeshData;

	// Renderer-supplied creation parameters for scene offscreen targets.
	struct SceneCreateParams
	{
		rhi::Extent2D size{};
		std::array<rhi::TextureFormat, 3> color{};
		rhi::TextureFormat depth{rhi::TextureFormat::undefined};
		rhi::SamplerHandle linearSampler{};
		float renderScale{1.0f};
	};

	// Renderer-supplied creation parameters for coarse light-culling buffers.
	struct LightCreateParams
	{
		uint32_t maxPointLights{256u};
		uint32_t maxSpotLights{128u};
		uint32_t frameCount{1u};
	};

	// Non-owning handle/extent/format snapshot of renderer-owned scene offscreen targets.
	// Published by RenderDevice after scene target creation or resize so device-side
	// pipeline construction, static pass binding, culling descriptors, and frame dumps
	// do not depend on the concrete SceneResources class.
	struct SceneTargetView
	{
		static constexpr uint32_t kDefaultShadowMapSize = 2048u;

		rhi::Extent2D displayExtent{};
		rhi::Extent2D renderExtent{};
		float renderScale{1.0f};

		std::array<rhi::TextureHandle, 3> colorImages{};
		std::array<rhi::TextureViewHandle, 3> colorViews{};
		std::array<rhi::TextureFormat, 3> colorFormats{
			rhi::TextureFormat::undefined,
			rhi::TextureFormat::undefined,
			rhi::TextureFormat::undefined,
		};

		rhi::TextureHandle depthImage{};
		rhi::TextureViewHandle depthView{};
		rhi::TextureFormat depthFormat{rhi::TextureFormat::undefined};

		rhi::TextureHandle shadowMapImage{};
		rhi::TextureViewHandle shadowMapView{};
		rhi::Extent2D shadowMapExtent{kDefaultShadowMapSize, kDefaultShadowMapSize};

		rhi::TextureHandle depthPyramidImage{};
		rhi::Extent2D depthPyramidExtent{};
		uint32_t depthPyramidMipCount{0u};
		std::vector<rhi::TextureViewHandle> depthPyramidMipViews;

		rhi::TextureHandle outputImage{};
		rhi::TextureViewHandle outputView{};
		rhi::TextureFormat outputFormat{rhi::TextureFormat::bgra8Unorm};
		uint64_t outputEstimatedBytes{0u};

		rhi::TextureHandle sceneColorHdrImage{};
		rhi::TextureViewHandle sceneColorHdrView{};
		rhi::TextureFormat sceneColorHdrFormat{rhi::TextureFormat::rgba16Sfloat};
		uint64_t sceneColorHdrEstimatedBytes{0u};

		rhi::TextureHandle bloomHalfImage{};
		rhi::TextureViewHandle bloomHalfView{};
		rhi::Extent2D bloomHalfExtent{};
		rhi::TextureHandle bloomQuarterImage{};
		rhi::TextureViewHandle bloomQuarterView{};
		rhi::Extent2D bloomQuarterExtent{};
		rhi::TextureHandle bloomEighthImage{};
		rhi::TextureViewHandle bloomEighthView{};
		rhi::Extent2D bloomEighthExtent{};
		rhi::TextureHandle bloomSixteenthImage{};
		rhi::TextureViewHandle bloomSixteenthView{};
		rhi::Extent2D bloomSixteenthExtent{};
		rhi::TextureHandle bloomThirtySecondImage{};
		rhi::TextureViewHandle bloomThirtySecondView{};
		rhi::Extent2D bloomThirtySecondExtent{};
		rhi::TextureHandle bloomUpsampleSixteenthImage{};
		rhi::TextureViewHandle bloomUpsampleSixteenthView{};
		rhi::Extent2D bloomUpsampleSixteenthExtent{};
		rhi::TextureHandle bloomUpsampleEighthImage{};
		rhi::TextureViewHandle bloomUpsampleEighthView{};
		rhi::Extent2D bloomUpsampleEighthExtent{};
		rhi::TextureHandle bloomUpsampleQuarterImage{};
		rhi::TextureViewHandle bloomUpsampleQuarterView{};
		rhi::Extent2D bloomUpsampleQuarterExtent{};
		rhi::TextureHandle bloomOutputImage{};
		rhi::TextureViewHandle bloomOutputView{};
		rhi::Extent2D bloomOutputExtent{};
		uint64_t bloomEstimatedBytes{0u};

		rhi::TextureHandle colorGradingLutImage{};
		rhi::TextureViewHandle colorGradingLutView{};
		rhi::Extent2D colorGradingLutExtent{};

		rhi::TextureHandle velocityImage{};
		rhi::TextureViewHandle velocityView{};
		rhi::TextureFormat velocityFormat{rhi::TextureFormat::rg16Sfloat};
		uint64_t velocityEstimatedBytes{0u};

		std::array<rhi::TextureHandle, 2> sceneColorHistoryImages{};
		std::array<rhi::TextureViewHandle, 2> sceneColorHistoryViews{};
		uint64_t sceneColorHistoryEstimatedBytes{0u};

		[[nodiscard]] rhi::TextureHandle getColorImage(uint32_t i = 0u) const noexcept
		{
			return i < colorImages.size() ? colorImages[i] : rhi::TextureHandle{};
		}

		[[nodiscard]] rhi::TextureViewHandle getColorImageView(uint32_t i = 0u) const noexcept
		{
			return i < colorViews.size() ? colorViews[i] : rhi::TextureViewHandle{};
		}

		[[nodiscard]] rhi::TextureFormat getColorFormat(uint32_t i = 0u) const noexcept
		{
			return i < colorFormats.size() ? colorFormats[i] : rhi::TextureFormat::undefined;
		}

		[[nodiscard]] rhi::TextureViewHandle getDepthPyramidMipView(uint32_t mipLevel) const noexcept
		{
			if (depthPyramidMipViews.empty())
			{
				return {};
			}
			return mipLevel < depthPyramidMipViews.size()
				       ? depthPyramidMipViews[mipLevel]
				       : depthPyramidMipViews.back();
		}

		[[nodiscard]] rhi::TextureHandle getSceneColorHistoryImage(uint32_t index) const noexcept
		{
			return index < sceneColorHistoryImages.size()
				       ? sceneColorHistoryImages[index]
				       : rhi::TextureHandle{};
		}

		[[nodiscard]] rhi::TextureViewHandle getSceneColorHistoryView(uint32_t index) const noexcept
		{
			return index < sceneColorHistoryViews.size()
				       ? sceneColorHistoryViews[index]
				       : rhi::TextureViewHandle{};
		}
	};

	class ISceneResourceBinding
	{
	public:
		virtual ~ISceneResourceBinding() = default;

		virtual void create(rhi::Device& device, rhi::CommandBuffer& cmd,
		                    const SceneCreateParams& params) = 0;
		virtual void update(rhi::CommandBuffer& cmd, rhi::Extent2D size, float renderScale) = 0;
		virtual void destroy() = 0;
		[[nodiscard]] virtual SceneTargetView getTargetView() const = 0;
	};

	class IMeshResourceBinding
	{
	public:
		virtual ~IMeshResourceBinding() = default;

		virtual void init(rhi::Device* device, const upload::StaticBufferUploadPolicy& policy) = 0;
		virtual void deinit() = 0;
		[[nodiscard]] virtual const MeshRecord* tryGet(MeshHandle handle) const = 0;
		[[nodiscard]] virtual uint64_t nextRetirementId() const noexcept = 0;
		virtual void markUploadSubmitted(uint64_t firstId, rhi::SubmissionToken token) = 0;
		virtual void collectCompletedUploads() = 0;
		virtual void reserve(uint64_t additionalVertexBytes, uint64_t additionalIndexBytes,
		                     rhi::CommandBuffer& cmd) = 0;
		virtual MeshHandle uploadMesh(const GltfMeshData& meshData, rhi::CommandBuffer& cmd,
		                              BatchUploadContext* batchUpload) = 0;
		virtual MeshHandle uploadMesh(const SceneMeshData& meshData, rhi::CommandBuffer& cmd,
		                              BatchUploadContext* batchUpload) = 0;
		virtual void setMeshAlphaMode(MeshHandle handle, int32_t alphaMode, float alphaCutoff) = 0;
		virtual void setMeshMaterialData(MeshHandle handle,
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
		                                 int32_t materialWorkflow) = 0;
		virtual void deferStagingBuffer(rhi::BufferHandle buffer, uint64_t bytes) = 0;
		virtual void destroyMesh(MeshHandle handle) = 0;
		virtual void updateTransform(MeshHandle handle, const glm::mat4& transform) = 0;
	};

	class ILightResourceBinding
	{
	public:
		virtual ~ILightResourceBinding() = default;

		virtual void init(rhi::Device& device, const LightCreateParams& params) = 0;
		virtual void deinit() = 0;
		virtual void updatePointLights(uint32_t frameIndex,
		                               const std::vector<shaderio::LightData>& lights) = 0;
		virtual void updateSpotLights(uint32_t frameIndex,
		                              const std::vector<shaderio::LightData>& lights) = 0;
		virtual void updateCoarseCullingUniforms(
			uint32_t frameIndex, const shaderio::LightCoarseCullingUniforms& uniforms) = 0;
		[[nodiscard]] virtual rhi::BufferHandle getPointLightBuffer(uint32_t frameIndex) const = 0;
		[[nodiscard]] virtual rhi::BufferHandle getSpotLightBuffer(uint32_t frameIndex) const = 0;
		[[nodiscard]] virtual rhi::BufferHandle getPointCoarseBoundsBuffer(uint32_t frameIndex) const = 0;
		[[nodiscard]] virtual rhi::BufferHandle getSpotCoarseBoundsBuffer(uint32_t frameIndex) const = 0;
		[[nodiscard]] virtual rhi::BufferHandle getCoarseCullingUniformBuffer(uint32_t frameIndex) const = 0;
	};

	struct RendererResourceBinding
	{
		ISceneResourceBinding* scene{nullptr};
		IMeshResourceBinding* mesh{nullptr};
		ILightResourceBinding* light{nullptr};
	};
	// A109: externalized graphics/compute pipeline handles and borrowed argument-layout
	// tables previously owned directly by RenderDevice. Constructed via
	// RenderDevice::buildPipelineResources() and destroyed before RenderDevice::shutdown().
	struct PipelineResources
	{
		struct PrebuiltPipelineVariants
		{
			PipelineHandle graphicsTextured{};
			PipelineHandle graphicsNonTextured{};
			PipelineHandle compute{};
		};

		PrebuiltPipelineVariants prebuiltPipelines{};

		PipelineHandle depthPrepassOpaque{};
		PipelineHandle depthPrepassAlphaTest{};
		PipelineHandle depthPrepassOpaqueMDI{};
		PipelineHandle depthPrepassAlphaTestMDI{};

		PipelineHandle gbufferOpaque{};
		PipelineHandle gbufferAlphaTest{};
		PipelineHandle gbufferOpaqueMDI{};
		PipelineHandle gbufferAlphaTestMDI{};

		PipelineHandle shadow{};
		PipelineHandle csmShadowOpaque{};
		PipelineHandle csmShadow{};
		PipelineHandle shadowCulling{};

		PipelineHandle forward{};
		PipelineHandle forwardMDI{};

		PipelineHandle debug{};
		PipelineHandle gpuCullingDebug{};
		PipelineHandle gpuCulling{};

		// Borrowed argument layout handles owned by RenderDevice's layout registry.
		std::array<rhi::ArgumentLayoutHandle, 2> rasterArgumentLayouts{};
		std::array<rhi::ArgumentLayoutHandle, 3> gbufferArgumentLayouts{};
		std::array<rhi::ArgumentLayoutHandle, 3> mdiArgumentLayouts{};
		std::array<rhi::ArgumentLayoutHandle, 3> csmShadowMdiArgumentLayouts{};
		std::array<rhi::ArgumentLayoutHandle, 2> debugArgumentLayouts{};
		std::array<rhi::ArgumentLayoutHandle, 2> fullscreenArgumentLayouts{};

		void destroy(rhi::Device& device)
		{
			const std::array<PipelineHandle, 20> handles{
				prebuiltPipelines.compute,
				prebuiltPipelines.graphicsTextured,
				prebuiltPipelines.graphicsNonTextured,
				depthPrepassOpaque,
				depthPrepassAlphaTest,
				depthPrepassOpaqueMDI,
				depthPrepassAlphaTestMDI,
				gbufferOpaque,
				gbufferAlphaTest,
				gbufferOpaqueMDI,
				gbufferAlphaTestMDI,
				shadow,
				csmShadowOpaque,
				csmShadow,
				shadowCulling,
				forward,
				forwardMDI,
				debug,
				gpuCullingDebug,
				gpuCulling,
			};
			for (const PipelineHandle handle : handles)
			{
				if (!handle.isNull())
				{
					device.destroyPipeline(handle);
				}
			}

			prebuiltPipelines = {};
			depthPrepassOpaque = kNullPipelineHandle;
			depthPrepassAlphaTest = kNullPipelineHandle;
			depthPrepassOpaqueMDI = kNullPipelineHandle;
			depthPrepassAlphaTestMDI = kNullPipelineHandle;
			gbufferOpaque = kNullPipelineHandle;
			gbufferAlphaTest = kNullPipelineHandle;
			gbufferOpaqueMDI = kNullPipelineHandle;
			gbufferAlphaTestMDI = kNullPipelineHandle;
			shadow = kNullPipelineHandle;
			csmShadowOpaque = kNullPipelineHandle;
			csmShadow = kNullPipelineHandle;
			shadowCulling = kNullPipelineHandle;
			forward = kNullPipelineHandle;
			forwardMDI = kNullPipelineHandle;
			debug = kNullPipelineHandle;
			gpuCullingDebug = kNullPipelineHandle;
			gpuCulling = kNullPipelineHandle;

			rasterArgumentLayouts.fill({});
			gbufferArgumentLayouts.fill({});
			mdiArgumentLayouts.fill({});
			csmShadowMdiArgumentLayouts.fill({});
			debugArgumentLayouts.fill({});
			fullscreenArgumentLayouts.fill({});
		}

		[[nodiscard]] PipelineHandle getDepthPrepassOpaquePipelineHandle() const noexcept
		{
			return depthPrepassOpaque;
		}

		[[nodiscard]] PipelineHandle getDepthPrepassAlphaTestPipelineHandle() const noexcept
		{
			return depthPrepassAlphaTest;
		}

		[[nodiscard]] PipelineHandle getDepthPrepassOpaqueMDIPipelineHandle() const noexcept
		{
			return depthPrepassOpaqueMDI;
		}

		[[nodiscard]] PipelineHandle getDepthPrepassAlphaTestMDIPipelineHandle() const noexcept
		{
			return depthPrepassAlphaTestMDI;
		}

		[[nodiscard]] PipelineHandle getGBufferOpaquePipelineHandle() const noexcept
		{
			return gbufferOpaque;
		}

		[[nodiscard]] PipelineHandle getGBufferAlphaTestPipelineHandle() const noexcept
		{
			return gbufferAlphaTest;
		}

		[[nodiscard]] PipelineHandle getGBufferOpaqueMDIPipelineHandle() const noexcept
		{
			return gbufferOpaqueMDI;
		}

		[[nodiscard]] PipelineHandle getGBufferAlphaTestMDIPipelineHandle() const noexcept
		{
			return gbufferAlphaTestMDI;
		}

		[[nodiscard]] PipelineHandle getForwardPipelineHandle() const noexcept
		{
			return forward;
		}

		[[nodiscard]] PipelineHandle getForwardMDIPipelineHandle() const noexcept
		{
			return forwardMDI;
		}

		[[nodiscard]] PipelineHandle getShadowPipelineHandle() const noexcept
		{
			return shadow;
		}

		[[nodiscard]] PipelineHandle getCSMShadowPipelineHandle() const noexcept
		{
			return csmShadow.isNull() ? shadow : csmShadow;
		}

		[[nodiscard]] PipelineHandle getCSMShadowOpaquePipelineHandle() const noexcept
		{
			return csmShadowOpaque.isNull() ? getCSMShadowPipelineHandle() : csmShadowOpaque;
		}

		[[nodiscard]] PipelineHandle getShadowCullingPipelineHandle() const noexcept
		{
			return shadowCulling;
		}

		[[nodiscard]] PipelineHandle getDebugPipelineHandle() const noexcept
		{
			return debug;
		}

		[[nodiscard]] PipelineHandle getGPUCullingDebugPipelineHandle() const noexcept
		{
			return gpuCullingDebug;
		}

		[[nodiscard]] PipelineHandle getGPUCullingPipelineHandle() const noexcept
		{
			return gpuCulling;
		}
	};
} // namespace demo
