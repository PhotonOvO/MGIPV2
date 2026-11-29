#include "RadianceCache.h"

#include "../ArgumentTables.h"

namespace demo
{
	bool RadianceCache::initialize(rhi::Device& device)
	{
		shutdown(device);
		for (uint32_t i = 0; i < 2u; ++i)
		{
			m_buffers[i] = device.createBuffer(rhi::BufferDesc{
				.size = static_cast<uint64_t>(kEntryCount) * kEntryBytes,
				.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::transferDst,
				.memoryUsage = rhi::MemoryUsage::gpuOnly,
				.debugName = i == 0u ? "RadianceCache.A" : "RadianceCache.B",
				.structuredElementStride = kEntryBytes,
			});
		}
		return isReady();
	}

	void RadianceCache::shutdown(rhi::Device& device)
	{
		for (uint32_t i = 0; i < 2u; ++i)
		{
			if (!m_buffers[i].isNull())
			{
				device.destroyBuffer(m_buffers[i]);
			}
			m_buffers[i] = {};
		}
	}
} // namespace demo
