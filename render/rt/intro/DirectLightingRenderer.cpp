#include "DirectLightingRenderer.h"

#include "../../RenderDevice.h"
#include "../../../rhi/RHIDevice.h"

namespace demo
{
	namespace
	{
		// Matches DirectReservoir in shaders/intro/intro_restir_di.slang: three 16-byte rows
		// (uint4 meta + float4 surface + float4 normal = 48 B, same stride on Metal/Vulkan/D3D12).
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
		const bool resize = m_buffers.history[0].isNull() || m_buffers.history[1].isNull()
			|| m_buffers.extent.width != extent.width
			|| m_buffers.extent.height != extent.height
			|| m_buffers.capacity != capacity;
		if (resize)
		{
			for (auto& buf : m_buffers.history)
			{
				if (!buf.isNull())
				{
					device.destroyBuffer(buf);
					buf = {};
				}
			}
			const char* names[2] = {"ReSTIR.DirectReservoirs0", "ReSTIR.DirectReservoirs1"};
			for (uint32_t i = 0u; i < 2u; ++i)
			{
				m_buffers.history[i] = device.createBuffer(rhi::BufferDesc{
					.size = capacity * kReservoirBytes,
					.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::transferDst,
					.memoryUsage = rhi::MemoryUsage::gpuOnly,
					.debugName = names[i],
					.structuredElementStride = static_cast<uint32_t>(kReservoirBytes),
				});
			}
			m_buffers.extent = extent;
			m_buffers.capacity = capacity;
			m_buffers.valid = !m_buffers.history[0].isNull() && !m_buffers.history[1].isNull();
			m_buffers.lastLightLayoutRevision = lightLayoutRevision;
			m_clearPending = m_buffers.valid;
			return m_buffers.valid;
		}
		if (lightLayoutRevision != m_buffers.lastLightLayoutRevision)
		{
			m_buffers.lastLightLayoutRevision = lightLayoutRevision;
			m_clearPending = true;
		}
		return m_buffers.valid;
	}

	void DirectLightingRenderer::shutdown(RenderDevice& renderDevice)
	{
		if (renderDevice.hasRHIDevice())
		{
			rhi::Device& device = renderDevice.getRHIDevice();
			for (auto& buf : m_buffers.history)
			{
				if (!buf.isNull())
				{
					device.destroyBuffer(buf);
					buf = {};
				}
			}
		}
		m_buffers = {};
		m_clearPending = false;
	}
} // namespace demo
