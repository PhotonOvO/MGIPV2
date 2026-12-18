#include "SceneResources.h"
#include "scene/SceneAssetResources.h"
#include "scene/RenderDeviceSceneResources.h"
#include "../loader/GltfLoader.h"
#include "../scene/SceneAsset.h"
#include "../scene/SceneUploadPlan.h"
#include "MipmapGenerator.h"
#include "../loader/Ktx2Loader.h"
#include "../scene/SceneAssetView.h"
#include "../scene/SceneUploadPlanner.h"
#include "ImGuiRhiRenderer.h"
#include "../common/ProfilerMarkers.h"
#include "BatchUploadContext.h"
#include "RHIFormatBridge.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <numeric>
#include <utility>
#include <cstring>
#include <vector>

namespace demo
{
	namespace
	{
		uint32_t computeMipCount(rhi::Extent2D extent)
		{
			uint32_t mipCount = 1;
			uint32_t size = std::max(extent.width, extent.height);
			while (size > 1)
			{
				size /= 2u;
				++mipCount;
			}
			return mipCount;
		}

		std::vector<uint8_t> generateBuiltInColorGradingLut()
		{
			constexpr uint32_t kLutSize = SceneResources::kColorGradingLutSize;
			constexpr float kInvMax = 1.0f / static_cast<float>(kLutSize - 1u);
			std::vector<uint8_t> pixels(static_cast<size_t>(kLutSize) * kLutSize * kLutSize * 4u);

			const auto saturate = [](float value) { return std::clamp(value, 0.0f, 1.0f); };
			const auto smoothstep = [](float edge0, float edge1, float x)
			{
				const float t = std::clamp((x - edge0) / std::max(edge1 - edge0, 1.0e-5f), 0.0f, 1.0f);
				return t * t * (3.0f - 2.0f * t);
			};
			const auto toByte = [&](float value)
			{
				return static_cast<uint8_t>(std::round(saturate(value) * 255.0f));
			};

			for (uint32_t b = 0; b < kLutSize; ++b)
			{
				for (uint32_t g = 0; g < kLutSize; ++g)
				{
					for (uint32_t r = 0; r < kLutSize; ++r)
					{
						float rr = static_cast<float>(r) * kInvMax;
						float gg = static_cast<float>(g) * kInvMax;
						float bb = static_cast<float>(b) * kInvMax;
						const float lum = rr * 0.2126f + gg * 0.7152f + bb * 0.0722f;

						const float shadowWeight = 1.0f - smoothstep(0.15f, 0.58f, lum);
						const float midWeight = 1.0f - std::abs(lum - 0.5f) * 2.0f;
						const float highlightWeight = smoothstep(0.38f, 1.0f, lum);

						rr = (rr - 0.5f) * 1.08f + 0.5f;
						gg = (gg - 0.5f) * 1.05f + 0.5f;
						bb = (bb - 0.5f) * 1.08f + 0.5f;

						rr += highlightWeight * 0.055f + midWeight * 0.018f;
						gg += highlightWeight * 0.018f + shadowWeight * 0.025f;
						bb += shadowWeight * 0.075f - highlightWeight * 0.035f;

						const float warmPush = highlightWeight * 0.045f;
						const float tealPush = shadowWeight * 0.055f;
						rr = rr + warmPush - tealPush * 0.015f;
						gg = gg + tealPush * 0.025f;
						bb = bb + tealPush - warmPush * 0.020f;

						const size_t index = (static_cast<size_t>(b) * kLutSize * kLutSize
							+ static_cast<size_t>(g) * kLutSize
							+ static_cast<size_t>(r)) * 4u;
						pixels[index + 0u] = toByte(rr);
						pixels[index + 1u] = toByte(gg);
						pixels[index + 2u] = toByte(bb);
						pixels[index + 3u] = 255u;
					}
				}
			}

			return pixels;
		}
	} // namespace

	void SceneResources::init(rhi::Device& device, rhi::CommandBuffer& cmd, const CreateInfo& createInfo)
	{
		VKDEMO_CPU_SCOPE("Renderer.SceneResources.Init");
		ASSERT(m_createInfo.color.empty(), "Missing deinit()");
		m_rhiDevice = &device;
		m_createInfo = createInfo;
		m_imguiRenderer = createInfo.imguiRenderer;
		create(cmd);
	}

	void SceneResources::deinit()
	{
		destroy();
		*this = SceneResources{};
	}

	void SceneResources::update(rhi::CommandBuffer& cmd, rhi::Extent2D newSize, float renderScale)
	{
		VKDEMO_CPU_SCOPE("Renderer.SceneResources.Resize");
		const float clampedScale = std::clamp(renderScale, 0.1f, 1.0f);
		if (newSize.width == m_createInfo.size.width && newSize.height == m_createInfo.size.height &&
			clampedScale == m_createInfo.renderScale)
		{
			return;
		}

		destroy();
		m_createInfo.size = newSize;
		m_createInfo.renderScale = clampedScale;
		create(cmd);
	}

	void SceneResources::attachImGuiRenderer(ImGuiRhiRenderer* imguiRenderer)
	{
		detachImGuiRenderer();
		m_imguiRenderer = imguiRenderer;
		m_createInfo.imguiRenderer = imguiRenderer;
		if (m_rhiDevice != nullptr)
		{
			registerImGuiTextures();
		}
	}

	void SceneResources::detachImGuiRenderer()
	{
		unregisterImGuiTextures();
		m_imguiRenderer = nullptr;
		m_createInfo.imguiRenderer = nullptr;
	}

	uint64_t SceneResources::getImTextureID(uint32_t i) const
	{
		return i < m_imguiTextureIds.size() ? m_imguiTextureIds[i] : 0u;
	}

	rhi::Extent2D SceneResources::getSize() const
	{
		return m_createInfo.size;
	}

	rhi::Extent2D SceneResources::getRenderExtent() const
	{
		const float scale = std::clamp(m_createInfo.renderScale, 0.1f, 1.0f);
		return rhi::Extent2D{
			std::max(1u, static_cast<uint32_t>(static_cast<float>(m_createInfo.size.width) * scale)),
			std::max(1u, static_cast<uint32_t>(static_cast<float>(m_createInfo.size.height) * scale)),
		};
	}

	rhi::TextureHandle SceneResources::getColorImage(uint32_t i) const
	{
		return m_resources.colorImages[i].image;
	}

	rhi::TextureHandle SceneResources::getDepthImage() const
	{
		return m_resources.depthImage.image;
	}

	rhi::TextureViewHandle SceneResources::getColorImageView(uint32_t i) const
	{
		return m_resources.colorViews[i];
	}

	rhi::TextureViewHandle SceneResources::getDepthImageView() const
	{
		return m_resources.depthView;
	}

	rhi::TextureFormat SceneResources::getColorFormat(uint32_t i) const
	{
		return m_createInfo.color[i];
	}

	rhi::TextureFormat SceneResources::getDepthFormat() const
	{
		return m_createInfo.depth;
	}

	rhi::SampleCount SceneResources::getSampleCount() const
	{
		return m_createInfo.sampleCount;
	}

	float SceneResources::getAspectRatio() const
	{
		return float(m_createInfo.size.width) / float(m_createInfo.size.height);
	}

	void SceneResources::create(rhi::CommandBuffer& cmdBuffer)
	{
		VKDEMO_CPU_SCOPE("Renderer.SceneResources.Create");
		const auto numColor = static_cast<uint32_t>(m_createInfo.color.size());
		// Scene targets render at renderScale; post/output/history stay at display size.
		const rhi::Extent2D renderExtent = getRenderExtent();

		// Centralizes RHI view creation. Debug naming flows through the desc debugName
		// (backend names both images and views). levelCount/baseMip/swizzle default to
		// the common single-mip color-view case.
		const auto createView = [&](rhi::TextureHandle image, rhi::TextureFormat format, rhi::TextureAspect aspect,
		                            const std::string& name,
		                            rhi::ComponentMapping swizzle = {}, uint32_t baseMip = 0,
		                            uint32_t levelCount = 1) -> rhi::TextureViewHandle
		{
			rhi::TextureViewCreateDesc desc{};
			desc.image = image;
			desc.format = format;
			desc.viewType = rhi::ImageViewType::e2D;
			desc.aspect = aspect;
			desc.baseMipLevel = baseMip;
			desc.levelCount = levelCount;
			desc.components = swizzle;
			desc.debugName = name.c_str();
			return m_rhiDevice->createTextureView(desc);
		};
		const auto makeTextureDesc = [](rhi::TextureFormat format,
		                                rhi::Extent2D extent,
		                                rhi::TextureUsageFlags usage,
		                                rhi::SampleCount sampleCount = rhi::SampleCount::count1,
		                                uint32_t mipLevels = 1,
		                                const char* debugName = nullptr)
		{
			return rhi::TextureDesc{
				.dimension = rhi::TextureDimension::e2D,
				.format = format,
				.usage = usage,
				.extent = {extent.width, extent.height, 1},
				.mipLevels = mipLevels,
				.arrayLayers = 1,
				.sampleCount = sampleCount,
				.memoryUsage = rhi::MemoryUsage::gpuOnly,
				.debugName = debugName,
			};
		};
		const auto colorTargetUsage = rhi::TextureUsageFlags::colorAttachment
			| rhi::TextureUsageFlags::sampled
			| rhi::TextureUsageFlags::transferSrc
			| rhi::TextureUsageFlags::transferDst;
		const auto gbufferTargetUsage = rhi::TextureUsageFlags::colorAttachment
			| rhi::TextureUsageFlags::sampled;

		m_resources.colorImages.resize(numColor);
		m_resources.colorViews.resize(numColor);
		m_resources.uiImageViews.resize(numColor);
		m_imguiTextureIds.resize(numColor);

		for (uint32_t c = 0; c < numColor; ++c)
		{
			const std::string imageName = "SceneColor" + std::to_string(c);
			const rhi::TextureDesc imageInfo =
				makeTextureDesc(m_createInfo.color[c],
				                renderExtent,
				                gbufferTargetUsage,
				                m_createInfo.sampleCount,
				                1,
				                imageName.c_str());
			m_resources.colorImages[c].image = createImage(imageInfo);

			m_resources.colorViews[c] = createView(m_resources.colorImages[c].image, m_createInfo.color[c],
			                                       rhi::TextureAspect::color, "SceneColorView" + std::to_string(c));

			m_resources.uiImageViews[c] = createView(m_resources.colorImages[c].image, m_createInfo.color[c],
			                                         rhi::TextureAspect::color, "SceneColorUIView" + std::to_string(c),
			                                         rhi::ComponentMapping{.a = rhi::ComponentSwizzle::one});
		}

		// Create output texture (follows screen size, like Unity/UE)
		{
			m_resources.outputTextureImage.image =
				createImage(makeTextureDesc(kOutputTextureFormat, m_createInfo.size, colorTargetUsage,
				                            rhi::SampleCount::count1, 1, "OutputTexture"));

			m_resources.outputTextureView = createView(m_resources.outputTextureImage.image, kOutputTextureFormat,
			                                           rhi::TextureAspect::color, "OutputTextureView");
		}

		// Create HDR scene color and mobile bloom targets for the GPU-driven post chain.
		{
			m_resources.sceneColorHdrImage.image =
				createImage(makeTextureDesc(kSceneColorHdrFormat, renderExtent, colorTargetUsage,
				                            rhi::SampleCount::count1, 1, "GPUDrivenSceneColorHDR"));

			m_resources.sceneColorHdrView = createView(m_resources.sceneColorHdrImage.image, kSceneColorHdrFormat,
			                                           rhi::TextureAspect::color, "GPUDrivenSceneColorHDRView");

			m_resources.bloomHalfExtent = {
				std::max(1u, (m_createInfo.size.width + 1u) / 2u),
				std::max(1u, (m_createInfo.size.height + 1u) / 2u),
			};
			m_resources.bloomQuarterExtent = {
				std::max(1u, (m_createInfo.size.width + 3u) / 4u),
				std::max(1u, (m_createInfo.size.height + 3u) / 4u),
			};
			const auto downsampledExtent = [](rhi::Extent2D baseExtent, uint32_t divisor)
			{
				return rhi::Extent2D{
					std::max(1u, (baseExtent.width + divisor - 1u) / divisor),
					std::max(1u, (baseExtent.height + divisor - 1u) / divisor),
				};
			};
			m_resources.bloomEighthExtent = downsampledExtent(m_createInfo.size, 8u);
			m_resources.bloomSixteenthExtent = downsampledExtent(m_createInfo.size, 16u);
			m_resources.bloomThirtySecondExtent = downsampledExtent(m_createInfo.size, 32u);
			m_resources.bloomUpsampleSixteenthExtent = m_resources.bloomSixteenthExtent;
			m_resources.bloomUpsampleEighthExtent = m_resources.bloomEighthExtent;
			m_resources.bloomUpsampleQuarterExtent = m_resources.bloomQuarterExtent;
			m_resources.bloomOutputExtent = m_resources.bloomHalfExtent;

			const auto createBloomTarget = [&](rhi::Extent2D extent, const char* imageName, const char* viewName,
			                                   ImageResource& image, rhi::TextureViewHandle& view)
			{
				image.image = createImage(makeTextureDesc(kBloomFormat, extent, colorTargetUsage,
				                                          rhi::SampleCount::count1, 1, imageName));

				view = createView(image.image, kBloomFormat, rhi::TextureAspect::color, viewName);
			};

			createBloomTarget(m_resources.bloomHalfExtent,
			                  "GPUDrivenBloomHalf",
			                  "GPUDrivenBloomHalfView",
			                  m_resources.bloomHalfImage,
			                  m_resources.bloomHalfView);
			createBloomTarget(m_resources.bloomQuarterExtent,
			                  "GPUDrivenBloomQuarter",
			                  "GPUDrivenBloomQuarterView",
			                  m_resources.bloomQuarterImage,
			                  m_resources.bloomQuarterView);
			createBloomTarget(m_resources.bloomEighthExtent,
			                  "GPUDrivenBloomEighth",
			                  "GPUDrivenBloomEighthView",
			                  m_resources.bloomEighthImage,
			                  m_resources.bloomEighthView);
			createBloomTarget(m_resources.bloomSixteenthExtent,
			                  "GPUDrivenBloomSixteenth",
			                  "GPUDrivenBloomSixteenthView",
			                  m_resources.bloomSixteenthImage,
			                  m_resources.bloomSixteenthView);
			createBloomTarget(m_resources.bloomThirtySecondExtent,
			                  "GPUDrivenBloomThirtySecond",
			                  "GPUDrivenBloomThirtySecondView",
			                  m_resources.bloomThirtySecondImage,
			                  m_resources.bloomThirtySecondView);
			createBloomTarget(m_resources.bloomUpsampleSixteenthExtent,
			                  "GPUDrivenBloomUpsampleSixteenth",
			                  "GPUDrivenBloomUpsampleSixteenthView",
			                  m_resources.bloomUpsampleSixteenthImage,
			                  m_resources.bloomUpsampleSixteenthView);
			createBloomTarget(m_resources.bloomUpsampleEighthExtent,
			                  "GPUDrivenBloomUpsampleEighth",
			                  "GPUDrivenBloomUpsampleEighthView",
			                  m_resources.bloomUpsampleEighthImage,
			                  m_resources.bloomUpsampleEighthView);
			createBloomTarget(m_resources.bloomUpsampleQuarterExtent,
			                  "GPUDrivenBloomUpsampleQuarter",
			                  "GPUDrivenBloomUpsampleQuarterView",
			                  m_resources.bloomUpsampleQuarterImage,
			                  m_resources.bloomUpsampleQuarterView);
			createBloomTarget(m_resources.bloomOutputExtent,
			                  "GPUDrivenBloomOutput",
			                  "GPUDrivenBloomOutputView",
			                  m_resources.bloomOutputImage,
			                  m_resources.bloomOutputView);

			m_resources.velocityImage.image =
				createImage(makeTextureDesc(kVelocityFormat, renderExtent, colorTargetUsage,
				                            rhi::SampleCount::count1, 1, "GPUDrivenVelocity"));

			m_resources.velocityView = createView(m_resources.velocityImage.image, kVelocityFormat,
			                                      rhi::TextureAspect::color, "GPUDrivenVelocityView");

			for (uint32_t historyIndex = 0; historyIndex < static_cast<uint32_t>(m_resources.sceneColorHistoryImages.
				     size());
			     ++historyIndex)
			{
				const std::string imageName = "GPUDrivenSceneColorHistory" + std::to_string(historyIndex);
				m_resources.sceneColorHistoryImages[historyIndex].image =
					createImage(makeTextureDesc(kSceneColorHdrFormat, m_createInfo.size, colorTargetUsage | rhi::TextureUsageFlags::storage,
					                            rhi::SampleCount::count1, 1, imageName.c_str()));

				m_resources.sceneColorHistoryViews[historyIndex] =
					createView(m_resources.sceneColorHistoryImages[historyIndex].image, kSceneColorHdrFormat,
					           rhi::TextureAspect::color,
					           "GPUDrivenSceneColorHistoryView" + std::to_string(historyIndex));
			}

			m_resources.colorGradingLutExtent = {kColorGradingLutSize * kColorGradingLutSize, kColorGradingLutSize};
			m_resources.colorGradingLutImage.image =
				createImage(makeTextureDesc(kColorGradingLutFormat,
				                            m_resources.colorGradingLutExtent,
				                            rhi::TextureUsageFlags::sampled | rhi::TextureUsageFlags::transferDst,
				                            rhi::SampleCount::count1,
				                            1,
				                            "BuiltInColorGradingLUT"));

			m_resources.colorGradingLutView = createView(m_resources.colorGradingLutImage.image, kColorGradingLutFormat,
			                                             rhi::TextureAspect::color, "BuiltInColorGradingLUTView");

			const std::vector<uint8_t> lutPixels = generateBuiltInColorGradingLut();
			const rhi::TextureBarrier lutUploadBarrier{
				.texture = m_resources.colorGradingLutImage.image,
				.before = rhi::ResourceState::Undefined,
				.after = rhi::ResourceState::TransferDst,
				.range = {.aspect = rhi::TextureAspect::color, .levelCount = 1, .layerCount = 1},
			};
			// Upload layout boundary: initialize the LUT image for the staging copy.
			cmdBuffer.resourceBarrier(std::span{&lutUploadBarrier, 1}, {});
			BatchUploadContext upload;
			upload.init(*m_rhiDevice, static_cast<uint64_t>(lutPixels.size()) + 16u);
			const BatchUploadContext::Slice slice = upload.allocate(lutPixels.size(), 16);
			std::memcpy(slice.cpuPtr, lutPixels.data(), lutPixels.size());
			const rhi::BufferTextureCopyDesc region{
				.texture = m_resources.colorGradingLutImage.image,
				.aspect = rhi::TextureAspect::color,
				.width = m_resources.colorGradingLutExtent.width,
				.height = m_resources.colorGradingLutExtent.height,
				.depth = 1,
			};
			upload.recordTextureUpload(slice, m_resources.colorGradingLutImage.image, region);
			upload.executeUploads(cmdBuffer);
			m_resources.colorGradingLutStaging.buffer = upload.releaseStagingBuffer();
			const rhi::TextureBarrier lutReadyBarrier{
				.texture = m_resources.colorGradingLutImage.image,
				.before = rhi::ResourceState::TransferDst,
				.after = rhi::ResourceState::ShaderRead,
				.range = {.aspect = rhi::TextureAspect::color, .levelCount = 1, .layerCount = 1},
			};
			// Upload layout boundary: make the LUT image shader-readable after copy.
			cmdBuffer.resourceBarrier(std::span{&lutReadyBarrier, 1}, {});
		}

		// Create fixed-resolution shadow map
		{
			m_resources.shadowMapImage.image =
				createImage(makeTextureDesc(m_createInfo.depth,
				                            {kShadowMapSize, kShadowMapSize},
				                            rhi::TextureUsageFlags::depthAttachment | rhi::TextureUsageFlags::sampled,
				                            rhi::SampleCount::count1,
				                            1,
				                            "ShadowMap"));

			m_resources.shadowMapView = createView(m_resources.shadowMapImage.image, m_createInfo.depth,
			                                       rhi::TextureAspect::depth, "ShadowMapView");
		}

		if (m_createInfo.depth != rhi::TextureFormat::undefined)
		{
			m_resources.depthImage.image =
				createImage(makeTextureDesc(m_createInfo.depth,
				                            renderExtent,
				                            rhi::TextureUsageFlags::depthAttachment | rhi::TextureUsageFlags::sampled,
				                            m_createInfo.sampleCount,
				                            1,
				                            "SceneDepth"));

			m_resources.depthView = createView(m_resources.depthImage.image, m_createInfo.depth,
			                                   rhi::TextureAspect::depth, "SceneDepthView");

			m_resources.depthPyramidExtent = {
				std::max(1u, (renderExtent.width + 1u) / 2u),
				std::max(1u, (renderExtent.height + 1u) / 2u),
			};
			m_resources.depthPyramidMipCount = computeMipCount(m_resources.depthPyramidExtent);

			m_resources.depthPyramidImage.image =
				createImage(makeTextureDesc(rhi::TextureFormat::r32Sfloat,
				                            m_resources.depthPyramidExtent,
				                            rhi::TextureUsageFlags::sampled | rhi::TextureUsageFlags::storage |
				                            rhi::TextureUsageFlags::transferSrc,
				                            rhi::SampleCount::count1,
				                            m_resources.depthPyramidMipCount,
				                            "DepthPyramid"));

			m_resources.depthPyramidMipViews.resize(m_resources.depthPyramidMipCount);
			for (uint32_t mipLevel = 0; mipLevel < m_resources.depthPyramidMipCount; ++mipLevel)
			{
				m_resources.depthPyramidMipViews[mipLevel] =
					createView(m_resources.depthPyramidImage.image, rhi::TextureFormat::r32Sfloat,
					           rhi::TextureAspect::color,
					           "DepthPyramidMipView" + std::to_string(mipLevel), rhi::ComponentMapping{}, mipLevel, 1);
			}
		}

		// GBuffer render passes clear every attachment before first use. Only establish
		// the initial state here; avoiding transfer-destination/storage usage keeps these
		// private render targets eligible for Metal bandwidth compression.
		for (uint32_t c = 0; c < numColor; ++c)
		{
			const rhi::TextureSubresourceRange range{
				.aspect = rhi::TextureAspect::color, .levelCount = 1, .layerCount = 1
			};
			const rhi::TextureBarrier barrier{
				.texture = m_resources.colorImages[c].image,
				.before = rhi::ResourceState::Undefined,
				.after = rhi::ResourceState::General,
				.range = range,
			};
			cmdBuffer.resourceBarrier(std::span{&barrier, 1}, {});
		}

		// Initialize output texture layout
		const rhi::TextureSubresourceRange outputRange{
			.aspect = rhi::TextureAspect::color, .levelCount = 1, .layerCount = 1
		};
		const auto initAndClearColor = [&](rhi::TextureHandle image, const rhi::ClearColorValue& clearValue)
		{
			const rhi::TextureBarrier barrier{
				.texture = image,
				.before = rhi::ResourceState::Undefined,
				.after = rhi::ResourceState::General,
				.range = outputRange,
			};
			cmdBuffer.resourceBarrier(std::span{&barrier, 1}, {});
			cmdBuffer.clearColorTexture(image, outputRange, clearValue);
		};
		const rhi::ClearColorValue outputClearValue{0.0f, 0.0f, 0.0f, 1.0f};
		initAndClearColor(m_resources.outputTextureImage.image, outputClearValue);
		initAndClearColor(m_resources.sceneColorHdrImage.image, outputClearValue);
		initAndClearColor(m_resources.bloomHalfImage.image, outputClearValue);
		initAndClearColor(m_resources.bloomQuarterImage.image, outputClearValue);
		initAndClearColor(m_resources.bloomEighthImage.image, outputClearValue);
		initAndClearColor(m_resources.bloomSixteenthImage.image, outputClearValue);
		initAndClearColor(m_resources.bloomThirtySecondImage.image, outputClearValue);
		initAndClearColor(m_resources.bloomUpsampleSixteenthImage.image, outputClearValue);
		initAndClearColor(m_resources.bloomUpsampleEighthImage.image, outputClearValue);
		initAndClearColor(m_resources.bloomUpsampleQuarterImage.image, outputClearValue);
		initAndClearColor(m_resources.bloomOutputImage.image, outputClearValue);
		const rhi::ClearColorValue velocityClearValue{0.0f, 0.0f, 0.0f, 0.0f};
		initAndClearColor(m_resources.velocityImage.image, velocityClearValue);
		for (const ImageResource& historyImage : m_resources.sceneColorHistoryImages)
		{
			initAndClearColor(historyImage.image, outputClearValue);
		}

		if (m_createInfo.depth != rhi::TextureFormat::undefined)
		{
			const rhi::TextureSubresourceRange depthRange{
				.aspect = rhi::TextureAspect::depth, .levelCount = 1, .layerCount = 1
			};
			const std::array<rhi::TextureBarrier, 2> depthBarriers{
				{
					{
						.texture = m_resources.depthImage.image, .before = rhi::ResourceState::Undefined,
						.after = rhi::ResourceState::General, .range = depthRange
					},
					{
						.texture = m_resources.shadowMapImage.image, .before = rhi::ResourceState::Undefined,
						.after = rhi::ResourceState::General, .range = depthRange
					},
				}
			};
			cmdBuffer.resourceBarrier(depthBarriers, {});
			const rhi::TextureBarrier pyramidBarrier{
				.texture = m_resources.depthPyramidImage.image,
				.before = rhi::ResourceState::Undefined,
				.after = rhi::ResourceState::General,
				.range = {
					.aspect = rhi::TextureAspect::color, .levelCount = m_resources.depthPyramidMipCount, .layerCount = 1
				},
			};
			cmdBuffer.resourceBarrier(std::span{&pyramidBarrier, 1}, {});
		}

		registerImGuiTextures();
	}

	void SceneResources::registerImGuiTextures()
	{
		m_imguiTextureIds.assign(m_resources.uiImageViews.size(), 0u);
		m_resources.outputTextureImID = 0u;
		if (m_imguiRenderer == nullptr || !m_imguiRenderer->isInitialized())
		{
			return;
		}

		for (size_t d = 0; d < m_resources.uiImageViews.size(); ++d)
		{
			if (!m_resources.uiImageViews[d].isNull())
			{
				m_imguiTextureIds[d] = m_imguiRenderer->registerTexture(
					m_resources.uiImageViews[d], rhi::ArgumentAccessIntent::sampledRead);
			}
		}

		// Create ImGui descriptor for output texture
		if (!m_resources.outputTextureView.isNull())
		{
			m_resources.outputTextureImID = m_imguiRenderer->registerTexture(
				m_resources.outputTextureView, rhi::ArgumentAccessIntent::sampledRead);
		}
	}

	void SceneResources::unregisterImGuiTextures()
	{
		if (m_imguiRenderer != nullptr)
		{
			if (m_resources.outputTextureImID != 0u)
			{
				m_imguiRenderer->unregisterTexture(m_resources.outputTextureImID);
			}
			for (uint64_t textureId : m_imguiTextureIds)
			{
				if (textureId != 0u)
				{
					m_imguiRenderer->unregisterTexture(textureId);
				}
			}
		}
		m_resources.outputTextureImID = 0u;
		std::fill(m_imguiTextureIds.begin(), m_imguiTextureIds.end(), 0u);
	}

	void SceneResources::destroy()
	{
		VKDEMO_CPU_SCOPE("Renderer.SceneResources.Destroy");
		if (m_rhiDevice == nullptr)
		{
			return;
		}

		unregisterImGuiTextures();
		m_imguiTextureIds.clear();

		const auto destroyView = [&](rhi::TextureViewHandle& view)
		{
			if (!view.isNull())
			{
				m_rhiDevice->destroyTextureView(view);
				view = {};
			}
		};
		const auto destroyImage = [&](ImageResource& image)
		{
			if (!image.image.isNull())
			{
				m_rhiDevice->destroyTexture(image.image);
				image = {};
			}
		};

		destroyView(m_resources.outputTextureView);
		destroyView(m_resources.sceneColorHdrView);
		destroyView(m_resources.bloomHalfView);
		destroyView(m_resources.bloomQuarterView);
		destroyView(m_resources.bloomEighthView);
		destroyView(m_resources.bloomSixteenthView);
		destroyView(m_resources.bloomThirtySecondView);
		destroyView(m_resources.bloomUpsampleSixteenthView);
		destroyView(m_resources.bloomUpsampleEighthView);
		destroyView(m_resources.bloomUpsampleQuarterView);
		destroyView(m_resources.bloomOutputView);
		destroyView(m_resources.colorGradingLutView);
		destroyView(m_resources.velocityView);
		for (rhi::TextureViewHandle& historyView : m_resources.sceneColorHistoryViews)
		{
			destroyView(historyView);
		}

		for (rhi::TextureViewHandle& view : m_resources.depthPyramidMipViews)
		{
			destroyView(view);
		}
		m_resources.depthPyramidMipViews.clear();

		for (rhi::TextureViewHandle& view : m_resources.colorViews)
		{
			destroyView(view);
		}
		m_resources.colorViews.clear();

		for (rhi::TextureViewHandle& view : m_resources.uiImageViews)
		{
			destroyView(view);
		}
		m_resources.uiImageViews.clear();

		destroyView(m_resources.depthView);
		destroyView(m_resources.shadowMapView);

		destroyImage(m_resources.outputTextureImage);
		destroyImage(m_resources.sceneColorHdrImage);
		destroyImage(m_resources.bloomHalfImage);
		destroyImage(m_resources.bloomQuarterImage);
		destroyImage(m_resources.bloomEighthImage);
		destroyImage(m_resources.bloomSixteenthImage);
		destroyImage(m_resources.bloomThirtySecondImage);
		destroyImage(m_resources.bloomUpsampleSixteenthImage);
		destroyImage(m_resources.bloomUpsampleEighthImage);
		destroyImage(m_resources.bloomUpsampleQuarterImage);
		destroyImage(m_resources.bloomOutputImage);
		destroyImage(m_resources.colorGradingLutImage);
		if (!m_resources.colorGradingLutStaging.buffer.isNull())
		{
			m_rhiDevice->destroyBuffer(m_resources.colorGradingLutStaging.buffer);
			m_resources.colorGradingLutStaging = {};
		}
		destroyImage(m_resources.velocityImage);
		for (ImageResource& historyImage : m_resources.sceneColorHistoryImages)
		{
			destroyImage(historyImage);
		}
		destroyImage(m_resources.shadowMapImage);
		for (ImageResource& image : m_resources.colorImages)
		{
			destroyImage(image);
		}
		destroyImage(m_resources.depthImage);
		destroyImage(m_resources.depthPyramidImage);

		m_resources = {};
	}

	rhi::TextureHandle SceneResources::createImage(const rhi::TextureDesc& imageInfo) const
	{
		return m_rhiDevice->createTexture(imageInfo);
	}

	rhi::TextureViewHandle SceneResources::getOutputTextureView() const
	{
		return m_resources.outputTextureView;
	}

	uint64_t SceneResources::getOutputTextureImID() const
	{
		return m_resources.outputTextureImID;
	}

	rhi::TextureHandle SceneResources::getOutputTextureImage() const
	{
		return m_resources.outputTextureImage.image;
	}

	uint64_t SceneResources::getOutputTextureEstimatedBytes() const
	{
		return static_cast<uint64_t>(m_createInfo.size.width) * static_cast<uint64_t>(m_createInfo.size.height) * 4u;
	}

	rhi::TextureHandle SceneResources::getSceneColorHdrImage() const
	{
		return m_resources.sceneColorHdrImage.image;
	}

	rhi::TextureViewHandle SceneResources::getSceneColorHdrView() const
	{
		return m_resources.sceneColorHdrView;
	}

	uint64_t SceneResources::getSceneColorHdrEstimatedBytes() const
	{
		return static_cast<uint64_t>(m_createInfo.size.width) * static_cast<uint64_t>(m_createInfo.size.height) * 8u;
	}

	rhi::TextureHandle SceneResources::getBloomHalfImage() const
	{
		return m_resources.bloomHalfImage.image;
	}

	rhi::TextureViewHandle SceneResources::getBloomHalfView() const
	{
		return m_resources.bloomHalfView;
	}

	rhi::Extent2D SceneResources::getBloomHalfExtent() const
	{
		return m_resources.bloomHalfExtent;
	}

	rhi::TextureHandle SceneResources::getBloomQuarterImage() const
	{
		return m_resources.bloomQuarterImage.image;
	}

	rhi::TextureViewHandle SceneResources::getBloomQuarterView() const
	{
		return m_resources.bloomQuarterView;
	}

	rhi::Extent2D SceneResources::getBloomQuarterExtent() const
	{
		return m_resources.bloomQuarterExtent;
	}

	rhi::TextureHandle SceneResources::getBloomEighthImage() const
	{
		return m_resources.bloomEighthImage.image;
	}

	rhi::TextureViewHandle SceneResources::getBloomEighthView() const
	{
		return m_resources.bloomEighthView;
	}

	rhi::Extent2D SceneResources::getBloomEighthExtent() const
	{
		return m_resources.bloomEighthExtent;
	}

	rhi::TextureHandle SceneResources::getBloomSixteenthImage() const
	{
		return m_resources.bloomSixteenthImage.image;
	}

	rhi::TextureViewHandle SceneResources::getBloomSixteenthView() const
	{
		return m_resources.bloomSixteenthView;
	}

	rhi::Extent2D SceneResources::getBloomSixteenthExtent() const
	{
		return m_resources.bloomSixteenthExtent;
	}

	rhi::TextureHandle SceneResources::getBloomThirtySecondImage() const
	{
		return m_resources.bloomThirtySecondImage.image;
	}

	rhi::TextureViewHandle SceneResources::getBloomThirtySecondView() const
	{
		return m_resources.bloomThirtySecondView;
	}

	rhi::Extent2D SceneResources::getBloomThirtySecondExtent() const
	{
		return m_resources.bloomThirtySecondExtent;
	}

	rhi::TextureHandle SceneResources::getBloomUpsampleSixteenthImage() const
	{
		return m_resources.bloomUpsampleSixteenthImage.image;
	}

	rhi::TextureViewHandle SceneResources::getBloomUpsampleSixteenthView() const
	{
		return m_resources.bloomUpsampleSixteenthView;
	}

	rhi::Extent2D SceneResources::getBloomUpsampleSixteenthExtent() const
	{
		return m_resources.bloomUpsampleSixteenthExtent;
	}

	rhi::TextureHandle SceneResources::getBloomUpsampleEighthImage() const
	{
		return m_resources.bloomUpsampleEighthImage.image;
	}

	rhi::TextureViewHandle SceneResources::getBloomUpsampleEighthView() const
	{
		return m_resources.bloomUpsampleEighthView;
	}

	rhi::Extent2D SceneResources::getBloomUpsampleEighthExtent() const
	{
		return m_resources.bloomUpsampleEighthExtent;
	}

	rhi::TextureHandle SceneResources::getBloomUpsampleQuarterImage() const
	{
		return m_resources.bloomUpsampleQuarterImage.image;
	}

	rhi::TextureViewHandle SceneResources::getBloomUpsampleQuarterView() const
	{
		return m_resources.bloomUpsampleQuarterView;
	}

	rhi::Extent2D SceneResources::getBloomUpsampleQuarterExtent() const
	{
		return m_resources.bloomUpsampleQuarterExtent;
	}

	rhi::TextureHandle SceneResources::getBloomOutputImage() const
	{
		return m_resources.bloomOutputImage.image;
	}

	rhi::TextureViewHandle SceneResources::getBloomOutputView() const
	{
		return m_resources.bloomOutputView;
	}

	rhi::Extent2D SceneResources::getBloomOutputExtent() const
	{
		return m_resources.bloomOutputExtent;
	}

	rhi::TextureHandle SceneResources::getColorGradingLutImage() const
	{
		return m_resources.colorGradingLutImage.image;
	}

	rhi::TextureViewHandle SceneResources::getColorGradingLutView() const
	{
		return m_resources.colorGradingLutView;
	}

	rhi::Extent2D SceneResources::getColorGradingLutExtent() const
	{
		return m_resources.colorGradingLutExtent;
	}

	uint64_t SceneResources::getBloomEstimatedBytes() const
	{
		const auto estimateBytes = [](rhi::Extent2D extent)
		{
			return static_cast<uint64_t>(extent.width) * static_cast<uint64_t>(extent.height) * 8u;
		};
		return estimateBytes(m_resources.bloomHalfExtent)
			+ estimateBytes(m_resources.bloomQuarterExtent)
			+ estimateBytes(m_resources.bloomEighthExtent)
			+ estimateBytes(m_resources.bloomSixteenthExtent)
			+ estimateBytes(m_resources.bloomThirtySecondExtent)
			+ estimateBytes(m_resources.bloomUpsampleSixteenthExtent)
			+ estimateBytes(m_resources.bloomUpsampleEighthExtent)
			+ estimateBytes(m_resources.bloomUpsampleQuarterExtent)
			+ estimateBytes(m_resources.bloomOutputExtent);
	}

	rhi::TextureHandle SceneResources::getVelocityImage() const
	{
		return m_resources.velocityImage.image;
	}

	rhi::TextureViewHandle SceneResources::getVelocityView() const
	{
		return m_resources.velocityView;
	}

	uint64_t SceneResources::getVelocityEstimatedBytes() const
	{
		return static_cast<uint64_t>(m_createInfo.size.width) * static_cast<uint64_t>(m_createInfo.size.height) * 4u;
	}

	rhi::TextureHandle SceneResources::getSceneColorHistoryImage(uint32_t index) const
	{
		return m_resources.sceneColorHistoryImages[index % static_cast<uint32_t>(m_resources.sceneColorHistoryImages.
			size())].image;
	}

	rhi::TextureViewHandle SceneResources::getSceneColorHistoryView(uint32_t index) const
	{
		return m_resources.sceneColorHistoryViews[index % static_cast<uint32_t>(m_resources.sceneColorHistoryViews.
			size())];
	}

	uint64_t SceneResources::getSceneColorHistoryEstimatedBytes() const
	{
		return getSceneColorHdrEstimatedBytes()
			* static_cast<uint64_t>(m_resources.sceneColorHistoryImages.size());
	}

	rhi::TextureHandle SceneResources::getShadowMapImage() const
	{
		return m_resources.shadowMapImage.image;
	}

	rhi::TextureViewHandle SceneResources::getShadowMapView() const
	{
		return m_resources.shadowMapView;
	}

	rhi::Extent2D SceneResources::getShadowMapExtent() const
	{
		return {kShadowMapSize, kShadowMapSize};
	}

	rhi::TextureHandle SceneResources::getDepthPyramidImage() const
	{
		return m_resources.depthPyramidImage.image;
	}

	rhi::TextureViewHandle SceneResources::getDepthPyramidMipView(uint32_t mipLevel) const
	{
		if (m_resources.depthPyramidMipViews.empty())
		{
			return {};
		}
		return m_resources.depthPyramidMipViews[std::min<uint32_t>(
			mipLevel, static_cast<uint32_t>(m_resources.depthPyramidMipViews.size() - 1))];
	}

	rhi::Extent2D SceneResources::getDepthPyramidExtent() const
	{
		return m_resources.depthPyramidExtent;
	}

	uint32_t SceneResources::getDepthPyramidMipCount() const
	{
		return m_resources.depthPyramidMipCount;
	}

	namespace
	{
		constexpr const char* kDefaultIBLEnvironmentPath = "resources/environment/lilienstein_4k.ktx2";
		[[nodiscard]] const char* formatDisplayName(rhi::TextureFormat format)
		{
			switch (format)
			{
			case rhi::TextureFormat::bgra8Unorm:   return "B8G8R8A8_UNORM";
			case rhi::TextureFormat::rgba8Unorm:   return "R8G8B8A8_UNORM";
			case rhi::TextureFormat::rgba8Srgb:    return "R8G8B8A8_SRGB";
			case rhi::TextureFormat::rgba16Sfloat: return "R16G16B16A16_SFLOAT";
			case rhi::TextureFormat::r11g11b10Ufloat: return "B10G11R11_UFLOAT";
			case rhi::TextureFormat::rg16Sfloat:   return "R16G16_SFLOAT";
			case rhi::TextureFormat::r16Sfloat:    return "R16_SFLOAT";
			case rhi::TextureFormat::d32Sfloat:    return "D32_SFLOAT";
			case rhi::TextureFormat::d24UnormS8:   return "D24_UNORM_S8_UINT";
			case rhi::TextureFormat::d32SfloatS8:  return "D32_SFLOAT_S8_UINT";
			case rhi::TextureFormat::d16Unorm:     return "D16_UNORM";
			case rhi::TextureFormat::undefined:    return "Undefined";
			default:                               return "Other";
			}
		}

		[[nodiscard]] bool tryAddU64(uint64_t left, uint64_t right, uint64_t& out) noexcept
		{
			if (right > std::numeric_limits<uint64_t>::max() - left)
			{
				return false;
			}
			out = left + right;
			return true;
		}

		[[nodiscard]] bool tryAlignUpU64(uint64_t value, uint64_t alignment, uint64_t& out) noexcept
		{
			const uint64_t safeAlignment = alignment == 0u ? 1u : alignment;
			if ((safeAlignment & (safeAlignment - 1u)) != 0u)
			{
				return false;
			}
			uint64_t rounded = 0;
			if (!tryAddU64(value, safeAlignment - 1u, rounded))
			{
				return false;
			}
			out = rounded & ~(safeAlignment - 1u);
			return true;
		}

		[[nodiscard]] uint32_t textureMipExtent(uint32_t extent, uint32_t mip) noexcept
		{
			return mip >= 32u ? 1u : std::max(extent >> mip, 1u);
		}

		[[nodiscard]] bool validateKtxTextureUpload(
			const Ktx2Loader::Ktx2Texture& texture,
			const rhi::TextureDesc& textureDesc,
			uint64_t sliceOffset,
			uint64_t stagingCapacity,
			std::string& outError)
		{
			const uint32_t mipLevels = textureDesc.mipLevels;
			const uint64_t sliceSize = static_cast<uint64_t>(texture.data.size());
			if (texture.mipOffsets.size() < mipLevels || texture.mipSizes.size() < mipLevels)
			{
				outError = "KTX mip tables do not cover every declared mip";
				return false;
			}
			for (uint32_t mip = 0u; mip < mipLevels; ++mip)
			{
				const uint64_t offset = texture.mipOffsets[mip];
				const uint64_t declaredBytes = texture.mipSizes[mip];
				if (declaredBytes == 0u || offset > sliceSize || declaredBytes > sliceSize - offset)
				{
					outError = "KTX mip range exceeds the decoded payload";
					return false;
				}
				const rhi::BufferTextureCopyDesc region{
					.bufferOffset = offset,
					.aspect = rhi::TextureAspect::color,
					.mipLevel = mip,
					.baseArrayLayer = 0u,
					.layerCount = 1u,
					.width = textureMipExtent(textureDesc.extent.width, mip),
					.height = textureMipExtent(textureDesc.extent.height, mip),
					.depth = 1u,
				};
				const TextureUploadValidationResult validation = validateTextureUploadRegion(
					textureDesc, region, sliceOffset, sliceSize, stagingCapacity);
				if (!validation.valid())
				{
					outError = std::string("KTX mip footprint validation failed: ") +
						textureUploadValidationErrorName(validation.error);
					return false;
				}
				if (validation.requiredBytes > declaredBytes)
				{
					outError = "KTX mip byte range is smaller than its exact format footprint";
					return false;
				}
			}
			return true;
		}

		[[nodiscard]] bool validateRawRgba8TextureUpload(
			const rhi::TextureDesc& textureDesc,
			uint64_t sourceBytes,
			uint64_t sliceOffset,
			uint64_t stagingCapacity,
			std::string& outError)
		{
			const rhi::BufferTextureCopyDesc region{
				.aspect = rhi::TextureAspect::color,
				.mipLevel = 0u,
				.baseArrayLayer = 0u,
				.layerCount = 1u,
				.width = textureDesc.extent.width,
				.height = textureDesc.extent.height,
				.depth = 1u,
			};
			const TextureUploadValidationResult validation = validateTextureUploadRegion(
				textureDesc, region, sliceOffset, sourceBytes, stagingCapacity);
			if (!validation.valid())
			{
				outError = std::string("raw RGBA8 footprint validation failed: ") +
					textureUploadValidationErrorName(validation.error);
				return false;
			}
			if (validation.requiredBytes != sourceBytes)
			{
				outError = "raw RGBA8 payload is not the exact decoded format footprint";
				return false;
			}
			return true;
		}

		[[nodiscard]] bool isUploadableGltfImage(const GltfImageData& imageData)
		{
			return (!imageData.pixels.empty() && imageData.width > 0 && imageData.height > 0)
				|| (imageData.isKtx2 && (!imageData.ktx2Data.empty() || !imageData.uri.empty()));
		}


		[[nodiscard]] bool tryLoadKtx2Texture(const GltfModel& model,
		                                      const GltfImageData& imageData,
		                                      Ktx2Loader& loader,
		                                      Ktx2Loader::Ktx2Texture& outTexture,
		                                      std::filesystem::path* outPath = nullptr)
		{
			if (imageData.isKtx2 && !imageData.ktx2Data.empty())
			{
				if (outPath != nullptr)
				{
					*outPath = imageData.uri.empty()
						           ? std::filesystem::path("<embedded KTX2>")
						           : std::filesystem::path(imageData.uri);
				}
				return loader.loadFromMemory(imageData.ktx2Data.data(), imageData.ktx2Data.size(), outTexture);
			}

			const std::filesystem::path sourceDirectory(model.sourceDirectory);
			const std::filesystem::path imagePath = imageData.isKtx2 && !imageData.uri.empty()
				                                        ? sourceDirectory / std::filesystem::path(imageData.uri)
				                                        : Ktx2Loader::buildSidecarPath(sourceDirectory, imageData.uri);
			if (outPath != nullptr)
			{
				*outPath = imagePath;
			}

			return !imagePath.empty() && std::filesystem::exists(imagePath) && loader.load(imagePath, outTexture);
		}

		[[nodiscard]] const GltfImageData* findRawImageFallback(const GltfModel& model, const GltfImageData& imageData)
		{
			if (!imageData.pixels.empty() && imageData.width > 0 && imageData.height > 0)
			{
				return &imageData;
			}

			if (imageData.fallbackImage >= 0 && static_cast<size_t>(imageData.fallbackImage) < model.images.size())
			{
				const GltfImageData& fallback = model.images[static_cast<size_t>(imageData.fallbackImage)];
				if (!fallback.pixels.empty() && fallback.width > 0 && fallback.height > 0)
				{
					return &fallback;
				}
			}

			return nullptr;
		}

		[[nodiscard]] uint64_t rawImageUploadBytes(const GltfModel& model, const GltfImageData& imageData)
		{
			const GltfImageData* rawImage = findRawImageFallback(model, imageData);
			return rawImage != nullptr ? static_cast<uint64_t>(rawImage->pixels.size()) : 0;
		}

		[[nodiscard]] uint64_t computeSelectedBatchUploadSize(const GltfModel& model,
		                                                      std::span<const uint32_t> textureIndices,
		                                                      std::span<const uint32_t> meshIndices)
		{
			uint64_t totalSize = 0;
			Ktx2Loader ktx2Loader;

			for (const uint32_t textureIndex : textureIndices)
			{
				if (textureIndex >= model.images.size() || !isUploadableGltfImage(model.images[textureIndex]))
				{
					continue;
				}

				const GltfImageData& imageData = model.images[textureIndex];
				Ktx2Loader::Ktx2Texture ktxTexture;
				const bool hasKtx2Sidecar = tryLoadKtx2Texture(model, imageData, ktx2Loader, ktxTexture);

				if (hasKtx2Sidecar)
				{
					totalSize += std::max(static_cast<uint64_t>(ktxTexture.data.size()),
					                      rawImageUploadBytes(model, imageData));
					totalSize += 16; // alignment padding for KTX allocations
				}
				else
				{
					totalSize += rawImageUploadBytes(model, imageData);
					totalSize += 4; // alignment padding for raw pixel allocations
				}
			}

			for (const uint32_t meshIndex : meshIndices)
			{
				if (meshIndex >= model.meshes.size())
				{
					continue;
				}

				const auto& meshData = model.meshes[meshIndex];
				if (meshData.positions.empty() || meshData.indices.empty())
				{
					continue;
				}

				const uint64_t vertexCount = static_cast<uint64_t>(meshData.positions.size() / 3);
				totalSize += vertexCount * 48ull;
				totalSize += static_cast<uint64_t>(meshData.indices.size()) * sizeof(uint32_t);
				totalSize += 8; // alignment padding for vertex (alignof(float)) + index (alignof(uint32_t)) allocations
			}

			return totalSize;
		}

		[[nodiscard]] uint64_t computeSelectedMeshUploadSize(const GltfModel& model,
		                                                     std::span<const uint32_t> meshIndices)
		{
			uint64_t totalSize = 0;

			for (const uint32_t meshIndex : meshIndices)
			{
				if (meshIndex >= model.meshes.size())
				{
					continue;
				}

				const auto& meshData = model.meshes[meshIndex];
				if (meshData.positions.empty() || meshData.indices.empty())
				{
					continue;
				}

				const uint64_t vertexCount = static_cast<uint64_t>(meshData.positions.size() / 3);
				totalSize += vertexCount * 48ull;
				totalSize += static_cast<uint64_t>(meshData.indices.size()) * sizeof(uint32_t);
				totalSize += 8;
			}

			return totalSize;
		}

		struct TextureUploadDiagnostics
		{
			uint32_t mipGenerationCount{0};
			uint32_t maxWidth{0};
			uint32_t maxHeight{0};
		};

		[[nodiscard]] TextureUploadDiagnostics gatherTextureUploadDiagnostics(const GltfModel& model,
		                                                                      std::span<const uint32_t> textureIndices)
		{
			TextureUploadDiagnostics diagnostics{};
			Ktx2Loader ktx2Loader;

			for (const uint32_t textureIndex : textureIndices)
			{
				if (textureIndex >= model.images.size() || !isUploadableGltfImage(model.images[textureIndex]))
				{
					continue;
				}

				const GltfImageData& imageData = model.images[textureIndex];
				diagnostics.maxWidth = std::max(diagnostics.maxWidth, static_cast<uint32_t>(imageData.width));
				diagnostics.maxHeight = std::max(diagnostics.maxHeight, static_cast<uint32_t>(imageData.height));

				Ktx2Loader::Ktx2Texture ktxTexture;
				const bool hasKtx2Sidecar = tryLoadKtx2Texture(model, imageData, ktx2Loader, ktxTexture);

				if (!hasKtx2Sidecar)
				{
					const uint32_t width = static_cast<uint32_t>(imageData.width);
					const uint32_t height = static_cast<uint32_t>(imageData.height);
					if (MipmapGenerator::calculateMipLevelCount(width, height) > 1u)
					{
						++diagnostics.mipGenerationCount;
					}
				}
			}

			return diagnostics;
		}

		[[nodiscard]] shaderio::DrawUniforms buildInstanceShadowDrawUniforms(const MeshRecord& mesh,
		                                                             const SceneUploadResult::SceneDrawRecord&
		                                                             drawRecord)
		{
			shaderio::DrawUniforms drawData = SceneAssetResources::buildShadowDrawUniforms(mesh);
			drawData.modelMatrix = drawRecord.worldTransform;
			drawData.prevModelMatrix = drawRecord.worldTransform;
			drawData.alphaMode = static_cast<int32_t>(drawRecord.alphaMode);
			drawData.alphaCutoff = drawRecord.alphaCutoff;
			return drawData;
		}

		void partitionShadowPackedMeshes(std::vector<ShadowPackedMesh>& meshes)
		{
			std::stable_partition(
				meshes.begin(), meshes.end(),
				[](const ShadowPackedMesh& mesh)
				{
					return mesh.drawData.alphaMode != shaderio::LAlphaMask;
				});
		}

		[[nodiscard]] glm::vec4 computeBoundsSphere(const MeshRecord& mesh, const glm::mat4& transform)
		{
			const std::array<glm::vec3, 8> corners{
				{
					{mesh.localBoundsMin.x, mesh.localBoundsMin.y, mesh.localBoundsMin.z},
					{mesh.localBoundsMax.x, mesh.localBoundsMin.y, mesh.localBoundsMin.z},
					{mesh.localBoundsMin.x, mesh.localBoundsMax.y, mesh.localBoundsMin.z},
					{mesh.localBoundsMax.x, mesh.localBoundsMax.y, mesh.localBoundsMin.z},
					{mesh.localBoundsMin.x, mesh.localBoundsMin.y, mesh.localBoundsMax.z},
					{mesh.localBoundsMax.x, mesh.localBoundsMin.y, mesh.localBoundsMax.z},
					{mesh.localBoundsMin.x, mesh.localBoundsMax.y, mesh.localBoundsMax.z},
					{mesh.localBoundsMax.x, mesh.localBoundsMax.y, mesh.localBoundsMax.z},
				}
			};

			glm::vec3 boundsMin(std::numeric_limits<float>::max());
			glm::vec3 boundsMax(std::numeric_limits<float>::lowest());
			for (const glm::vec3& corner : corners)
			{
				const glm::vec3 worldCorner = glm::vec3(transform * glm::vec4(corner, 1.0f));
				boundsMin = glm::min(boundsMin, worldCorner);
				boundsMax = glm::max(boundsMax, worldCorner);
			}

			const glm::vec3 center = 0.5f * (boundsMin + boundsMax);
			return glm::vec4(center, glm::length(boundsMax - center));
		}
	} // namespace

	static void destroyUploadBufferRecord(rhi::Device* device, UploadBufferRecord& buffer)
	{
		ASSERT(buffer.isNull() || !buffer.buffer.isNull(),
		       "UploadBufferRecord must be RHI-owned (native VMA records no longer exist)");
		if (!buffer.buffer.isNull() && device != nullptr)
		{
			device->destroyBuffer(buffer.buffer);
		}
		buffer = {};
	}

	static void destroyUploadBufferRecord(rhi::Device* device, const UploadBufferRecord& buffer)
	{
		if (buffer.isNull())
		{
			return;
		}
		ASSERT(!buffer.buffer.isNull(),
		       "UploadBufferRecord must be RHI-owned (native VMA records no longer exist)");
		if (device != nullptr)
		{
			device->destroyBuffer(buffer.buffer);
		}
	}


	SceneAssetResources::SceneAssetResources(RenderDevice& owner)
		: m_owner(owner), m_materials(std::make_unique<MaterialResources>())
	{
	}

	SceneAssetResources::~SceneAssetResources() = default;

	rhi::SamplerHandle SceneAssetResources::sampler() const { return m_materials->materialSamplerHandle; }
	void SceneAssetResources::destroySampler()
	{
		m_owner.getRHIDevice().destroySampler(m_materials->materialSamplerHandle);
		m_materials->materialSamplerHandle = {};
	}
	void SceneAssetResources::resetBindings() { m_materials->resetBindings(0); }
	rhi::ArgumentTableHandle SceneAssetResources::defaultTable() const { return m_materials->materialArgumentTable; }
	rhi::ArgumentTableHandle SceneAssetResources::table(uint32_t slot) const { return m_materials->materialArgumentTables[slot]; }
	bool SceneAssetResources::needsUpdate(uint32_t slot) const { return m_materials->needsUpdate(slot); }
	void SceneAssetResources::markUpdated(uint32_t slot) { m_materials->markUpdated(slot); }

	shaderio::DrawUniforms SceneAssetResources::buildShadowDrawUniforms(const MeshRecord& mesh)
	{
		shaderio::DrawUniforms drawData{};
		drawData.modelMatrix = mesh.transform;
		drawData.prevModelMatrix = mesh.transform;
		drawData.baseColorFactor = mesh.baseColorFactor;
		drawData.baseColorTextureIndex = mesh.baseColorTextureIndex;
		drawData.normalTextureIndex = mesh.normalTextureIndex;
		drawData.metallicRoughnessTextureIndex = mesh.metallicRoughnessTextureIndex;
		drawData.occlusionTextureIndex = mesh.occlusionTextureIndex;
		drawData.emissiveTextureIndex = mesh.emissiveTextureIndex;
		drawData.metallicFactor = mesh.metallicFactor;
		drawData.roughnessFactor = mesh.roughnessFactor;
		drawData.normalScale = mesh.normalScale;
		drawData.occlusionStrength = mesh.occlusionStrength;
		drawData.emissiveFactor = mesh.emissiveFactor;
		drawData.materialWorkflow = mesh.materialWorkflow;
		drawData.alphaMode = mesh.alphaMode;
		drawData.alphaCutoff = mesh.alphaCutoff;
		return drawData;
	}

	const auto* SceneAssetResources::tryGetTextureHot(TextureHandle handle) const
	{
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		const std::shared_ptr<RenderDevice::SceneTransactionResources> transaction =
			m_owner.loadPublishedSceneTransactionResources();
		if (transaction != nullptr)
		{
			for (const auto& entry : transaction->textures)
			{
				if (entry.handle == handle)
				{
					return &entry.record.hot;
				}
			}
		}
#endif
		const MaterialResources::TextureRecord* textureRecord = m_materials->texturePool.tryGet(handle);
		return textureRecord != nullptr ? &textureRecord->hot : nullptr;
	}

	const auto* SceneAssetResources::tryGetMaterial(MaterialHandle handle) const
	{
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		const std::shared_ptr<RenderDevice::SceneTransactionResources> transaction =
			m_owner.loadPublishedSceneTransactionResources();
		if (transaction != nullptr)
		{
			for (const auto& entry : transaction->materials)
			{
				if (entry.handle == handle)
				{
					return &entry.record;
				}
			}
		}
#endif
		return std::as_const(*m_materials).materialPool.tryGet(handle);
	}

	auto* SceneAssetResources::tryGetMaterial(MaterialHandle handle)
	{
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		const std::shared_ptr<RenderDevice::SceneTransactionResources> transaction =
			m_owner.loadPublishedSceneTransactionResources();
		if (transaction != nullptr)
		{
			for (auto& entry : transaction->materials)
			{
				if (entry.handle == handle)
				{
					return &entry.record;
				}
			}
		}
#endif
		return m_materials->materialPool.tryGet(handle);
	}

	const auto* SceneAssetResources::tryGetTextureCold(TextureHandle handle) const
	{
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		const std::shared_ptr<RenderDevice::SceneTransactionResources> transaction =
			m_owner.loadPublishedSceneTransactionResources();
		if (transaction != nullptr)
		{
			for (const auto& entry : transaction->textures)
			{
				if (entry.handle == handle)
				{
					return &entry.record.cold;
				}
			}
		}
#endif
		const MaterialResources::TextureRecord* textureRecord = m_materials->texturePool.tryGet(handle);
		return textureRecord != nullptr ? &textureRecord->cold : nullptr;
	}

	void SceneAssetResources::resetMaterials()
	{
		*m_materials = MaterialResources{};
		if (m_owner.m_backend == rhi::BackendType::d3d12)
		{
			// Frame-local tables and overlapping scene-transaction generations share
			// D3D12's 2048-entry shader-visible sampler heap. The table must still cover the
			// range the shader declares, because CreateGraphicsPipelineState rejects a root
			// signature whose descriptor range is shorter than the shader's array
			// (id 690 / E_INVALIDARG). Use the same capacity the shaders compile against.
			m_materials->maxTextures = shaderio::LMaterialTextureCapacity;
		}
		else if (m_owner.m_backend == rhi::BackendType::metal)
		{
			// Metal shader functions expose at most 128 read-only texture arguments.
			// A single shared sampler keeps this table below the independent sampler limit.
			m_materials->maxTextures = shaderio::LMetalMaterialTextureCapacity;
		}
	}

	void SceneAssetResources::createDefaults(rhi::CommandBuffer& rhiCmd)
	{
		constexpr std::array<uint8_t, 4> defaultWhitePixel{255, 255, 255, 255};
		constexpr std::array<uint8_t, 4> defaultNormalPixel{128, 128, 255, 255};
		const RenderDevice::UploadedImageHandles whiteFallbackImage = m_owner.uploadRawRgba8Image(
			rhiCmd, defaultWhitePixel, 1, 1, "DefaultWhiteMaterialTexture");
		const TextureHandle whiteFallbackTexture = m_materials->texturePool.emplace(MaterialResources::TextureRecord{
			.hot =
			{
				.runtimeKind = MaterialResources::TextureRuntimeKind::materialSampled,
				.sampledViewHandle = whiteFallbackImage.view,
			},
			.cold =
			{
				.ownedTexture = whiteFallbackImage.texture,
				.ownedTextureView = whiteFallbackImage.view,
				.sourceExtent = {whiteFallbackImage.width, whiteFallbackImage.height},
			},
		});

		const RenderDevice::UploadedImageHandles normalFallbackImage = m_owner.uploadRawRgba8Image(
			rhiCmd, defaultNormalPixel, 1, 1, "DefaultNormalMaterialTexture");
		const TextureHandle normalFallbackTexture = m_materials->texturePool.emplace(MaterialResources::TextureRecord{
			.hot =
			{
				.runtimeKind = MaterialResources::TextureRuntimeKind::materialSampled,
				.sampledViewHandle = normalFallbackImage.view,
			},
			.cold =
			{
				.ownedTexture = normalFallbackImage.texture,
				.ownedTextureView = normalFallbackImage.view,
				.sourceExtent = {normalFallbackImage.width, normalFallbackImage.height},
			},
		});

		m_materials->sampleMaterials[0] = m_materials->materialPool.emplace(MaterialResources::MaterialRecord{
			.sampledTexture = whiteFallbackTexture,
			.descriptorIndex = 0,
			.debugName = "default-white-material",
		});
		m_materials->sampleMaterials[1] = m_materials->materialPool.emplace(MaterialResources::MaterialRecord{
			.sampledTexture = normalFallbackTexture,
			.descriptorIndex = 1,
			.debugName = "default-normal-material",
		});
		m_owner.m_device.viewportTextureHandle = m_materials->texturePool.emplace(MaterialResources::TextureRecord{
			.hot =
			{
				.runtimeKind = MaterialResources::TextureRuntimeKind::outputTexture,
				.viewportAttachmentIndex = 0,
			},
		});
	}

	void SceneAssetResources::destroyMaterials()
	{
		std::vector<TextureHandle> texturesToDestroy;
		m_materials->texturePool.forEachActive(
			[&](TextureHandle handle, const MaterialResources::TextureRecord&)
			{
				texturesToDestroy.push_back(handle);
			});
		for (const TextureHandle handle : texturesToDestroy)
		{
			const MaterialResources::TextureColdData* textureCold = tryGetTextureCold(handle);
			if (textureCold != nullptr)
			{
				if (!textureCold->ownedTextureView.isNull())
				{
					m_owner.getRHIDevice().destroyTextureView(textureCold->ownedTextureView);
				}
				if (!textureCold->ownedTexture.isNull())
				{
					m_owner.getRHIDevice().destroyTexture(textureCold->ownedTexture);
				}
			}
			m_materials->texturePool.destroy(handle);
		}

		std::vector<MaterialHandle> materialsToDestroy;
		m_materials->materialPool.forEachActive(
			[&](MaterialHandle handle, const MaterialResources::MaterialRecord&)
			{
				materialsToDestroy.push_back(handle);
			});
		for (const MaterialHandle handle : materialsToDestroy)
		{
			m_materials->materialPool.destroy(handle);
		}
	}

	void SceneAssetResources::initMeshBinding()
	{
		if (m_owner.m_resourceBinding.mesh != nullptr)
		{
			m_owner.m_resourceBinding.mesh->init(m_owner.m_runtime.devicePtr(), m_owner.m_device.staticBufferUploadPolicy);
		}
	}

	void SceneAssetResources::destroyMeshBinding()
	{
		if (m_owner.m_resourceBinding.mesh != nullptr)
		{
			m_owner.m_resourceBinding.mesh->deinit();
		}
	}

	void SceneAssetResources::createMaterialArgumentTable()
	{
		// Create per-frame material bind groups early - needed for pipeline layout creation
		const auto layoutEntries = m_materials->buildLayout(m_owner.m_backend == rhi::BackendType::metal);
		const uint32_t frameCount = std::max<uint32_t>(1u, m_owner.getFrameResourceCount());
		m_materials->resetBindings(frameCount);

		const rhi::ArgumentLayoutHandle materialLayout = m_owner.createArgumentLayoutFromBindings(
			layoutEntries, "material-texture-bind-group");
		for (uint32_t frameIndex = 0; frameIndex < frameCount; ++frameIndex)
		{
			m_materials->materialArgumentTables.push_back(m_owner.createArgumentTable(ArgumentTableDesc{
				.slot = ArgumentSlot::material,
				.layout = materialLayout,
				.table = m_owner.getRHIDevice().createArgumentTable(rhi::ArgumentTableCreateDesc{.layout = materialLayout, .lifetime = rhi::ArgumentTableLifetime::persistent}),
				.primaryLogicalIndex = kMaterialBindlessTexturesIndex,
				.debugName = "material-texture-bind-group",
			}));
		}

		m_materials->materialArgumentTable =
			m_materials->materialArgumentTables.empty()
				? rhi::ArgumentTableHandle{}
				: m_materials->materialArgumentTables.front();
	}

	void SceneAssetResources::ensureMaterialTables()
	{
		if (m_materials->materialArgumentTables.size() < m_owner.getFrameResourceCount())
		{
			const auto layoutEntries = m_materials->buildLayout(m_owner.m_backend == rhi::BackendType::metal);
			const size_t existingCount = m_materials->materialArgumentTables.size();
			m_materials->reserveTables(m_owner.getFrameResourceCount());
			const rhi::ArgumentLayoutHandle materialLayout = m_owner.createArgumentLayoutFromBindings(
				layoutEntries, "material-texture-bind-group");
			for (size_t frameIndex = existingCount; frameIndex < m_owner.getFrameResourceCount(); ++frameIndex)
			{
				m_materials->materialArgumentTables.push_back(m_owner.createArgumentTable(ArgumentTableDesc{
					.slot = ArgumentSlot::material,
					.layout = materialLayout,
					.table = m_owner.getRHIDevice().createArgumentTable(rhi::ArgumentTableCreateDesc{.layout = materialLayout, .lifetime = rhi::ArgumentTableLifetime::persistent}),
					.primaryLogicalIndex = kMaterialBindlessTexturesIndex,
					.debugName = "material-texture-bind-group",
				}));
			}
		}
	}

	void SceneAssetResources::initializeBindings()
	{
		// Wave 8: shared material sampler for combinedImageSampler ArgumentWrites, created once
		// through the RHI (linear mag/min/mip, repeat, full LOD range).
		if (m_materials->materialSamplerHandle.isNull())
		{
			m_materials->materialSamplerHandle = m_owner.getRHIDevice().createSampler(rhi::SamplerDesc{
				.magFilter = rhi::Filter::linear,
				.minFilter = rhi::Filter::linear,
				.mipmapMode = rhi::MipmapMode::linear,
				.addressModeU = rhi::AddressMode::repeat,
				.addressModeV = rhi::AddressMode::repeat,
				.addressModeW = rhi::AddressMode::repeat,
				// maxLod stays at the SamplerDesc default (1000.0f = full LOD range).
				.debugName = "MaterialSampler",
			});
		}

		// Demo material slots: Metal binds the textures and one shared sampler
		// separately; Vulkan and D3D12 retain their combined descriptor contract.
		const bool useSeparateSamplerBinding = m_owner.m_backend == rhi::BackendType::metal;
		for (uint32_t slot = 0; slot < RenderDevice::kDemoMaterialSlotCount; ++slot)
		{
			const MaterialHandle materialHandle = m_materials->sampleMaterials[slot];
			const MaterialResources::MaterialRecord* material = tryGetMaterial(materialHandle);
			ASSERT(material != nullptr, "Sample material handle must resolve to an active pool entry");
			ASSERT(material->descriptorIndex < RenderDevice::kDemoMaterialSlotCount,
			       "Sample material descriptor index must stay in [0, kDemoMaterialSlotCount)");

			const MaterialResources::TextureHotData* textureHot = tryGetTextureHot(material->sampledTexture);
			ASSERT(textureHot != nullptr, "Material texture handle must resolve to an active pool entry");
			ASSERT(textureHot->runtimeKind == MaterialResources::TextureRuntimeKind::materialSampled,
			       "Material descriptor writes require material-sampled textures");

			m_materials->setTexture(material->descriptorIndex, textureHot->sampledViewHandle);
		}
		const auto materialWrites = m_materials->buildWrites({}, useSeparateSamplerBinding);
		for (uint32_t frameIndex = 0; frameIndex < m_materials->materialArgumentTables.size(); ++frameIndex)
		{
			m_owner.updateArgumentTable(m_materials->materialArgumentTables[frameIndex], materialWrites.data(),
			                    static_cast<uint32_t>(materialWrites.size()));
			m_materials->markUpdated(frameIndex);
		}
	}

	rhi::ArgumentTableHandle SceneAssetResources::getCurrentMaterialArgumentTable() const
	{
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		const std::shared_ptr<RenderDevice::SceneTransactionResources> transaction =
			m_owner.loadPublishedSceneTransactionResources();
		if (transaction != nullptr && !transaction->descriptorTable.isNull())
		{
			return transaction->descriptorTable;
		}
#endif
		if (m_materials->materialArgumentTables.empty())
		{
			return m_materials->materialArgumentTable;
		}

		uint32_t frameIndex = 0;
		if (m_owner.m_runtime.frameScheduler.frameCount() != 0)
		{
			frameIndex = m_owner.m_runtime.frameScheduler.currentFrameIndex();
		}
		if (frameIndex >= m_materials->materialArgumentTables.size())
		{
			return m_materials->materialArgumentTables.front();
		}
		return m_materials->materialArgumentTables[frameIndex];
	}

#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
	bool SceneAssetResources::isMaterialHandleLive(MaterialHandle handle) const noexcept
	{
		return tryGetMaterial(handle) != nullptr;
	}

	const MeshRecord* SceneAssetResources::tryGetSceneTransactionMesh(MeshHandle handle) const noexcept
	{
		const std::shared_ptr<RenderDevice::SceneTransactionResources> transaction =
			m_owner.loadPublishedSceneTransactionResources();
		if (transaction == nullptr)
		{
			return nullptr;
		}
		for (const auto& entry : transaction->meshes)
		{
			if (entry.handle == handle)
			{
				return &entry.record;
			}
		}
		return nullptr;
	}

	bool SceneAssetResources::updateMaterialParameters(
		MaterialHandle handle,
		const editor::SceneMaterialParametersValue& parameters) noexcept
	{
		MaterialResources::MaterialRecord* material = tryGetMaterial(handle);
		if (material == nullptr)
		{
			return false;
		}
		material->baseColorFactor = glm::vec4(
			static_cast<float>(parameters.baseColorFactor[0]),
			static_cast<float>(parameters.baseColorFactor[1]),
			static_cast<float>(parameters.baseColorFactor[2]),
			static_cast<float>(parameters.baseColorFactor[3]));
		material->metallicFactor = static_cast<float>(parameters.metallicFactor);
		material->roughnessFactor = static_cast<float>(parameters.roughnessFactor);
		material->emissiveFactor = glm::vec3(
			static_cast<float>(parameters.emissiveFactor[0]),
			static_cast<float>(parameters.emissiveFactor[1]),
			static_cast<float>(parameters.emissiveFactor[2]));
		material->alphaCutoff = static_cast<float>(parameters.alphaCutoff);
		material->alphaMode = static_cast<int32_t>(parameters.alphaMode);
		material->doubleSided = parameters.doubleSided;
		return true;
	}

	bool SceneAssetResources::updateMaterialTextureBinding(
		MaterialHandle handle,
		editor::SceneTextureSemantic semantic,
		TextureHandle texture) noexcept
	{
		MaterialResources::MaterialRecord* material = tryGetMaterial(handle);
		if (material == nullptr ||
			(!texture.isNull() && tryGetTextureHot(texture) == nullptr))
		{
			return false;
		}

		switch (semantic)
		{
		case editor::SceneTextureSemantic::BaseColor:
			material->baseColorTexture = texture;
			material->sampledTexture = texture;
			break;
		case editor::SceneTextureSemantic::MetallicRoughness:
			material->metallicRoughnessTexture = texture;
			break;
		case editor::SceneTextureSemantic::Normal:
			material->normalTexture = texture;
			break;
		case editor::SceneTextureSemantic::Occlusion:
			material->occlusionTexture = texture;
			break;
		case editor::SceneTextureSemantic::Emissive:
			material->emissiveTexture = texture;
			break;
		}
		const std::shared_ptr<RenderDevice::SceneTransactionResources> transaction =
			m_owner.loadPublishedSceneTransactionResources();
		if (transaction != nullptr)
		{
			++transaction->descriptorGeneration;
		}
		else
		{
			m_materials->markDescriptorsDirty();
		}
		return true;
	}

#endif

	GltfUploadResult SceneAssetResources::uploadGltfModel(const GltfModel& model, rhi::CommandBuffer& cmd)
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.UploadGltfModel");
		GltfUploadResult result;
		initializeGltfUploadResult(model, result);

		std::vector<uint32_t> textureIndices(model.images.size());
		std::vector<uint32_t> materialIndices(model.materials.size());
		std::vector<uint32_t> meshIndices(model.meshes.size());
		std::iota(textureIndices.begin(), textureIndices.end(), 0u);
		std::iota(materialIndices.begin(), materialIndices.end(), 0u);
		std::iota(meshIndices.begin(), meshIndices.end(), 0u);

		uploadGltfModelBatch(model, textureIndices, materialIndices, meshIndices, result, cmd);
		return result;
	}

	SceneUploadResult SceneAssetResources::commitSceneUploadPlan(const SceneAsset& asset, const SceneUploadPlan& plan,
	                                                      rhi::CommandBuffer& cmd)
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.CommitSceneUploadPlan");
		const SceneUploadPlanValidationResult validation =
			SceneUploadPlanner::validate(makeSceneAssetView(asset), plan);
		ASSERT(validation.valid, "SceneUploadPlan validation failed before GPU commit");

		SceneUploadResult result{};
		result.meshes.resize(asset.meshes.size(), kNullMeshHandle);
		result.materials.resize(asset.materials.size(), kNullMaterialHandle);
		result.textures.resize(asset.textures.size(), kNullTextureHandle);

		struct PreparedSceneTextureUpload
		{
			const TextureUploadPlan* plan{nullptr};
			rhi::TextureDesc textureDesc{};
			Ktx2Loader::Ktx2Texture ktx{};
			const uint8_t* source{nullptr};
			size_t sourceSize{0u};
			uint64_t alignment{1u};
			uint64_t sliceOffset{0u};
			bool isKtx{false};
		};
		std::vector<PreparedSceneTextureUpload> preparedTextureUploads;
		preparedTextureUploads.reserve(plan.textures.size());
		uint64_t estimatedTextureUploadBytes = 0;
		uint64_t estimatedVertexUploadBytes = 0;
		uint64_t estimatedIndexUploadBytes = 0;
		for (const TextureUploadPlan& texturePlan : plan.textures)
		{
			if (texturePlan.textureIndex >= asset.textures.size())
			{
				LOGE("Rejecting SceneAsset texture upload before RHI effects: texture index is out of range");
				return result;
			}
			const SceneTexture& texture = asset.textures[texturePlan.textureIndex];
			if (texturePlan.payloadByteSize == 0u ||
				texturePlan.payloadSrcOffset > asset.texturePayload.size() ||
				texturePlan.payloadByteSize > asset.texturePayload.size() - texturePlan.payloadSrcOffset ||
				texturePlan.payloadSrcOffset != texture.payloadOffset ||
				texturePlan.payloadByteSize != texture.payloadSize)
			{
				LOGE("Rejecting SceneAsset texture upload before RHI effects: texture %u payload range is invalid",
				     texturePlan.textureIndex);
				return result;
			}

			PreparedSceneTextureUpload prepared{};
			prepared.plan = &texturePlan;
			prepared.source = asset.texturePayload.data() + texturePlan.payloadSrcOffset;
			prepared.sourceSize = static_cast<size_t>(texturePlan.payloadByteSize);
			prepared.isKtx = texturePlan.payloadKind == TexturePayloadKind::Ktx2Container;
			prepared.alignment = prepared.isKtx ? 16u : 4u;
			if (prepared.isKtx != texture.isKtx2)
			{
				LOGE("Rejecting SceneAsset texture upload before RHI effects: texture %u payload kind is inconsistent",
				     texturePlan.textureIndex);
				return result;
			}

			if (prepared.isKtx)
			{
				const Ktx2ContainerValidationResult containerValidation =
					validateKtx2ContainerRanges(std::span<const uint8_t>{
						prepared.source, prepared.sourceSize});
				if (!containerValidation.valid())
				{
					LOGE("Rejecting SceneAsset KTX texture %u before RHI effects: container-%s",
					     texturePlan.textureIndex,
					     ktx2ContainerValidationErrorName(containerValidation.error));
					return result;
				}
				Ktx2Loader loader;
				if (!loader.loadFromMemory(prepared.source, prepared.sourceSize, prepared.ktx))
				{
					LOGE("Rejecting SceneAsset KTX texture %u before RHI effects: %s",
					     texturePlan.textureIndex, loader.getLastError().c_str());
					return result;
				}
				prepared.source = prepared.ktx.data.data();
				prepared.sourceSize = prepared.ktx.data.size();
				prepared.textureDesc = {
					.dimension = rhi::TextureDimension::e2D,
					.format = prepared.ktx.format,
					.usage = rhi::TextureUsageFlags::sampled | rhi::TextureUsageFlags::transferDst,
					.extent = {prepared.ktx.width, prepared.ktx.height, 1u},
					.mipLevels = std::max(prepared.ktx.mipLevels, 1u),
					.arrayLayers = 1u,
					.debugName = "SceneAssetTexture",
				};
				if (!m_owner.getRHIDevice().isFormatSupported(
						prepared.ktx.format, rhi::FormatFeatureFlag::sampledImage))
				{
					LOGE("Rejecting SceneAsset KTX texture %u before RHI effects: unsupported format %s",
					     texturePlan.textureIndex, formatDisplayName(prepared.ktx.format));
					return result;
				}
			}
			else
			{
				if ((texturePlan.format != rhi::TextureFormat::rgba8Unorm &&
					 texturePlan.format != rhi::TextureFormat::rgba8Srgb) ||
					texturePlan.format != texture.format ||
					texturePlan.width != texture.width || texturePlan.height != texture.height ||
					texturePlan.mipLevels != 1u || texture.mipLevels != 1u)
				{
					LOGE("Rejecting SceneAsset raw texture %u before RHI effects: raw payload is not one RGBA8 mip",
					     texturePlan.textureIndex);
					return result;
				}
				prepared.textureDesc = {
					.dimension = rhi::TextureDimension::e2D,
					.format = texturePlan.format,
					.usage = rhi::TextureUsageFlags::sampled | rhi::TextureUsageFlags::transferDst,
					.extent = {texturePlan.width, texturePlan.height, 1u},
					.mipLevels = 1u,
					.arrayLayers = 1u,
					.debugName = "SceneAssetTexture",
				};
			}

			uint64_t sliceEnd = 0;
			if (!tryAlignUpU64(estimatedTextureUploadBytes, prepared.alignment, prepared.sliceOffset) ||
				!tryAddU64(prepared.sliceOffset, prepared.sourceSize, sliceEnd))
			{
				LOGE("Rejecting SceneAsset texture upload before RHI effects: aggregate staging layout overflow");
				return result;
			}
			std::string footprintError;
			const bool footprintValid = prepared.isKtx
				? validateKtxTextureUpload(
					prepared.ktx, prepared.textureDesc, prepared.sliceOffset, sliceEnd, footprintError)
				: validateRawRgba8TextureUpload(
					prepared.textureDesc, prepared.sourceSize, prepared.sliceOffset, sliceEnd, footprintError);
			if (!footprintValid)
			{
				LOGE("Rejecting SceneAsset texture %u before RHI effects: %s",
				     texturePlan.textureIndex, footprintError.c_str());
				return result;
			}
			estimatedTextureUploadBytes = sliceEnd;
			preparedTextureUploads.push_back(std::move(prepared));
		}
		for (const MeshUploadPlan& meshPlan : plan.meshes)
		{
			estimatedVertexUploadBytes += meshPlan.vertexByteSize;
			estimatedIndexUploadBytes += meshPlan.indexByteSize;
			// An asset built with buildMeshLod carries a derived LOD index chain per mesh.
			// The mesh storage stages those levels right after the source indices in the same batch
			// context, so leaving them out under-sizes the staging buffer and aborts the upload.
			if (meshPlan.meshIndex < asset.meshLodPayloads.size())
			{
				estimatedIndexUploadBytes +=
					static_cast<uint64_t>(asset.meshLodPayloads[meshPlan.meshIndex].indexData.size())
					* sizeof(uint32_t);
			}
		}

		struct PendingTextureUploadState
		{
			rhi::TextureHandle texture{};
			uint32_t mipLevels{1};
		};

		BatchUploadContext textureBatchUpload;
		textureBatchUpload.init(m_owner.getRHIDevice(), static_cast<uint64_t>(estimatedTextureUploadBytes));
		std::vector<PendingTextureUploadState> textureUploadStates;
		BatchUploadContext meshBatchUpload;
		meshBatchUpload.init(m_owner.getRHIDevice(),
		                     static_cast<uint64_t>(estimatedVertexUploadBytes + estimatedIndexUploadBytes));
		ASSERT(m_owner.m_resourceBinding.mesh != nullptr,
		       "RenderDevice::commitSceneUploadPlan requires an installed mesh resource binding");
		m_owner.m_resourceBinding.mesh->reserve(estimatedVertexUploadBytes, estimatedIndexUploadBytes, cmd);

		for (PreparedSceneTextureUpload& prepared : preparedTextureUploads)
		{
			const TextureUploadPlan& texturePlan = *prepared.plan;
			if (!result.textures[texturePlan.textureIndex].isNull())
			{
				continue;
			}
			const rhi::TextureFormat rhiFormat = prepared.textureDesc.format;
			const uint32_t width = prepared.textureDesc.extent.width;
			const uint32_t height = prepared.textureDesc.extent.height;
			const uint32_t mipLevels = prepared.textureDesc.mipLevels;
			const rhi::TextureHandle imageHandle = m_owner.getRHIDevice().createTexture(prepared.textureDesc);
			const rhi::TextureSubresourceRange imageRange{
				.aspect = rhi::TextureAspect::color,
				.baseMipLevel = 0,
				.levelCount = mipLevels,
				.baseArrayLayer = 0,
				.layerCount = 1,
			};
			const rhi::TextureBarrier uploadBeginBarrier{
				.texture = imageHandle,
				.before = rhi::ResourceState::Undefined,
				.after = rhi::ResourceState::TransferDst,
				.range = imageRange,
			};
			cmd.resourceBarrier(std::span{&uploadBeginBarrier, 1}, {});
			textureUploadStates.push_back(PendingTextureUploadState{.texture = imageHandle, .mipLevels = mipLevels});

			const BatchUploadContext::Slice slice = textureBatchUpload.allocate(
				prepared.sourceSize, prepared.alignment);
			ASSERT(slice.offset == prepared.sliceOffset,
			       "SceneAsset texture staging layout changed after preflight");
			std::memcpy(slice.cpuPtr, prepared.source, prepared.sourceSize);
			if (prepared.isKtx)
			{
				for (uint32_t mip = 0; mip < mipLevels; ++mip)
				{
					const rhi::BufferTextureCopyDesc region{
						.bufferOffset = prepared.ktx.mipOffsets[mip],
						.texture = imageHandle,
						.aspect = rhi::TextureAspect::color,
						.mipLevel = mip,
						.baseArrayLayer = 0,
						.layerCount = 1,
						.width = textureMipExtent(width, mip),
						.height = textureMipExtent(height, mip),
						.depth = 1,
					};
					const TextureUploadValidationResult recorded = textureBatchUpload.recordTextureUpload(
						slice, imageHandle, prepared.textureDesc, region);
					ASSERT(recorded.valid(), "Preflighted SceneAsset KTX mip changed before command recording");
				}
			}
			else
			{
				const TextureUploadValidationResult recorded = textureBatchUpload.recordTextureUpload(
					slice,
					imageHandle,
					prepared.textureDesc,
					rhi::BufferTextureCopyDesc{
						.texture = imageHandle,
						.aspect = rhi::TextureAspect::color,
						.mipLevel = 0,
						.baseArrayLayer = 0,
						.layerCount = 1,
						.width = width,
						.height = height,
						.depth = 1,
					});
				ASSERT(recorded.valid(), "Preflighted SceneAsset RGBA8 upload changed before command recording");
			}

			const rhi::TextureViewHandle imageViewHandle = m_owner.getRHIDevice().createTextureView(rhi::TextureViewCreateDesc{
				.image = imageHandle,
				.format = rhiFormat,
				.viewType = rhi::ImageViewType::e2D,
				.aspect = rhi::TextureAspect::color,
				.levelCount = mipLevels,
				.layerCount = 1,
			});

			result.textures[texturePlan.textureIndex] = m_materials->texturePool.emplace(
				MaterialResources::TextureRecord{
					.hot = {
						.runtimeKind = MaterialResources::TextureRuntimeKind::materialSampled,
						.sampledViewHandle = imageViewHandle,
					},
					.cold = {
						.ownedTexture = imageHandle,
						.ownedTextureView = imageViewHandle,
						.sourceExtent = {width, height},
						.mipLevels = mipLevels,
					},
				});
		}

		for (const MaterialCreatePlan& materialPlan : plan.materials)
		{
			if (materialPlan.materialIndex >= asset.materials.size() || !result.materials[materialPlan.materialIndex].
				isNull())
			{
				continue;
			}

			MaterialResources::MaterialRecord record;
			if (materialPlan.baseColorTexture >= 0 && static_cast<size_t>(materialPlan.baseColorTexture) < result.
				textures.size())
			{
				record.baseColorTexture = result.textures[materialPlan.baseColorTexture];
				record.sampledTexture = record.baseColorTexture;
			}
			if (materialPlan.metallicRoughnessTexture >= 0 && static_cast<size_t>(materialPlan.metallicRoughnessTexture)
				< result.textures.size())
			{
				record.metallicRoughnessTexture = result.textures[materialPlan.metallicRoughnessTexture];
			}
			if (materialPlan.normalTexture >= 0 && static_cast<size_t>(materialPlan.normalTexture) < result.textures.
				size())
			{
				record.normalTexture = result.textures[materialPlan.normalTexture];
			}
			if (materialPlan.occlusionTexture >= 0 && static_cast<size_t>(materialPlan.occlusionTexture) < result.
				textures.size())
			{
				record.occlusionTexture = result.textures[materialPlan.occlusionTexture];
			}
			if (materialPlan.emissiveTexture >= 0 && static_cast<size_t>(materialPlan.emissiveTexture) < result.textures
				.size())
			{
				record.emissiveTexture = result.textures[materialPlan.emissiveTexture];
			}

			record.baseColorFactor = materialPlan.baseColorFactor;
			record.metallicFactor = materialPlan.metallicFactor;
			record.roughnessFactor = materialPlan.roughnessFactor;
			record.normalScale = materialPlan.normalScale;
			record.occlusionStrength = materialPlan.occlusionStrength;
			record.emissiveFactor = materialPlan.emissiveFactor;
			record.alphaMode = materialPlan.alphaMode;
			record.alphaCutoff = materialPlan.alphaCutoff;
			record.doubleSided = materialPlan.doubleSided;
			record.descriptorIndex = static_cast<rhi::ResourceIndex>(materialPlan.materialIndex);
			record.debugName = asset.materials[materialPlan.materialIndex].name.empty()
				                   ? "scene-material"
				                   : asset.materials[materialPlan.materialIndex].name.c_str();

			result.materials[materialPlan.materialIndex] = m_materials->materialPool.emplace(std::move(record));
		}

		for (const MeshUploadPlan& meshPlan : plan.meshes)
		{
			if (meshPlan.meshIndex >= asset.meshes.size() || !result.meshes[meshPlan.meshIndex].isNull())
			{
				continue;
			}

			const SceneMesh& mesh = asset.meshes[meshPlan.meshIndex];
			if (meshPlan.vertexSrcOffset + meshPlan.vertexByteSize > asset.vertexPayload.size()
				|| meshPlan.indexSrcOffset + meshPlan.indexByteSize > asset.indexPayload.size())
			{
				continue;
			}

			const uint8_t* vertexBegin = asset.vertexPayload.data() + meshPlan.vertexSrcOffset;
			const uint32_t* indexBegin = reinterpret_cast<const uint32_t*>(asset.indexPayload.data() + meshPlan.
				indexSrcOffset);
			// Derived LOD indices for this mesh, when the asset carries a chain.
			std::span<const uint32_t> derivedIndices{};
			if (meshPlan.meshIndex < asset.meshLodPayloads.size())
			{
				const SceneAsset::MeshLodPayload& lodPayload = asset.meshLodPayloads[meshPlan.meshIndex];
				if (!lodPayload.indexData.empty())
				{
					derivedIndices = std::span<const uint32_t>(lodPayload.indexData.data(),
					                                           lodPayload.indexData.size());
				}
			}

			SceneMeshData sceneMeshData{
				.interleavedVertexData = std::span<const uint8_t>(vertexBegin,
				                                                  static_cast<size_t>(meshPlan.vertexByteSize)),
				.vertexCount = meshPlan.vertexCount,
				.indices = std::span<const uint32_t>(indexBegin, meshPlan.indexCount),
				.derivedIndices = derivedIndices,
				.transform = mesh.exportTransform,
				.materialIndex = static_cast<int32_t>(mesh.materialIndex),
			};

			MeshHandle meshHandle = m_owner.m_resourceBinding.mesh->uploadMesh(sceneMeshData, cmd, &meshBatchUpload);
			if (meshHandle.isNull())
			{
				continue;
			}

			result.meshes[meshPlan.meshIndex] = meshHandle;

			const SceneMaterial* material = mesh.materialIndex < asset.materials.size()
				                                ? &asset.materials[mesh.materialIndex]
				                                : nullptr;
			if (material != nullptr)
			{
				m_owner.m_resourceBinding.mesh->setMeshAlphaMode(meshHandle, material->alphaMode, material->alphaCutoff);
				m_owner.m_resourceBinding.mesh->setMeshMaterialData(meshHandle,
				                               material->baseColorFactor,
				                               material->baseColorTexture >= 0
					                               ? static_cast<int32_t>(RenderDevice::getGltfTextureBaseIndex() + material->
						                               baseColorTexture)
					                               : -1,
				                               material->normalTexture >= 0
					                               ? static_cast<int32_t>(RenderDevice::getGltfTextureBaseIndex() + material->
						                               normalTexture)
					                               : -1,
				                               material->metallicRoughnessTexture >= 0
					                               ? static_cast<int32_t>(RenderDevice::getGltfTextureBaseIndex() + material->
						                               metallicRoughnessTexture)
					                               : -1,
				                               material->occlusionTexture >= 0
					                               ? static_cast<int32_t>(RenderDevice::getGltfTextureBaseIndex() + material->
						                               occlusionTexture)
					                               : -1,
				                               material->emissiveTexture >= 0
					                               ? static_cast<int32_t>(RenderDevice::getGltfTextureBaseIndex() + material->
						                               emissiveTexture)
					                               : -1,
				                               material->metallicFactor,
				                               material->roughnessFactor,
				                               material->normalScale,
				                               material->occlusionStrength,
				                               glm::vec4(material->emissiveFactor, 0.0f),
				                               material->materialWorkflow);

				if (material->alphaMode == shaderio::LAlphaOpaque)
				{
					result.opaqueMeshIndices.push_back(meshPlan.meshIndex);
					result.shadowCasterIndices.push_back(meshPlan.meshIndex);
				}
				else if (material->alphaMode == shaderio::LAlphaMask)
				{
					result.alphaTestMeshIndices.push_back(meshPlan.meshIndex);
					result.shadowCasterIndices.push_back(meshPlan.meshIndex);
				}
				else
				{
					result.transparentMeshIndices.push_back(meshPlan.meshIndex);
				}
			}
			else
			{
				result.opaqueMeshIndices.push_back(meshPlan.meshIndex);
				result.shadowCasterIndices.push_back(meshPlan.meshIndex);
			}
		}

		result.instanceToDrawRecord.assign(plan.instances.instances.size(), UINT32_MAX);
		result.drawCommandToDrawRecord.assign(plan.drawCommands.size(), UINT32_MAX);
		result.drawRecords.reserve(plan.drawCommands.empty()
			                           ? plan.instances.instances.size()
			                           : plan.drawCommands.size());

		auto appendDrawRecord = [&](uint32_t instanceIndex,
		                            uint32_t meshIndex,
		                            uint32_t materialIndex,
		                            const glm::mat4& worldTransform,
		                            SceneDrawBucket bucket,
		                            const glm::vec4& boundsSphere) -> uint32_t
		{
			if (meshIndex >= result.meshes.size())
			{
				return UINT32_MAX;
			}

			const MeshHandle meshHandle = result.meshes[meshIndex];
			if (meshHandle.isNull())
			{
				return UINT32_MAX;
			}

			MaterialHandle materialHandle = kNullMaterialHandle;
			if (materialIndex < result.materials.size())
			{
				materialHandle = result.materials[materialIndex];
			}

			const uint32_t alphaMode = bucket == SceneDrawBucket::Transparent
				                           ? shaderio::LAlphaBlend
				                           : (bucket == SceneDrawBucket::AlphaMask
					                              ? shaderio::LAlphaMask
					                              : shaderio::LAlphaOpaque);
			float alphaCutoff = 0.5f;
			if (materialIndex < asset.materials.size())
			{
				alphaCutoff = asset.materials[materialIndex].alphaCutoff;
			}

			const uint32_t drawRecordIndex = static_cast<uint32_t>(result.drawRecords.size());
			result.drawRecords.push_back(SceneUploadResult::SceneDrawRecord{
				.instanceIndex = instanceIndex,
				.meshIndex = meshIndex,
				.materialIndex = materialIndex,
				.meshHandle = meshHandle,
				.materialHandle = materialHandle,
				.worldTransform = worldTransform,
				.boundsSphere = boundsSphere,
				.alphaMode = alphaMode,
				.alphaCutoff = alphaCutoff,
			});
			result.drawMeshHandles.push_back(meshHandle);
			if (bucket == SceneDrawBucket::Transparent)
			{
				result.transparentDrawIndices.push_back(drawRecordIndex);
				result.transparentDrawDistances.push_back(0.0f);
			}
			else if (bucket == SceneDrawBucket::AlphaMask)
			{
				result.shadowCasterDrawIndices.push_back(drawRecordIndex);
				result.alphaTestDrawIndices.push_back(drawRecordIndex);
			}
			else
			{
				result.shadowCasterDrawIndices.push_back(drawRecordIndex);
				result.opaqueDrawIndices.push_back(drawRecordIndex);
			}
			return drawRecordIndex;
		};

		if (!plan.drawCommands.empty())
		{
			for (uint32_t commandIndex = 0; commandIndex < static_cast<uint32_t>(plan.drawCommands.size()); ++
			     commandIndex)
			{
				const DrawCommandBuildPlan& command = plan.drawCommands[commandIndex];
				if (command.instanceIndex >= plan.instances.instances.size())
				{
					continue;
				}

				const SceneDrawInstance& instance = plan.instances.instances[command.instanceIndex];
				glm::vec4 boundsSphere(0.0f);
				for (const InstanceCullRecord& cullRecord : plan.cullRecords)
				{
					if (cullRecord.instanceIndex == command.instanceIndex)
					{
						boundsSphere = cullRecord.boundingSphere;
						break;
					}
				}

				const uint32_t drawRecordIndex = appendDrawRecord(command.instanceIndex,
				                                                  command.meshIndex,
				                                                  command.materialIndex,
				                                                  instance.worldTransform,
				                                                  command.bucket,
				                                                  boundsSphere);
				if (drawRecordIndex == UINT32_MAX)
				{
					continue;
				}
				result.drawCommandToDrawRecord[commandIndex] = drawRecordIndex;
				if (command.instanceIndex < result.instanceToDrawRecord.size()
					&& result.instanceToDrawRecord[command.instanceIndex] == UINT32_MAX)
				{
					result.instanceToDrawRecord[command.instanceIndex] = drawRecordIndex;
				}
			}
		}
		else
		{
			for (uint32_t instanceIndex = 0; instanceIndex < static_cast<uint32_t>(plan.instances.instances.size()); ++
			     instanceIndex)
			{
				const SceneDrawInstance& instance = plan.instances.instances[instanceIndex];
				SceneDrawBucket bucket = SceneDrawBucket::Opaque;
				if (instance.materialIndex < asset.materials.size())
				{
					const int32_t alphaMode = asset.materials[instance.materialIndex].alphaMode;
					bucket = alphaMode == shaderio::LAlphaBlend
						         ? SceneDrawBucket::Transparent
						         : (alphaMode == shaderio::LAlphaMask
							            ? SceneDrawBucket::AlphaMask
							            : SceneDrawBucket::Opaque);
				}

				glm::vec4 boundsSphere(0.0f);
				for (const InstanceCullRecord& cullRecord : plan.cullRecords)
				{
					if (cullRecord.instanceIndex == instanceIndex)
					{
						boundsSphere = cullRecord.boundingSphere;
						break;
					}
				}

				const uint32_t drawRecordIndex = appendDrawRecord(instanceIndex,
				                                                  instance.meshIndex,
				                                                  instance.materialIndex,
				                                                  instance.worldTransform,
				                                                  bucket,
				                                                  boundsSphere);
				if (drawRecordIndex != UINT32_MAX)
				{
					result.instanceToDrawRecord[instanceIndex] = drawRecordIndex;
				}
			}
		}

		textureBatchUpload.executeUploads(cmd);
		meshBatchUpload.executeUploads(cmd);

		for (const PendingTextureUploadState& state : textureUploadStates)
		{
			const rhi::TextureBarrier uploadEndBarrier{
				.texture = state.texture,
				.before = rhi::ResourceState::TransferDst,
				.after = rhi::ResourceState::ShaderRead,
				.range =
				{
					.aspect = rhi::TextureAspect::color,
					.baseMipLevel = 0,
					.levelCount = state.mipLevels,
					.baseArrayLayer = 0,
					.layerCount = 1,
				},
			};
			cmd.resourceBarrier(std::span{&uploadEndBarrier, 1}, {});
		}

		rhi::BufferHandle textureStagingBuffer = textureBatchUpload.releaseStagingBuffer();
		if (!textureStagingBuffer.isNull())
		{
			m_owner.m_device.rhiStagingBuffers.push_back(textureStagingBuffer);
		}
		const uint64_t meshStagingBytes = meshBatchUpload.capacityBytes();
		rhi::BufferHandle meshStagingBuffer = meshBatchUpload.releaseStagingBuffer();
		if (!meshStagingBuffer.isNull())
		{
			m_owner.m_resourceBinding.mesh->deferStagingBuffer(meshStagingBuffer, meshStagingBytes);
		}

		const uint32_t gltfTextureBaseIndex = RenderDevice::getGltfTextureBaseIndex();
		for (uint32_t textureIndex = 0; textureIndex < result.textures.size(); ++textureIndex)
		{
			if (!result.textures[textureIndex].isNull())
			{
				updateBindlessTexture(gltfTextureBaseIndex + textureIndex, result.textures[textureIndex]);
			}
		}

		result.transparentDistances.resize(result.transparentMeshIndices.size(), 0.0f);
		result.transparentSortDirty = true;
		rebuildShadowPackedBuffers(asset, result, cmd);
		return result;
	}

	void SceneAssetResources::initializeGltfUploadResult(const GltfModel& model, GltfUploadResult& outResult) const
	{
		outResult = {};
		outResult.meshes.resize(model.meshes.size(), kNullMeshHandle);
		outResult.materials.resize(model.materials.size(), kNullMaterialHandle);
		outResult.textures.resize(model.images.size(), kNullTextureHandle);
	}

	void SceneAssetResources::uploadGltfModelBatch(const GltfModel& model,
	                                        std::span<const uint32_t> textureIndices,
	                                        std::span<const uint32_t> materialIndices,
	                                        std::span<const uint32_t> meshIndices,
	                                        GltfUploadResult& ioResult,
	                                        rhi::CommandBuffer& cmd)
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.UploadGltfBatch");
		if (ioResult.meshes.size() != model.meshes.size()
			|| ioResult.materials.size() != model.materials.size()
			|| ioResult.textures.size() != model.images.size())
		{
			initializeGltfUploadResult(model, ioResult);
		}

		struct PreparedGltfTextureUpload
		{
			uint32_t textureIndex{0u};
			const GltfImageData* rawImage{nullptr};
			Ktx2Loader::Ktx2Texture ktx{};
			std::filesystem::path ktxPath;
			rhi::TextureDesc textureDesc{};
			const uint8_t* source{nullptr};
			size_t sourceSize{0u};
			uint64_t alignment{1u};
			uint64_t sliceOffset{0u};
			uint32_t requestedMipLevels{1u};
			bool isKtx{false};
		};
		std::vector<PreparedGltfTextureUpload> preparedTextureUploads;
		preparedTextureUploads.reserve(textureIndices.size());
		uint64_t estimatedTextureUploadBytes = 0u;
		for (const uint32_t textureIndex : textureIndices)
		{
			if (textureIndex >= model.images.size() || !ioResult.textures[textureIndex].isNull())
			{
				continue;
			}
			const GltfImageData& imageData = model.images[textureIndex];
			if (!isUploadableGltfImage(imageData))
			{
				continue;
			}

			PreparedGltfTextureUpload prepared{};
			prepared.textureIndex = textureIndex;
			Ktx2Loader loader;
			const bool loadedKtx = tryLoadKtx2Texture(
				model, imageData, loader, prepared.ktx, &prepared.ktxPath);
			prepared.isKtx = loadedKtx && m_owner.getRHIDevice().isFormatSupported(
				prepared.ktx.format, rhi::FormatFeatureFlag::sampledImage);
			if (loadedKtx && !prepared.isKtx)
			{
				LOGW("Unsupported KTX2 format %s for %s; validating the raw fallback before upload",
				     formatDisplayName(prepared.ktx.format), prepared.ktxPath.string().c_str());
			}
			prepared.rawImage = prepared.isKtx ? nullptr : findRawImageFallback(model, imageData);
			if (!prepared.isKtx && prepared.rawImage == nullptr)
			{
				LOGW("Skipping glTF KTX2 texture without a raw image fallback: uri=%s path=%s reason=%s",
				     imageData.uri.empty() ? "<embedded>" : imageData.uri.c_str(),
				     prepared.ktxPath.empty() ? "<none>" : prepared.ktxPath.string().c_str(),
				     loader.getLastError().empty() ? "unsupported or missing KTX2" : loader.getLastError().c_str());
				continue;
			}

			prepared.alignment = prepared.isKtx ? 16u : 4u;
			if (prepared.isKtx)
			{
				prepared.source = prepared.ktx.data.data();
				prepared.sourceSize = prepared.ktx.data.size();
				prepared.requestedMipLevels = std::max(prepared.ktx.mipLevels, 1u);
				prepared.textureDesc = {
					.dimension = rhi::TextureDimension::e2D,
					.format = prepared.ktx.format,
					.usage = rhi::TextureUsageFlags::sampled | rhi::TextureUsageFlags::transferDst,
					.extent = {prepared.ktx.width, prepared.ktx.height, 1u},
					.mipLevels = prepared.requestedMipLevels,
					.arrayLayers = 1u,
					.debugName = "GltfTexture",
				};
			}
			else
			{
				prepared.source = prepared.rawImage->pixels.data();
				prepared.sourceSize = prepared.rawImage->pixels.size();
				const uint32_t width = static_cast<uint32_t>(prepared.rawImage->width);
				const uint32_t height = static_cast<uint32_t>(prepared.rawImage->height);
				prepared.requestedMipLevels = MipmapGenerator::calculateMipLevelCount(width, height);
				prepared.textureDesc = {
					.dimension = rhi::TextureDimension::e2D,
					.format = imageData.isSrgb
						? rhi::TextureFormat::rgba8Srgb
						: rhi::TextureFormat::rgba8Unorm,
					.usage = rhi::TextureUsageFlags::sampled | rhi::TextureUsageFlags::transferDst,
					.extent = {width, height, 1u},
					.mipLevels = 1u,
					.arrayLayers = 1u,
					.debugName = "GltfTexture",
				};
			}

			uint64_t sliceEnd = 0u;
			if (!tryAlignUpU64(estimatedTextureUploadBytes, prepared.alignment, prepared.sliceOffset) ||
				!tryAddU64(prepared.sliceOffset, prepared.sourceSize, sliceEnd))
			{
				LOGE("Rejecting glTF texture %u before RHI effects: aggregate texture staging layout overflow",
				     textureIndex);
				continue;
			}
			std::string footprintError;
			const bool footprintValid = prepared.isKtx
				? validateKtxTextureUpload(
					prepared.ktx, prepared.textureDesc, prepared.sliceOffset, sliceEnd, footprintError)
				: validateRawRgba8TextureUpload(
					prepared.textureDesc, prepared.sourceSize, prepared.sliceOffset, sliceEnd, footprintError);
			if (!footprintValid)
			{
				LOGE("Rejecting glTF texture before RHI effects: texture=%u uri=%s reason=%s",
				     textureIndex,
				     imageData.uri.empty() ? "<embedded>" : imageData.uri.c_str(),
				     footprintError.c_str());
				continue;
			}
			estimatedTextureUploadBytes = sliceEnd;
			preparedTextureUploads.push_back(std::move(prepared));
		}

		BatchUploadContext textureBatchUpload;
		const uint64_t estimatedMeshUploadBytes = computeSelectedMeshUploadSize(model, meshIndices);
		uint64_t estimatedBatchUploadBytes = 0u;
		if (!tryAddU64(estimatedTextureUploadBytes, estimatedMeshUploadBytes, estimatedBatchUploadBytes))
		{
			LOGE("Rejecting glTF upload batch before RHI effects: combined staging size overflow");
			return;
		}
		const TextureUploadDiagnostics textureDiagnostics = gatherTextureUploadDiagnostics(model, textureIndices);
		LOGI(
			"glTF upload batch: textures=%zu materials=%zu meshes=%zu textureBytes=%llu meshBytes=%llu totalBytes=%llu mipGenTextures=%u maxTexture=%ux%u",
			textureIndices.size(),
			materialIndices.size(),
			meshIndices.size(),
			static_cast<unsigned long long>(estimatedTextureUploadBytes),
			static_cast<unsigned long long>(estimatedMeshUploadBytes),
			static_cast<unsigned long long>(estimatedBatchUploadBytes),
			textureDiagnostics.mipGenerationCount,
			textureDiagnostics.maxWidth,
			textureDiagnostics.maxHeight);
		for (const PreparedGltfTextureUpload& prepared : preparedTextureUploads)
		{
			const GltfImageData& imageData = model.images[prepared.textureIndex];
			LOGI("  glTF texture[%u]: uri=%s size=%ux%u pixels=%zu ktx2=%d mipLevels=%u",
			     prepared.textureIndex,
			     imageData.uri.empty() ? "<embedded>" : imageData.uri.c_str(),
			     prepared.textureDesc.extent.width,
			     prepared.textureDesc.extent.height,
			     imageData.pixels.size(),
			     prepared.isKtx ? 1 : 0,
			     prepared.requestedMipLevels);
		}
		struct PendingTextureUploadState
		{
			rhi::TextureHandle texture{};
			uint32_t mipLevels{1};
		};

		textureBatchUpload.init(m_owner.getRHIDevice(), static_cast<uint64_t>(estimatedTextureUploadBytes));
		std::vector<PendingTextureUploadState> textureUploadStates;
		BatchUploadContext meshBatchUpload;
		meshBatchUpload.init(m_owner.getRHIDevice(), static_cast<uint64_t>(estimatedMeshUploadBytes));

		uint64_t selectedVertexBytes = 0;
		uint64_t selectedIndexBytes = 0;
		for (const uint32_t meshIndex : meshIndices)
		{
			if (meshIndex >= model.meshes.size() || !ioResult.meshes[meshIndex].isNull())
			{
				continue;
			}

			const GltfMeshData& meshData = model.meshes[meshIndex];
			selectedVertexBytes += static_cast<uint64_t>(meshData.positions.size() / 3u) * 48ull;
			selectedIndexBytes += static_cast<uint64_t>(meshData.indices.size()) * sizeof(uint32_t);
		}
		ASSERT(m_owner.m_resourceBinding.mesh != nullptr,
		       "RenderDevice::uploadGltfModelBatch requires an installed mesh resource binding");
		m_owner.m_resourceBinding.mesh->reserve(selectedVertexBytes, selectedIndexBytes, cmd);

		for (PreparedGltfTextureUpload& prepared : preparedTextureUploads)
		{
			const uint32_t textureIndex = prepared.textureIndex;
			if (!ioResult.textures[textureIndex].isNull())
			{
				continue;
			}
			const rhi::TextureFormat rhiFormat = prepared.textureDesc.format;
			const uint32_t width = prepared.textureDesc.extent.width;
			const uint32_t height = prepared.textureDesc.extent.height;
			const uint32_t mipLevels = prepared.textureDesc.mipLevels;
			const rhi::TextureHandle imageHandle = m_owner.getRHIDevice().createTexture(prepared.textureDesc);
			const rhi::TextureSubresourceRange imageRange{
				.aspect = rhi::TextureAspect::color,
				.baseMipLevel = 0,
				.levelCount = mipLevels,
				.baseArrayLayer = 0,
				.layerCount = 1,
			};
			const rhi::TextureBarrier uploadBeginBarrier{
				.texture = imageHandle,
				.before = rhi::ResourceState::Undefined,
				.after = rhi::ResourceState::TransferDst,
				.range = imageRange,
			};
			cmd.resourceBarrier(std::span{&uploadBeginBarrier, 1}, {});
			textureUploadStates.push_back(PendingTextureUploadState{.texture = imageHandle, .mipLevels = mipLevels});

			const BatchUploadContext::Slice slice = textureBatchUpload.allocate(
				prepared.sourceSize, prepared.alignment);
			ASSERT(slice.offset == prepared.sliceOffset,
			       "glTF texture staging layout changed after preflight");
			std::memcpy(slice.cpuPtr, prepared.source, prepared.sourceSize);
			if (prepared.isKtx)
			{
				for (uint32_t mip = 0; mip < mipLevels; ++mip)
				{
					const rhi::BufferTextureCopyDesc region{
						.bufferOffset = prepared.ktx.mipOffsets[mip],
						.texture = imageHandle,
						.aspect = rhi::TextureAspect::color,
						.mipLevel = mip,
						.baseArrayLayer = 0,
						.layerCount = 1,
						.width = textureMipExtent(width, mip),
						.height = textureMipExtent(height, mip),
						.depth = 1,
					};
					const TextureUploadValidationResult recorded = textureBatchUpload.recordTextureUpload(
						slice, imageHandle, prepared.textureDesc, region);
					ASSERT(recorded.valid(), "Preflighted glTF KTX mip changed before command recording");
				}
			}
			else
			{
				const TextureUploadValidationResult recorded = textureBatchUpload.recordTextureUpload(
					slice,
					imageHandle,
					prepared.textureDesc,
					rhi::BufferTextureCopyDesc{
						.texture = imageHandle,
						.aspect = rhi::TextureAspect::color,
						.mipLevel = 0,
						.baseArrayLayer = 0,
						.layerCount = 1,
						.width = width,
						.height = height,
						.depth = 1,
					});
				ASSERT(recorded.valid(), "Preflighted glTF RGBA8 upload changed before command recording");

				// Temporary validation path: keep raw glTF texture uploads at base mip only
				// so we can isolate device-loss issues from the runtime mip-generation chain.
				if (prepared.requestedMipLevels > 1)
				{
					LOGI(
						"Skipping runtime mip generation for raw glTF texture: uri=%s size=%ux%u requestedMipLevels=%u",
						prepared.rawImage->uri.empty() ? "<embedded>" : prepared.rawImage->uri.c_str(),
						width,
						height,
						prepared.requestedMipLevels);
				}
			}

			const rhi::TextureViewHandle imageViewHandle = m_owner.getRHIDevice().createTextureView(rhi::TextureViewCreateDesc{
				.image = imageHandle,
				.format = rhiFormat,
				.viewType = rhi::ImageViewType::e2D,
				.aspect = rhi::TextureAspect::color,
				.levelCount = mipLevels,
				.layerCount = 1,
			});

			ioResult.textures[textureIndex] = m_materials->texturePool.emplace(MaterialResources::TextureRecord{
				.hot =
				{
					.runtimeKind = MaterialResources::TextureRuntimeKind::materialSampled,
					.sampledViewHandle = imageViewHandle,
				},
				.cold =
				{
					.ownedTexture = imageHandle,
					.ownedTextureView = imageViewHandle,
					.sourceExtent = {width, height},
					.mipLevels = mipLevels,
				},
			});
		}

		for (const uint32_t materialIndex : materialIndices)
		{
			if (materialIndex >= model.materials.size() || !ioResult.materials[materialIndex].isNull())
			{
				continue;
			}

			const auto& matData = model.materials[materialIndex];
			MaterialResources::MaterialRecord record;

			if (matData.baseColorTexture >= 0 && static_cast<size_t>(matData.baseColorTexture) < ioResult.textures.
				size())
			{
				record.baseColorTexture = ioResult.textures[matData.baseColorTexture];
				record.sampledTexture = record.baseColorTexture;
			}
			if (matData.metallicRoughnessTexture >= 0 && static_cast<size_t>(matData.metallicRoughnessTexture) <
				ioResult.textures.size())
			{
				record.metallicRoughnessTexture = ioResult.textures[matData.metallicRoughnessTexture];
			}
			if (matData.normalTexture >= 0 && static_cast<size_t>(matData.normalTexture) < ioResult.textures.size())
			{
				record.normalTexture = ioResult.textures[matData.normalTexture];
			}
			if (matData.occlusionTexture >= 0 && static_cast<size_t>(matData.occlusionTexture) < ioResult.textures.
				size())
			{
				record.occlusionTexture = ioResult.textures[matData.occlusionTexture];
			}
			if (matData.emissiveTexture >= 0 && static_cast<size_t>(matData.emissiveTexture) < ioResult.textures.size())
			{
				record.emissiveTexture = ioResult.textures[matData.emissiveTexture];
			}

			record.baseColorFactor = matData.baseColorFactor;
			record.metallicFactor = matData.metallicFactor;
			record.roughnessFactor = matData.roughnessFactor;
			record.normalScale = matData.normalScale;
			record.occlusionStrength = matData.occlusionStrength;
			record.emissiveFactor = matData.emissiveFactor;
			record.alphaMode = matData.alphaMode;
			record.alphaCutoff = matData.alphaCutoff;
			record.descriptorIndex = static_cast<rhi::ResourceIndex>(materialIndex);
			record.debugName = matData.name.empty() ? "gltf-material" : matData.name.c_str();

			ioResult.materials[materialIndex] = m_materials->materialPool.emplace(std::move(record));
		}

		for (const uint32_t meshIndex : meshIndices)
		{
			if (meshIndex >= model.meshes.size() || !ioResult.meshes[meshIndex].isNull())
			{
				continue;
			}

			const GltfMeshData& meshData = model.meshes[meshIndex];
			MeshHandle meshHandle = m_owner.m_resourceBinding.mesh->uploadMesh(meshData, cmd, &meshBatchUpload);
			if (meshHandle.isNull())
			{
				continue;
			}

			ioResult.meshes[meshIndex] = meshHandle;

			if (meshData.materialIndex >= 0 && meshData.materialIndex < static_cast<int>(model.materials.size()))
			{
				const auto& matData = model.materials[meshData.materialIndex];
				m_owner.m_resourceBinding.mesh->setMeshAlphaMode(meshHandle, matData.alphaMode, matData.alphaCutoff);
				m_owner.m_resourceBinding.mesh->setMeshMaterialData(meshHandle,
				                               matData.baseColorFactor,
				                               matData.baseColorTexture >= 0
					                               ? static_cast<int32_t>(RenderDevice::getGltfTextureBaseIndex() + matData.
						                               baseColorTexture)
					                               : -1,
				                               matData.normalTexture >= 0
					                               ? static_cast<int32_t>(RenderDevice::getGltfTextureBaseIndex() + matData.
						                               normalTexture)
					                               : -1,
				                               matData.metallicRoughnessTexture >= 0
					                               ? static_cast<int32_t>(RenderDevice::getGltfTextureBaseIndex() + matData.
						                               metallicRoughnessTexture)
					                               : -1,
				                               matData.occlusionTexture >= 0
					                               ? static_cast<int32_t>(RenderDevice::getGltfTextureBaseIndex() + matData.
						                               occlusionTexture)
					                               : -1,
				                               matData.emissiveTexture >= 0
					                               ? static_cast<int32_t>(RenderDevice::getGltfTextureBaseIndex() + matData.
						                               emissiveTexture)
					                               : -1,
				                               matData.metallicFactor,
				                               matData.roughnessFactor,
				                               matData.normalScale,
				                               matData.occlusionStrength,
				                               glm::vec4(matData.emissiveFactor, 0.0f),
				                               matData.materialWorkflow);

				if (matData.alphaMode == shaderio::LAlphaOpaque)
				{
					ioResult.opaqueMeshIndices.push_back(meshIndex);
					ioResult.shadowCasterIndices.push_back(meshIndex);
				}
				else if (matData.alphaMode == shaderio::LAlphaMask)
				{
					ioResult.alphaTestMeshIndices.push_back(meshIndex);
					ioResult.shadowCasterIndices.push_back(meshIndex);
				}
				else
				{
					ioResult.transparentMeshIndices.push_back(meshIndex);
				}
			}
			else
			{
				ioResult.opaqueMeshIndices.push_back(meshIndex);
				ioResult.shadowCasterIndices.push_back(meshIndex);
			}
		}

		textureBatchUpload.executeUploads(cmd);
		meshBatchUpload.executeUploads(cmd);

		for (const PendingTextureUploadState& state : textureUploadStates)
		{
			const rhi::TextureBarrier uploadEndBarrier{
				.texture = state.texture,
				.before = rhi::ResourceState::TransferDst,
				.after = rhi::ResourceState::ShaderRead,
				.range =
				{
					.aspect = rhi::TextureAspect::color,
					.baseMipLevel = 0,
					.levelCount = state.mipLevels,
					.baseArrayLayer = 0,
					.layerCount = 1,
				},
			};
			cmd.resourceBarrier(std::span{&uploadEndBarrier, 1}, {});
		}

		rhi::BufferHandle textureStagingBuffer = textureBatchUpload.releaseStagingBuffer();
		if (!textureStagingBuffer.isNull())
		{
			m_owner.m_device.rhiStagingBuffers.push_back(textureStagingBuffer);
		}
		const uint64_t meshStagingBytes = meshBatchUpload.capacityBytes();
		rhi::BufferHandle meshStagingBuffer = meshBatchUpload.releaseStagingBuffer();
		if (!meshStagingBuffer.isNull())
		{
			m_owner.m_resourceBinding.mesh->deferStagingBuffer(meshStagingBuffer, meshStagingBytes);
		}

		const uint32_t gltfTextureBaseIndex = RenderDevice::kDemoMaterialSlotCount;
		for (const uint32_t textureIndex : textureIndices)
		{
			if (textureIndex < ioResult.textures.size() && !ioResult.textures[textureIndex].isNull())
			{
				updateBindlessTexture(gltfTextureBaseIndex + textureIndex, ioResult.textures[textureIndex]);
			}
		}

		ioResult.transparentDistances.resize(ioResult.transparentMeshIndices.size(), 0.0f);
		ioResult.transparentSortDirty = true;
		rebuildShadowPackedBuffers(model, ioResult, cmd);
	}

	UploadBufferRecord SceneAssetResources::createShadowPackedUploadBuffer(rhi::CommandBuffer& cmd,
	                                                                std::span<const std::byte> data,
	                                                                rhi::BufferUsageFlags usage,
	                                                                const char* debugName)
	{
		if (data.empty())
		{
			return {};
		}

		const rhi::BufferHandle buffer = m_owner.getRHIDevice().createBuffer(rhi::BufferDesc{
			.size = static_cast<uint64_t>(data.size_bytes()),
			.usage = usage | rhi::BufferUsageFlags::transferDst | rhi::BufferUsageFlags::shaderDeviceAddress,
			.memoryUsage = rhi::MemoryUsage::gpuOnly,
			.allowGpuAddress = true,
			.debugName = debugName,
		});

		BatchUploadContext upload;
		upload.init(m_owner.getRHIDevice(), static_cast<uint64_t>(data.size_bytes()));
		const BatchUploadContext::Slice slice = upload.allocate(static_cast<uint64_t>(data.size_bytes()), 16);
		std::memcpy(slice.cpuPtr, data.data(), data.size_bytes());
		upload.recordBufferUpload(slice, buffer, 0, static_cast<uint64_t>(data.size_bytes()));
		upload.executeUploads(cmd);

		rhi::BufferHandle staging = upload.releaseStagingBuffer();
		if (!staging.isNull())
		{
			m_owner.m_device.rhiStagingBuffers.push_back(staging);
		}

		const rhi::GpuPtr address = m_owner.getRHIDevice().getBufferGpuAddress(buffer);
		return UploadBufferRecord{
			.buffer = buffer,
			.address = address,
		};
	}

	void SceneAssetResources::rebuildShadowPackedBuffers(const GltfModel& model, GltfUploadResult& result,
	                                              rhi::CommandBuffer& cmd)
	{
		if (!result.shadowPackedVertexBuffer.buffer.isNull() || !result.shadowPackedIndexBuffer.buffer.isNull())
		{
			m_owner.waitForAllFrameSlots();
		}
		destroyUploadBufferRecord(m_owner.m_runtime.devicePtr(), result.shadowPackedVertexBuffer);
		destroyUploadBufferRecord(m_owner.m_runtime.devicePtr(), result.shadowPackedIndexBuffer);
		result.shadowPackedMeshes.clear();

		if (result.shadowCasterIndices.empty())
		{
			return;
		}

		std::vector<uint8_t> packedVertexData;
		std::vector<uint32_t> packedIndexData;
		packedVertexData.reserve(result.shadowCasterIndices.size() * 48u * 64u);

		for (const size_t meshIndex : result.shadowCasterIndices)
		{
			if (meshIndex >= model.meshes.size())
			{
				continue;
			}

			const GltfMeshData& meshData = model.meshes[meshIndex];
			if (meshData.positions.empty() || meshData.indices.empty())
			{
				continue;
			}
			const MeshRecord* meshRecord = (meshIndex < result.meshes.size() && m_owner.m_resourceBinding.mesh != nullptr)
				                               ? m_owner.m_resourceBinding.mesh->tryGet(result.meshes[meshIndex])
				                               : nullptr;

			const uint32_t vertexCount = static_cast<uint32_t>(meshData.positions.size() / 3u);
			const uint32_t vertexBase = static_cast<uint32_t>(packedVertexData.size() / 48u);
			const uint32_t firstIndex = static_cast<uint32_t>(packedIndexData.size());

			packedVertexData.resize(packedVertexData.size() + static_cast<size_t>(vertexCount) * 48u);
			for (uint32_t vertexIndex = 0; vertexIndex < vertexCount; ++vertexIndex)
			{
				float* dst = reinterpret_cast<float*>(packedVertexData.data() + (static_cast<size_t>(vertexBase) +
					vertexIndex) * 48u);

				dst[0] = meshData.positions[vertexIndex * 3u + 0u];
				dst[1] = meshData.positions[vertexIndex * 3u + 1u];
				dst[2] = meshData.positions[vertexIndex * 3u + 2u];

				if (!meshData.normals.empty())
				{
					dst[3] = meshData.normals[vertexIndex * 3u + 0u];
					dst[4] = meshData.normals[vertexIndex * 3u + 1u];
					dst[5] = meshData.normals[vertexIndex * 3u + 2u];
				}
				else
				{
					dst[3] = 0.0f;
					dst[4] = 1.0f;
					dst[5] = 0.0f;
				}

				if (!meshData.texCoords.empty())
				{
					dst[6] = meshData.texCoords[vertexIndex * 2u + 0u];
					dst[7] = meshData.texCoords[vertexIndex * 2u + 1u];
				}
				else
				{
					dst[6] = 0.0f;
					dst[7] = 0.0f;
				}

				if (!meshData.tangents.empty())
				{
					dst[8] = meshData.tangents[vertexIndex * 4u + 0u];
					dst[9] = meshData.tangents[vertexIndex * 4u + 1u];
					dst[10] = meshData.tangents[vertexIndex * 4u + 2u];
					dst[11] = meshData.tangents[vertexIndex * 4u + 3u];
				}
				else
				{
					dst[8] = 1.0f;
					dst[9] = 0.0f;
					dst[10] = 0.0f;
					dst[11] = 1.0f;
				}
			}

			for (uint32_t index : meshData.indices)
			{
				packedIndexData.push_back(vertexBase + index);
			}

			result.shadowPackedMeshes.push_back(ShadowPackedMesh{
				.meshIndex = meshIndex,
				.drawRecordIndex = UINT32_MAX,
				.indexCount = static_cast<uint32_t>(meshData.indices.size()),
				.firstIndex = firstIndex,
				.vertexOffset = 0,
				.boundsSphere = meshRecord != nullptr
					                ? glm::vec4(meshRecord->worldBoundsCenter, meshRecord->worldBoundsRadius)
					                : glm::vec4(0.0f),
				.drawData = meshRecord != nullptr ? buildShadowDrawUniforms(*meshRecord) : shaderio::DrawUniforms{},
			});
		}

		if (result.shadowPackedMeshes.empty())
		{
			return;
		}
		partitionShadowPackedMeshes(result.shadowPackedMeshes);

		const std::span<const std::byte> packedVertexBytes(reinterpret_cast<const std::byte*>(packedVertexData.data()),
		                                                   packedVertexData.size());
		const std::span<const std::byte> packedIndexBytes(reinterpret_cast<const std::byte*>(packedIndexData.data()),
		                                                  packedIndexData.size() * sizeof(uint32_t));

		result.shadowPackedVertexBuffer =
			createShadowPackedUploadBuffer(cmd, packedVertexBytes, rhi::BufferUsageFlags::vertex,
			                               "ShadowPackedVertexBuffer");
		result.shadowPackedIndexBuffer =
			createShadowPackedUploadBuffer(cmd, packedIndexBytes, rhi::BufferUsageFlags::index,
			                               "ShadowPackedIndexBuffer");
	}

	void SceneAssetResources::rebuildShadowPackedBuffers(const SceneAsset& asset, SceneUploadResult& result,
	                                              rhi::CommandBuffer& cmd)
	{
		if (!result.shadowPackedVertexBuffer.buffer.isNull() || !result.shadowPackedIndexBuffer.buffer.isNull())
		{
			m_owner.waitForAllFrameSlots();
		}
		destroyUploadBufferRecord(m_owner.m_runtime.devicePtr(), result.shadowPackedVertexBuffer);
		destroyUploadBufferRecord(m_owner.m_runtime.devicePtr(), result.shadowPackedIndexBuffer);
		result.shadowPackedMeshes.clear();

		if (result.shadowCasterDrawIndices.empty() && result.shadowCasterIndices.empty())
		{
			return;
		}

		std::vector<uint8_t> packedVertexData;
		std::vector<uint32_t> packedIndexData;

		const auto appendPackedMesh = [&](size_t meshIndex,
		                                  uint32_t drawRecordIndex,
		                                  const glm::vec4& boundsSphere,
		                                  const shaderio::DrawUniforms& drawData)
		{
			if (meshIndex >= asset.meshes.size())
			{
				return;
			}

			const SceneMesh& mesh = asset.meshes[meshIndex];
			const size_t vertexByteOffset = mesh.vertexOffset;
			const size_t vertexByteSize = static_cast<size_t>(mesh.vertexCount) * 48u;
			const size_t indexByteOffset = mesh.indexOffset;
			const size_t indexByteSize = static_cast<size_t>(mesh.indexCount) * sizeof(uint32_t);
			if (vertexByteOffset + vertexByteSize > asset.vertexPayload.size()
				|| indexByteOffset + indexByteSize > asset.indexPayload.size())
			{
				return;
			}

			const uint32_t vertexBase = static_cast<uint32_t>(packedVertexData.size() / 48u);
			const uint32_t firstIndex = static_cast<uint32_t>(packedIndexData.size());
			packedVertexData.insert(packedVertexData.end(),
			                        asset.vertexPayload.begin() + static_cast<ptrdiff_t>(vertexByteOffset),
			                        asset.vertexPayload.begin() + static_cast<ptrdiff_t>(vertexByteOffset +
				                        vertexByteSize));

			const uint32_t* sourceIndices = reinterpret_cast<const uint32_t*>(asset.indexPayload.data() +
				indexByteOffset);
			for (uint32_t index = 0; index < mesh.indexCount; ++index)
			{
				packedIndexData.push_back(vertexBase + sourceIndices[index]);
			}

			result.shadowPackedMeshes.push_back(ShadowPackedMesh{
				.meshIndex = meshIndex,
				.drawRecordIndex = drawRecordIndex,
				.indexCount = mesh.indexCount,
				.firstIndex = firstIndex,
				.vertexOffset = 0,
				.boundsSphere = boundsSphere,
				.drawData = drawData,
			});
		};

		if (!result.shadowCasterDrawIndices.empty())
		{
			for (const size_t drawRecordIndex : result.shadowCasterDrawIndices)
			{
				if (drawRecordIndex >= result.drawRecords.size() || drawRecordIndex > UINT32_MAX)
				{
					continue;
				}

				const SceneUploadResult::SceneDrawRecord& drawRecord = result.drawRecords[drawRecordIndex];
				if (drawRecord.meshIndex >= result.meshes.size())
				{
					continue;
				}

				const MeshRecord* meshRecord = nullptr;
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
				meshRecord = tryGetSceneTransactionMesh(drawRecord.meshHandle);
#endif
				if (meshRecord == nullptr && m_owner.m_resourceBinding.mesh != nullptr)
				{
					meshRecord = m_owner.m_resourceBinding.mesh->tryGet(drawRecord.meshHandle);
				}
				if (meshRecord == nullptr)
				{
					continue;
				}

				const glm::vec4 boundsSphere = drawRecord.boundsSphere.w > 0.0f
					                               ? drawRecord.boundsSphere
					                               : computeBoundsSphere(*meshRecord, drawRecord.worldTransform);
				shaderio::DrawUniforms shadowDrawData = buildInstanceShadowDrawUniforms(*meshRecord, drawRecord);
				if (!drawRecord.materialHandle.isNull())
				{
					const RenderDevice::MaterialTextureIndices matTex =
						getMaterialTextureIndices(drawRecord.materialHandle, &result);
					shadowDrawData.baseColorTextureIndex = matTex.baseColor;
					shadowDrawData.baseColorFactor = getMaterialBaseColorFactor(drawRecord.materialHandle);
				}
				appendPackedMesh(
					drawRecord.meshIndex,
					static_cast<uint32_t>(drawRecordIndex),
					boundsSphere, shadowDrawData);
			}
		}
		else
		{
			for (const size_t meshIndex : result.shadowCasterIndices)
			{
				if (meshIndex >= result.meshes.size())
				{
					continue;
				}

				const MeshRecord* meshRecord = m_owner.m_resourceBinding.mesh != nullptr
					                               ? m_owner.m_resourceBinding.mesh->tryGet(result.meshes[meshIndex])
					                               : nullptr;
				if (meshRecord == nullptr)
				{
					continue;
				}

				appendPackedMesh(meshIndex,
				                 UINT32_MAX,
				                 glm::vec4(meshRecord->worldBoundsCenter, meshRecord->worldBoundsRadius),
				                 buildShadowDrawUniforms(*meshRecord));
			}
		}

		if (result.shadowPackedMeshes.empty())
		{
			return;
		}
		partitionShadowPackedMeshes(result.shadowPackedMeshes);

		const std::span<const std::byte> packedVertexBytes(reinterpret_cast<const std::byte*>(packedVertexData.data()),
		                                                   packedVertexData.size());
		const std::span<const std::byte> packedIndexBytes(reinterpret_cast<const std::byte*>(packedIndexData.data()),
		                                                  packedIndexData.size() * sizeof(uint32_t));

		result.shadowPackedVertexBuffer =
			createShadowPackedUploadBuffer(cmd, packedVertexBytes, rhi::BufferUsageFlags::vertex,
			                               "SceneShadowPackedVertexBuffer");
		result.shadowPackedIndexBuffer =
			createShadowPackedUploadBuffer(cmd, packedIndexBytes, rhi::BufferUsageFlags::index,
			                               "SceneShadowPackedIndexBuffer");
	}

	void SceneAssetResources::destroyGltfResources(const GltfUploadResult& result)
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.DestroyGltfResources");
		const uint32_t gltfTextureBaseIndex = RenderDevice::getGltfTextureBaseIndex();

		destroyUploadBufferRecord(m_owner.m_runtime.devicePtr(), result.shadowPackedVertexBuffer);
		destroyUploadBufferRecord(m_owner.m_runtime.devicePtr(), result.shadowPackedIndexBuffer);

		// Destroy meshes
		if (m_owner.m_resourceBinding.mesh != nullptr)
		{
			for (MeshHandle handle : result.meshes)
			{
				m_owner.m_resourceBinding.mesh->destroyMesh(handle);
			}
		}

		// Destroy materials
		for (MaterialHandle handle : result.materials)
		{
			m_materials->materialPool.destroy(handle);
		}

		// Destroy textures
		for (size_t textureIndex = 0; textureIndex < result.textures.size(); ++textureIndex)
		{
			invalidateBindlessTexture(gltfTextureBaseIndex + static_cast<uint32_t>(textureIndex));
			TextureHandle handle = result.textures[textureIndex];
			const MaterialResources::TextureColdData* cold = tryGetTextureCold(handle);
			if (cold != nullptr)
			{
				if (!cold->ownedTextureView.isNull())
				{
					m_owner.getRHIDevice().destroyTextureView(cold->ownedTextureView);
				}
				if (!cold->ownedTexture.isNull())
				{
					m_owner.getRHIDevice().destroyTexture(cold->ownedTexture);
				}
			}
			m_materials->texturePool.destroy(handle);
		}
	}

	void SceneAssetResources::updateMeshTransform(MeshHandle handle, const glm::mat4& transform)
	{
		if (m_owner.m_resourceBinding.mesh != nullptr)
		{
			m_owner.m_resourceBinding.mesh->updateTransform(handle, transform);
		}
	}

	RenderDevice::ViewportTextureRef SceneAssetResources::resolveViewportTexture(TextureHandle handle) const
	{
		const MaterialResources::TextureHotData* textureHot = tryGetTextureHot(handle);
		if (textureHot == nullptr)
		{
			LOGW("RenderDevice::resolveViewportTexture rejected stale/invalid texture handle (index=%u generation=%u)",
			     handle.index,
			     handle.generation);
			return {};
		}

		if (textureHot->runtimeKind == MaterialResources::TextureRuntimeKind::viewportAttachment)
		{
			return {RenderDevice::ViewportTextureRef::Kind::viewportAttachment, textureHot->viewportAttachmentIndex};
		}

		if (textureHot->runtimeKind == MaterialResources::TextureRuntimeKind::outputTexture)
		{
			return {RenderDevice::ViewportTextureRef::Kind::outputTexture, 0u};
		}

		return {};
	}

	MaterialHandle SceneAssetResources::getMaterialHandle(uint32_t slot) const
	{
		if (slot < RenderDevice::kDemoMaterialSlotCount)
		{
			return m_materials->sampleMaterials[slot];
		}
		return kNullMaterialHandle;
	}

	glm::vec4 SceneAssetResources::getMaterialBaseColorFactor(MaterialHandle handle) const
	{
		const MaterialResources::MaterialRecord* material = tryGetMaterial(handle);
		if (material)
		{
			return material->baseColorFactor;
		}
		return glm::vec4(1.0f);
	}

	int32_t SceneAssetResources::getMaterialBaseColorTextureIndex(MaterialHandle materialHandle,
	                                                       const GltfUploadResult* gltfModel) const
	{
		if (!gltfModel)
		{
			return -1;
		}

		const MaterialResources::MaterialRecord* material = tryGetMaterial(materialHandle);
		if (!material || material->baseColorTexture.isNull())
		{
			return -1;
		}

		// Find texture index in gltfModel->textures
		uint32_t gltfTextureBaseIndex = RenderDevice::getGltfTextureBaseIndex();
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		if (m_owner.loadPublishedSceneTransactionResources() != nullptr)
		{
			gltfTextureBaseIndex = 0u;
		}
#endif
		for (size_t i = 0; i < gltfModel->textures.size(); ++i)
		{
			if (gltfModel->textures[i] == material->baseColorTexture)
			{
				return static_cast<int32_t>(gltfTextureBaseIndex + i);
			}
		}

		return -1;
	}

	RenderDevice::MaterialTextureIndices SceneAssetResources::getMaterialTextureIndices(
		MaterialHandle materialHandle, const GltfUploadResult* gltfModel) const
	{
		RenderDevice::MaterialTextureIndices result;

		if (!gltfModel)
		{
			return result;
		}

		const MaterialResources::MaterialRecord* material = tryGetMaterial(materialHandle);
		if (!material)
		{
			return result;
		}

		// Fill PBR factors
		result.metallicFactor = material->metallicFactor;
		result.roughnessFactor = material->roughnessFactor;
		result.normalScale = material->normalScale;
		result.occlusionStrength = material->occlusionStrength;
		result.emissiveFactor = material->emissiveFactor;

		uint32_t gltfTextureBaseIndex = RenderDevice::getGltfTextureBaseIndex();
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		if (m_owner.loadPublishedSceneTransactionResources() != nullptr)
		{
			gltfTextureBaseIndex = 0u;
		}
#endif

		// Helper to find texture index
		auto findTextureIndex = [&](TextureHandle handle) -> int32_t
		{
			if (handle.isNull())
			{
				return -1;
			}
			for (size_t i = 0; i < gltfModel->textures.size(); ++i)
			{
				if (gltfModel->textures[i] == handle)
				{
					return static_cast<int32_t>(gltfTextureBaseIndex + i);
				}
			}
			return -1;
		};

		result.baseColor = findTextureIndex(material->baseColorTexture);
		result.normal = findTextureIndex(material->normalTexture);
		result.metallicRoughness = findTextureIndex(material->metallicRoughnessTexture);
		result.occlusion = findTextureIndex(material->occlusionTexture);
		result.emissive = findTextureIndex(material->emissiveTexture);

		// Fill alpha properties
		result.alphaMode = material->alphaMode;
		result.alphaCutoff = material->alphaCutoff;

		return result;
	}

	void SceneAssetResources::updateBindlessTexture(uint32_t index, TextureHandle textureHandle)
	{
		const MaterialResources::TextureHotData* textureHot = tryGetTextureHot(textureHandle);
		if (!textureHot || textureHot->runtimeKind != MaterialResources::TextureRuntimeKind::materialSampled)
		{
			return;
		}

		m_materials->setTexture(index, textureHot->sampledViewHandle);
	}

	void SceneAssetResources::invalidateBindlessTexture(uint32_t index)
	{
		m_materials->invalidateTexture(index);
	}

	std::vector<rhi::ArgumentWrite> SceneAssetResources::buildWrites() const
	{
		// Resolve a safe placeholder view for invalid/stale slots so the GPU never samples a
		// destroyed view after scene switches or partial uploads.
		rhi::TextureViewHandle placeholderViewHandle{};
		if (const MaterialResources::MaterialRecord* placeholderMaterial = tryGetMaterial(
			m_materials->sampleMaterials[0]))
		{
			if (const MaterialResources::TextureHotData* placeholderTexture = tryGetTextureHot(
				placeholderMaterial->sampledTexture))
			{
				placeholderViewHandle = placeholderTexture->sampledViewHandle;
			}
		}

		return m_materials->buildWrites(placeholderViewHandle, m_owner.m_backend == rhi::BackendType::metal);
	}

	SceneAssetResources::IblEnvironmentSource SceneAssetResources::loadIblEnvironment(
		const std::filesystem::path& environmentPath) const
	{
		IblEnvironmentSource source;
		Ktx2Loader loader;
		Ktx2Loader::Ktx2Texture ktxTexture;
		LOGI("SceneAssetResources::loadIblEnvironment: checking %s", environmentPath.string().c_str());
		if (!std::filesystem::exists(environmentPath))
		{
			source.status = "KTX2 environment not found: " + environmentPath.string();
			LOGW("%s", source.status.c_str());
			return source;
		}
		if (!loader.load(environmentPath, ktxTexture))
		{
			source.status = "Failed to load KTX2 environment: " + loader.getLastError();
			LOGW("%s", source.status.c_str());
			return source;
		}
		if (!m_owner.m_runtime.device().isFormatSupported(ktxTexture.format,
		                                                  rhi::FormatFeatureFlag::sampledImage))
		{
			source.status = "Unsupported IBL KTX2 format: " + std::string(
				formatDisplayName(ktxTexture.format));
			LOGW("%s", source.status.c_str());
			return source;
		}
		if (ktxTexture.width == 0 || ktxTexture.height == 0 || ktxTexture.data.empty())
		{
			source.status = "Invalid IBL KTX2 payload";
			LOGW("%s", source.status.c_str());
			return source;
		}
		LOGI("SceneAssetResources::loadIblEnvironment: loaded KTX2 payload");
		source.usable = true;
		source.format = ktxTexture.format;
		source.width = ktxTexture.width;
		source.height = ktxTexture.height;
		source.mipLevels = std::max(ktxTexture.mipLevels, 1u);
		source.estimatedBytes = static_cast<uint64_t>(ktxTexture.data.size());
		return source;
	}

	void RenderDevice::createIBLResources(rhi::CommandBuffer& cmd)
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.CreateIBLResources");
		destroyIBLResources();

		m_device.iblEnvironmentPath = kDefaultIBLEnvironmentPath;
		m_device.iblUsingFallback = true;
		m_device.iblEnvironmentStatus = "Using flat ambient fallback";

		const std::filesystem::path environmentPath(kDefaultIBLEnvironmentPath);
		const SceneAssetResources::IblEnvironmentSource source =
			m_sceneAssets->loadIblEnvironment(environmentPath);
		if (!source.usable)
		{
			m_device.iblEnvironmentStatus = source.status;
			return;
		}

		// The equirect environment image itself is consumed by GPUDrivenRenderer's own IBL
		// split-sum pipeline (m_iblResources); RenderDevice only needs the metadata below
		// for status reporting and the lighting mip-count uniform. No device-side image is kept.
		m_device.iblEnvironmentFormat = source.format;
		m_device.iblEnvironmentExtent = {source.width, source.height};
		m_device.iblEnvironmentMipCount = source.mipLevels;
		m_device.iblEnvironmentEstimatedBytes = source.estimatedBytes;
		m_device.iblEnvironmentLoaded = true;
		m_device.iblUsingFallback = false;
		m_device.iblEnvironmentStatus = "Loaded equirect HDR KTX2";
		LOGI("Loaded IBL environment %s (%ux%u, %u mips, %s, %.2f MiB)",
		     environmentPath.string().c_str(),
		     source.width,
		     source.height,
		     source.mipLevels,
		     formatDisplayName(source.format),
		     static_cast<double>(source.estimatedBytes) / (1024.0 * 1024.0));
	}

	void RenderDevice::destroyIBLResources()
	{
		m_device.iblEnvironmentFormat = rhi::TextureFormat::undefined;
		m_device.iblEnvironmentExtent = {};
		m_device.iblEnvironmentMipCount = 0;
		m_device.iblEnvironmentEstimatedBytes = 0;
		m_device.iblEnvironmentLoaded = false;
		m_device.iblUsingFallback = true;
	}

#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
	std::shared_ptr<RenderDevice::SceneTransactionResources>
	RenderDevice::loadPublishedSceneTransactionResources() const noexcept
	{
		if (std::shared_ptr<SceneTransactionResources> frameResources =
				m_sceneTransactionFrameResources.load(std::memory_order_acquire))
		{
			return frameResources;
		}
		for (;;)
		{
			const uint64_t generationBefore =
				m_sceneTransactionPublishedGeneration.load(std::memory_order_acquire);
			std::shared_ptr<SceneTransactionResources> resources =
				m_sceneTransactionResources.load(std::memory_order_acquire);
			const uint64_t generationAfter =
				m_sceneTransactionPublishedGeneration.load(std::memory_order_acquire);
			if (generationBefore != generationAfter)
			{
				continue;
			}
			if (resources == nullptr)
			{
				if (generationAfter == 0u) return nullptr;
				continue;
			}
			if (resources->publicationGeneration == generationAfter)
			{
				return resources;
			}
		}
	}

	void RenderDevice::acquireSceneTransactionFrameResources(
		std::shared_ptr<SceneTransactionResources> resources) noexcept
	{
		m_lastSubmittedFrameToken = {};
		if (resources == nullptr || resources->frameUse == nullptr)
		{
			m_sceneTransactionFrameResources.store(nullptr, std::memory_order_release);
			return;
		}
		resources->frameUse->recordingCount.fetch_add(1u, std::memory_order_acq_rel);
		if (std::getenv("MGIP_EMISSIVE_MESH_TRACE") != nullptr)
		{
			size_t luminous = 0u;
			glm::vec3 emission(0.0f);
			for (const auto& entry : resources->materials)
			{
				const glm::vec3 e = entry.record.emissiveFactor;
				if (e.x > 0.0f || e.y > 0.0f || e.z > 0.0f) ++luminous;
				emission += e;
			}
			LOGI("[EmissiveMaterialLease] publication=%llu materials=%zu luminous_materials=%zu emission_sum=(%.6f,%.6f,%.6f)",
			     static_cast<unsigned long long>(resources->publicationGeneration), resources->materials.size(),
			     luminous, emission.x, emission.y, emission.z);
		}
		m_sceneTransactionFrameResources.store(std::move(resources),
		                                      std::memory_order_release);
	}

	void RenderDevice::releaseSceneTransactionFrameResources(
		rhi::SubmissionToken token) noexcept
	{
		std::shared_ptr<SceneTransactionResources> resources =
			m_sceneTransactionFrameResources.exchange(nullptr,
			                                          std::memory_order_acq_rel);
		if (resources == nullptr || resources->frameUse == nullptr) return;
		auto& frameUse = *resources->frameUse;
		if (token.isValid() && token.queue == frameUse.queue)
		{
			uint64_t observed = frameUse.latestSubmissionValue.load(
				std::memory_order_relaxed);
			while (observed < token.value &&
			       !frameUse.latestSubmissionValue.compare_exchange_weak(
				       observed, token.value,
				       std::memory_order_release, std::memory_order_relaxed))
			{
			}
		}
		frameUse.recordingCount.fetch_sub(1u, std::memory_order_release);
	}
#endif

	// Legacy entry points share the same pools as transaction-aware scene lookups.
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
	bool RenderDevice::isMaterialHandleLive(MaterialHandle handle) const noexcept
	{
		return m_sceneAssets->isMaterialHandleLive(handle);
	}

	const MeshRecord* RenderDevice::tryGetSceneTransactionMesh(MeshHandle handle) const noexcept
	{
		return m_sceneAssets->tryGetSceneTransactionMesh(handle);
	}

	bool RenderDevice::updateMaterialParameters(
		MaterialHandle handle,
		const editor::SceneMaterialParametersValue& parameters) noexcept
	{
		return m_sceneAssets->updateMaterialParameters(handle, parameters);
	}

	bool RenderDevice::updateMaterialTextureBinding(
		MaterialHandle handle,
		editor::SceneTextureSemantic semantic,
		TextureHandle texture) noexcept
	{
		return m_sceneAssets->updateMaterialTextureBinding(handle, semantic, texture);
	}

#endif

	GltfUploadResult RenderDevice::uploadGltfModel(const GltfModel& model, rhi::CommandBuffer& cmd)
	{
		return m_sceneAssets->uploadGltfModel(model, cmd);
	}

	SceneUploadResult RenderDevice::commitSceneUploadPlan(const SceneAsset& asset, const SceneUploadPlan& plan,
	                                                      rhi::CommandBuffer& cmd)
	{
		return m_sceneAssets->commitSceneUploadPlan(asset, plan, cmd);
	}

	void RenderDevice::initializeGltfUploadResult(const GltfModel& model, GltfUploadResult& outResult) const
	{
		m_sceneAssets->initializeGltfUploadResult(model, outResult);
	}

	void RenderDevice::uploadGltfModelBatch(const GltfModel& model,
	                                        std::span<const uint32_t> textureIndices,
	                                        std::span<const uint32_t> materialIndices,
	                                        std::span<const uint32_t> meshIndices,
	                                        GltfUploadResult& ioResult,
	                                        rhi::CommandBuffer& cmd)
	{
		m_sceneAssets->uploadGltfModelBatch(model, textureIndices, materialIndices, meshIndices, ioResult, cmd);
	}

	void RenderDevice::rebuildShadowPackedBuffers(const SceneAsset& asset, SceneUploadResult& result,
	                                              rhi::CommandBuffer& cmd)
	{
		m_sceneAssets->rebuildShadowPackedBuffers(asset, result, cmd);
	}

	void RenderDevice::destroyGltfResources(const GltfUploadResult& result)
	{
		m_sceneAssets->destroyGltfResources(result);
	}

	void RenderDevice::updateMeshTransform(MeshHandle handle, const glm::mat4& transform)
	{
		m_sceneAssets->updateMeshTransform(handle, transform);
	}

	RenderDevice::ViewportTextureRef RenderDevice::resolveViewportTexture(TextureHandle handle) const
	{
		return m_sceneAssets->resolveViewportTexture(handle);
	}

	MaterialHandle RenderDevice::getMaterialHandle(uint32_t slot) const
	{
		return m_sceneAssets->getMaterialHandle(slot);
	}

	glm::vec4 RenderDevice::getMaterialBaseColorFactor(MaterialHandle handle) const
	{
		return m_sceneAssets->getMaterialBaseColorFactor(handle);
	}

	int32_t RenderDevice::getMaterialBaseColorTextureIndex(MaterialHandle materialHandle,
	                                                       const GltfUploadResult* gltfModel) const
	{
		return m_sceneAssets->getMaterialBaseColorTextureIndex(materialHandle, gltfModel);
	}

	RenderDevice::MaterialTextureIndices RenderDevice::getMaterialTextureIndices(
		MaterialHandle materialHandle, const GltfUploadResult* gltfModel) const
	{
		return m_sceneAssets->getMaterialTextureIndices(materialHandle, gltfModel);
	}

	void RenderDevice::updateBindlessTexture(uint32_t index, TextureHandle textureHandle)
	{
		m_sceneAssets->updateBindlessTexture(index, textureHandle);
	}

	void RenderDevice::invalidateBindlessTexture(uint32_t index)
	{
		m_sceneAssets->invalidateBindlessTexture(index);
	}

	rhi::SamplerHandle RenderDevice::materialSampler() const
	{
		return m_sceneAssets->sampler();
	}
} // namespace demo
