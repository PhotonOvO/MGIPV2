#include "RTSignalRegistry.h"

#include "../../rhi/RHIDevice.h"

#include <algorithm>

namespace demo
{
	namespace
	{
		rhi::Extent2D scaledExtent(rhi::Extent2D extent, float scale)
		{
			const float s = std::clamp(scale, 0.05f, 1.0f);
			const uint32_t w = std::max(1u, static_cast<uint32_t>(static_cast<float>(extent.width) * s));
			const uint32_t h = std::max(1u, static_cast<uint32_t>(static_cast<float>(extent.height) * s));
			return {w, h};
		}

		void createTarget(rhi::Device& device, rhi::Extent2D extent, const char* name,
		                  rhi::TextureHandle& outImage, rhi::TextureViewHandle& outView)
		{
			outImage = device.createTexture(rhi::TextureDesc{
				.dimension = rhi::TextureDimension::e2D,
				.format = rhi::TextureFormat::rgba16Sfloat,
				.usage = rhi::TextureUsageFlags::storage | rhi::TextureUsageFlags::sampled
					| rhi::TextureUsageFlags::transferSrc | rhi::TextureUsageFlags::transferDst,
				.extent = {extent.width, extent.height, 1u},
				.mipLevels = 1u,
				.arrayLayers = 1u,
				.debugName = name,
			});
			if (!outImage.isNull())
			{
				outView = device.createTextureView(rhi::TextureViewCreateDesc{
					.image = outImage,
					.format = rhi::TextureFormat::rgba16Sfloat,
					.viewType = rhi::ImageViewType::e2D,
					.aspect = rhi::TextureAspect::color,
					.levelCount = 1u,
					.layerCount = 1u,
					.debugName = name,
				});
			}
		}
	} // namespace

	RTSignalHandle RTSignalRegistry::create(rhi::Device& device, RTSignalClearSink& sink,
	                                        RTSignalKind kind, std::string_view name,
	                                        rhi::Extent2D renderExtent, float resolutionScale,
	                                        SignalPolicy policy)
	{
		RTSignal signal;
		signal.kind = kind;
		signal.name = name;
		signal.resolutionScale = std::clamp(resolutionScale, 0.05f, 1.0f);
		signal.extent = scaledExtent(renderExtent, signal.resolutionScale);
		signal.policy = policy;

		createTarget(device, signal.extent, "rt_signal_raw", signal.raw, signal.rawView);
		createTarget(device, signal.extent, "rt_signal_hist0", signal.history[0], signal.historyView[0]);
		createTarget(device, signal.extent, "rt_signal_hist1", signal.history[1], signal.historyView[1]);
		createTarget(device, signal.extent, "rt_signal_resolved", signal.resolved,
		             signal.resolvedView);

		if (signal.raw.isNull() || signal.history[0].isNull() || signal.history[1].isNull()
		    || signal.resolved.isNull())
		{
			return {};
		}

		// C-S-1: a private rgba16Sfloat target is initialised to 0xFFFF, which is NaN. Every target
		// is cleared here, inside create(), so no caller can forget it and poison the history.
		sink.clearSignalTarget(signal.raw, signal.rawView, "rt_signal_raw");
		sink.clearSignalTarget(signal.history[0], signal.historyView[0], "rt_signal_hist0");
		sink.clearSignalTarget(signal.history[1], signal.historyView[1], "rt_signal_hist1");
		sink.clearSignalTarget(signal.resolved, signal.resolvedView, "rt_signal_resolved");

		m_signals.push_back(signal);
		return {static_cast<uint32_t>(m_signals.size() - 1u), signal.generation};
	}

	void RTSignalRegistry::invalidate(RTSignalHandle handle)
	{
		RTSignal* signal = resolveMutable(handle);
		if (signal == nullptr)
		{
			return;
		}
		signal->generation += 1u;
		signal->validHistoryFrames = 0u;
	}

	const RTSignal* RTSignalRegistry::resolve(RTSignalHandle handle) const
	{
		if (!handle.valid() || handle.index >= m_signals.size())
		{
			return nullptr;
		}
		const RTSignal& signal = m_signals[handle.index];
		if (signal.generation != handle.generation)
		{
			return nullptr; // stale handle: rejected, never remapped (C-S-2)
		}
		return &signal;
	}

	RTSignal* RTSignalRegistry::resolveMutable(RTSignalHandle handle)
	{
		return const_cast<RTSignal*>(resolve(handle));
	}

	void RTSignalRegistry::release(rhi::Device& device)
	{
		for (RTSignal& signal : m_signals)
		{
			auto destroy = [&device](rhi::TextureHandle& image) {
				if (!image.isNull())
				{
					device.destroyTexture(image);
					image = {};
				}
			};
			destroy(signal.raw);
			destroy(signal.history[0]);
			destroy(signal.history[1]);
			destroy(signal.resolved);
			signal.rawView = {};
			signal.historyView[0] = {};
			signal.historyView[1] = {};
			signal.resolvedView = {};
		}
		m_signals.clear();
		m_pending.clear();
		m_stalledHistorySlots = 0u;
	}

	void RTSignalRegistry::retireHistorySlot(RTSignalHandle handle, uint32_t slot,
	                                         uint64_t submissionToken)
	{
		if (resolve(handle) == nullptr || slot > 1u)
		{
			return;
		}
		m_pending.push_back({handle.index, slot, submissionToken});
		m_stalledHistorySlots += 1u;
	}

	void RTSignalRegistry::onSubmissionComplete(uint64_t completedToken)
	{
		const auto keep = std::remove_if(m_pending.begin(), m_pending.end(),
		                                 [completedToken](const Retirement& r) {
			                                 return r.token <= completedToken;
		                                 });
		const uint32_t released = static_cast<uint32_t>(std::distance(keep, m_pending.end()));
		m_pending.erase(keep, m_pending.end());
		m_stalledHistorySlots = released > m_stalledHistorySlots
			? 0u
			: m_stalledHistorySlots - released;
	}
} // namespace demo
