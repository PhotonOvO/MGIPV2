#pragma once

#include "../common/Handles.h"
#include "../rhi/RHIDevice.h"
#include "../rhi/RHIHandles.h"

#include <array>

namespace demo
{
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
