#include "DirectLightingRenderer.h"

#include "../../RenderDevice.h"
#include "../../../rhi/RHIDevice.h"

namespace demo
{
	namespace
	{
		// Matches DirectReservoir in shaders/intro/intro_restir_di.slang: three float4 rows, so the
		// MSL stride (48 B, 16-byte aligned) is the same on every backend.
		constexpr uint64_t kReservoirBytes = 48u;
	}

	bool DirectLightingRenderer::ensure(RenderDevice& renderDevice, rhi::Extent2D extent,
	                                    uint32_t lightLayoutRevision)
	{
		if (!renderDevice.hasRHIDevice() || extent.width == 0u || extent.height == 0u)
		{
			return false;
		}
		rhi::Device& device = renderDevice.getRHIDevice();
		const uint64_t capacity = static_cast<uint64_t>(extent.width) * extent.height;
		const bool resize = m_buffers.history.isNull() || m_buffers.extent.width != extent.width
			|| m_buffers.extent.height != extent.height || m_buffers.capacity != capacity;
		if (resize)
		{
			if (!m_buffers.history.isNull())
			{
				device.destroyBuffer(m_buffers.history);
			}
			m_buffers.history = device.createBuffer(rhi::BufferDesc{
				.size = capacity * kReservoirBytes,
				.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::transferDst,
				.memoryUsage = rhi::MemoryUsage::gpuOnly,
				.debugName = "ReSTIR.DirectReservoirs",
				.structuredElementStride = static_cast<uint32_t>(kReservoirBytes),
			});
			m_buffers.extent = extent;
			m_buffers.capacity = capacity;
			m_buffers.valid = !m_buffers.history.isNull();
			m_buffers.lastLightLayoutRevision = lightLayoutRevision;
			m_clearPending = m_buffers.valid;
			return m_buffers.valid;
		}
		if (lightLayoutRevision != m_buffers.lastLightLayoutRevision)
		{
			// Stored light indices no longer name the same lights; invalidate instead of shading a
			// stale light (C-DI-1).
			m_buffers.lastLightLayoutRevision = lightLayoutRevision;
			m_clearPending = true;
		}
		return m_buffers.valid;
	}

	void DirectLightingRenderer::shutdown(RenderDevice& renderDevice)
	{
		if (renderDevice.hasRHIDevice() && !m_buffers.history.isNull())
		{
			renderDevice.getRHIDevice().destroyBuffer(m_buffers.history);
		}
		m_buffers = {};
		m_clearPending = false;
	}
} // namespace demo
