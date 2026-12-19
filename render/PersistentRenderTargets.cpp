#include "PersistentRenderTargets.h"
#include "../rhi/RHICommandBuffer.h"
#include <algorithm>
#include <span>

namespace demo
{
	void PersistentRenderTargets::shutdown(rhi::Device& device)
	{
		const auto destroyTarget = [&](rhi::TextureHandle& image, rhi::TextureViewHandle& view)
		{
			if (!view.isNull()) device.destroyTextureView(view);
			if (!image.isNull()) device.destroyTexture(image);
			view = {};
			image = {};
		};
		destroyTarget(screenSpace.aoRawImage, screenSpace.aoRawView);
		destroyTarget(screenSpace.aoDenoisedImage, screenSpace.aoDenoisedView);
		destroyTarget(screenSpace.ssrRawImage, screenSpace.ssrRawView);
		destroyTarget(screenSpace.ssrDenoisedImage, screenSpace.ssrDenoisedView);
		destroyTarget(shadow.shadowAtlasImage, shadow.shadowAtlasView);
		destroyTarget(hybridRT.rtgiDiffuseRaw, hybridRT.rtgiDiffuseRawView);
		destroyTarget(hybridRT.rtReflectionRaw, hybridRT.rtReflectionRawView);
		for (uint32_t i = 0; i < 2u; ++i)
		{
			destroyTarget(reconstruction.rtgiDiffuseHistory[i], reconstruction.rtgiDiffuseHistoryView[i]);
			destroyTarget(reconstruction.rtReflectionHistory[i], reconstruction.rtReflectionHistoryView[i]);
		}
		destroyTarget(reconstruction.rtgiDiffuseResolved, reconstruction.rtgiDiffuseResolvedView);
		destroyTarget(reconstruction.rtReflectionResolved, reconstruction.rtReflectionResolvedView);
		hybridRT.rtgiAppliedResolutionScale = 0.0f;
		hybridRT.rtgiTraceExtent = {};

		screenSpace.phase7HalfExtent = {};
		m_sceneExtent = {};
	}

	PersistentRenderTargets::Change PersistentRenderTargets::resize(
		rhi::Device& device, rhi::Extent2D sceneExtent, float rtgiScale, const Upload& upload, bool hybrid)
	{
		const rhi::Extent2D halfExtent{
			std::max(1u, (sceneExtent.width + 1u) / 2u),
			std::max(1u, (sceneExtent.height + 1u) / 2u)
		};
		const rhi::Extent2D rtgiExtent{
			std::max(1u, static_cast<uint32_t>(static_cast<float>(sceneExtent.width) * rtgiScale)),
			std::max(1u, static_cast<uint32_t>(static_cast<float>(sceneExtent.height) * rtgiScale))
		};
		const bool extentUnchanged =
			m_sceneExtent.width == sceneExtent.width && m_sceneExtent.height == sceneExtent.height;
		const bool scaleUnchanged = !hybrid || (hybridRT.rtgiAppliedResolutionScale == rtgiScale);
		const bool targetsPresent = !screenSpace.aoRawImage.isNull() && !screenSpace.aoDenoisedImage.isNull()
			&& !screenSpace.ssrRawImage.isNull() && !screenSpace.ssrDenoisedImage.isNull()
			&& !shadow.shadowAtlasImage.isNull() && (hybrid == !hybridRT.rtgiDiffuseRaw.isNull());
		if (extentUnchanged && scaleUnchanged && targetsPresent)
		{
			return Change::none;
		}
		const auto destroyTarget = [&](rhi::TextureHandle& image, rhi::TextureViewHandle& view)
		{
			if (!view.isNull()) device.destroyTextureView(view);
			if (!image.isNull()) device.destroyTexture(image);
			view = {};
			image = {};
		};
		const auto createImageResource = [&](rhi::TextureFormat format, rhi::Extent2D extent,
		                                     rhi::TextureUsageFlags usage, rhi::TextureAspect aspect,
		                                     rhi::TextureHandle& outImage, rhi::TextureViewHandle& outView,
		                                     const rhi::ClearColorValue* clearValue)
		{
			outImage = device.createTexture(rhi::TextureDesc{
				.dimension = rhi::TextureDimension::e2D,
				.format = format,
				.usage = usage,
				.extent = {extent.width, extent.height, 1},
				.mipLevels = 1,
				.arrayLayers = 1,
			});
			outView = device.createTextureView(rhi::TextureViewCreateDesc{
				.image = outImage,
				.format = format,
				.viewType = rhi::ImageViewType::e2D,
				.aspect = aspect,
				.levelCount = 1,
				.layerCount = 1,
			});
			upload([&](rhi::CommandBuffer& cmdBuffer)
			{
				const rhi::TextureSubresourceRange clearRange{
					.aspect = aspect,
					.baseMipLevel = 0,
					.levelCount = 1,
					.baseArrayLayer = 0,
					.layerCount = 1,
				};
				const rhi::TextureBarrier barrier{
					.texture = outImage,
					.before = rhi::ResourceState::Undefined,
					.after = rhi::ResourceState::General,
					.range = clearRange,
				};
				cmdBuffer.resourceBarrier(std::span{&barrier, 1}, {});
				if (clearValue != nullptr)
				{
					cmdBuffer.clearColorTexture(outImage, clearRange, *clearValue);
					// WAW barrier: clear (transfer write) -> first shader read/write by passes.
					const rhi::TextureBarrier wawBarrier{
						.texture = outImage,
						.before = rhi::ResourceState::General,
						.after = rhi::ResourceState::General,
						.range = clearRange,
					};
					cmdBuffer.resourceBarrier(std::span{&wawBarrier, 1}, {});
				}
			});
		};

		constexpr rhi::TextureUsageFlags kStorageColorUsage =
			rhi::TextureUsageFlags::sampled | rhi::TextureUsageFlags::storage
			| rhi::TextureUsageFlags::transferDst;
		constexpr rhi::ClearColorValue kAOClearWhite{1.0f, 1.0f, 1.0f, 1.0f};
		constexpr rhi::ClearColorValue kSSRClearBlack{0.0f, 0.0f, 0.0f, 0.0f};
		// a=-1 marks "not traced" so the lighting pass falls back to prefiltered IBL
		// when reflections are disabled or the pixel was never written (T5.1).
		constexpr rhi::ClearColorValue kRTReflectionNoTrace{0.0f, 0.0f, 0.0f, -1.0f};
		const auto destroyRtgiTargets = [&]()
		{
			destroyTarget(hybridRT.rtgiDiffuseRaw, hybridRT.rtgiDiffuseRawView);
			destroyTarget(hybridRT.rtReflectionRaw, hybridRT.rtReflectionRawView);
			for (uint32_t i = 0; i < 2u; ++i)
			{
				destroyTarget(reconstruction.rtgiDiffuseHistory[i], reconstruction.rtgiDiffuseHistoryView[i]);
				destroyTarget(reconstruction.rtReflectionHistory[i], reconstruction.rtReflectionHistoryView[i]);
			}
			destroyTarget(reconstruction.rtgiDiffuseResolved, reconstruction.rtgiDiffuseResolvedView);
			destroyTarget(reconstruction.rtReflectionResolved, reconstruction.rtReflectionResolvedView);
		};
		const auto createRtgiTargets = [&]()
		{
			// transferSrc additionally lets the denoise bypass blit raw -> resolved (T4.3).
			const rhi::TextureUsageFlags rtgiUsage =
				kStorageColorUsage | rhi::TextureUsageFlags::transferSrc;
			// RTGI diffuse + RT reflection raw/history at trace resolution; resolved at full res.
			createImageResource(rhi::TextureFormat::rgba16Sfloat, rtgiExtent, rtgiUsage,
			                    rhi::TextureAspect::color, hybridRT.rtgiDiffuseRaw, hybridRT.rtgiDiffuseRawView, &kSSRClearBlack);
			createImageResource(rhi::TextureFormat::rgba16Sfloat, rtgiExtent, rtgiUsage,
			                    rhi::TextureAspect::color, hybridRT.rtReflectionRaw, hybridRT.rtReflectionRawView, &kRTReflectionNoTrace);
			for (uint32_t i = 0; i < 2u; ++i)
			{
				createImageResource(rhi::TextureFormat::rgba16Sfloat, rtgiExtent, rtgiUsage,
				                    rhi::TextureAspect::color, reconstruction.rtgiDiffuseHistory[i], reconstruction.rtgiDiffuseHistoryView[i],
				                    &kSSRClearBlack);
				createImageResource(rhi::TextureFormat::rgba16Sfloat, rtgiExtent, rtgiUsage,
				                    rhi::TextureAspect::color, reconstruction.rtReflectionHistory[i], reconstruction.rtReflectionHistoryView[i],
				                    &kSSRClearBlack);
			}
			createImageResource(rhi::TextureFormat::rgba16Sfloat, rtgiExtent, rtgiUsage,
			                    rhi::TextureAspect::color, reconstruction.rtgiDiffuseResolved, reconstruction.rtgiDiffuseResolvedView,
			                    &kSSRClearBlack);
			createImageResource(rhi::TextureFormat::rgba16Sfloat, rtgiExtent, rtgiUsage,
			                    rhi::TextureAspect::color, reconstruction.rtReflectionResolved, reconstruction.rtReflectionResolvedView,
			                    &kRTReflectionNoTrace);

		};

		// Scale-only change (T1.2): rebuild just the RTGI targets. AO/SSR/shadow keep
		// their extent, so recreating them here would invalidate barriers already
		// recorded for the current frame.
		if (extentUnchanged && !scaleUnchanged && targetsPresent)
		{
			// In-flight frames may still sample the old targets; drain before freeing.
			device.waitIdle();
			destroyRtgiTargets();
			createRtgiTargets();
			hybridRT.rtgiAppliedResolutionScale = rtgiScale;
			hybridRT.rtgiTraceExtent = hybrid ? rtgiExtent : rhi::Extent2D{};
			return Change::traceOnly;
		}

		// Full rebuild: extent changed or first allocation.
		destroyTarget(screenSpace.aoRawImage, screenSpace.aoRawView);
		destroyTarget(screenSpace.aoDenoisedImage, screenSpace.aoDenoisedView);
		destroyTarget(screenSpace.ssrRawImage, screenSpace.ssrRawView);
		destroyTarget(screenSpace.ssrDenoisedImage, screenSpace.ssrDenoisedView);
		destroyTarget(shadow.shadowAtlasImage, shadow.shadowAtlasView);
		destroyRtgiTargets();
		m_sceneExtent = sceneExtent;
		screenSpace.phase7HalfExtent = halfExtent;
		hybridRT.rtgiAppliedResolutionScale = rtgiScale;
		hybridRT.rtgiTraceExtent = hybrid ? rtgiExtent : rhi::Extent2D{};
		createImageResource(rhi::TextureFormat::r16Sfloat, halfExtent, kStorageColorUsage,
		                    rhi::TextureAspect::color, screenSpace.aoRawImage, screenSpace.aoRawView, &kAOClearWhite);
		createImageResource(rhi::TextureFormat::r16Sfloat, halfExtent, kStorageColorUsage,
		                    rhi::TextureAspect::color, screenSpace.aoDenoisedImage, screenSpace.aoDenoisedView, &kAOClearWhite);
		createImageResource(rhi::TextureFormat::rgba16Sfloat, halfExtent, kStorageColorUsage,
		                    rhi::TextureAspect::color, screenSpace.ssrRawImage, screenSpace.ssrRawView, &kSSRClearBlack);
		createImageResource(rhi::TextureFormat::rgba16Sfloat, halfExtent, kStorageColorUsage,
		                    rhi::TextureAspect::color, screenSpace.ssrDenoisedImage, screenSpace.ssrDenoisedView, &kSSRClearBlack);
		if (hybrid) createRtgiTargets();
		createImageResource(rhi::TextureFormat::d32Sfloat, shadow.shadowAtlasExtent,
		                    rhi::TextureUsageFlags::depthAttachment | rhi::TextureUsageFlags::sampled,
		                    rhi::TextureAspect::depth, shadow.shadowAtlasImage, shadow.shadowAtlasView, nullptr);
		return Change::full;
	}
}
