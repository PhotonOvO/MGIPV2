#include "ReferenceTarget.h"

#include "../RTSignalRegistry.h"
#include "../../../rhi/RHIDevice.h"

namespace demo
{
	bool ReferenceTarget::ensure(rhi::Device& device, RTSignalClearSink& sink, rhi::Extent2D extent)
	{
		if (extent.width == 0u || extent.height == 0u)
		{
			return false;
		}
		if (valid() && m_extent.width == extent.width && m_extent.height == extent.height)
		{
			return true;
		}

		if (!m_image.isNull())
		{
			release(device);
		}

		m_image = device.createTexture(rhi::TextureDesc{
			.dimension = rhi::TextureDimension::e2D,
			.format = rhi::TextureFormat::rgba16Sfloat,
			.usage = rhi::TextureUsageFlags::storage | rhi::TextureUsageFlags::sampled
				| rhi::TextureUsageFlags::transferSrc | rhi::TextureUsageFlags::transferDst,
			.extent = {extent.width, extent.height, 1u},
			.mipLevels = 1u,
			.arrayLayers = 1u,
			.debugName = "intro_reference_accum",
		});
		if (m_image.isNull())
		{
			return false;
		}

		m_view = device.createTextureView(rhi::TextureViewCreateDesc{
			.image = m_image,
			.format = rhi::TextureFormat::rgba16Sfloat,
			.viewType = rhi::ImageViewType::e2D,
			.aspect = rhi::TextureAspect::color,
			.levelCount = 1u,
			.layerCount = 1u,
			.debugName = "intro_reference_accum",
		});
		if (m_view.isNull())
		{
			release(device);
			return false;
		}

		m_extent = extent;
		// Never hand out a freshly created private target without clearing it.
		sink.clearSignalTarget(m_image, m_view, "intro_reference_accum");
		return true;
	}

	void ReferenceTarget::release(rhi::Device& device)
	{
		if (!m_view.isNull())
		{
			device.destroyTextureView(m_view);
			m_view = {};
		}
		if (!m_image.isNull())
		{
			device.destroyTexture(m_image);
			m_image = {};
		}
		m_extent = {};
	}
} // namespace demo
