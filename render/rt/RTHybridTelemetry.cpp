#include "RTHybridTelemetry.h"

#include "../Pass.h"
#include "../RenderDevice.h"
#include "../../rhi/RHICommandBuffer.h"
#include "../../rhi/RHIDevice.h"
#include "../../rhi/RHIEncoder.h"

#include <algorithm>
#include <cstring>

namespace demo
{
	namespace
	{
		constexpr uint64_t kCounterBytes =
			static_cast<uint64_t>(kHybridTelemetryWordCount) * sizeof(uint32_t);
	}

	bool RTHybridTelemetry::init(RenderDevice& renderDevice)
	{
		if (isReady())
		{
			return true;
		}
		if (!renderDevice.hasRHIDevice())
		{
			return false;
		}
		rhi::Device& device = renderDevice.getRHIDevice();
		m_counterBuffer = device.createBuffer(rhi::BufferDesc{
			.size = kCounterBytes,
			.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::transferSrc
				| rhi::BufferUsageFlags::transferDst,
			.memoryUsage = rhi::MemoryUsage::gpuOnly,
			.debugName = "Hybrid.TelemetryCounters",
		});
		if (m_counterBuffer.isNull())
		{
			shutdown(renderDevice);
			return false;
		}
		for (uint32_t i = 0u; i < kReadbackSlots; ++i)
		{
			m_readbackBuffers[i] = device.createBuffer(rhi::BufferDesc{
				.size = kCounterBytes,
				.usage = rhi::BufferUsageFlags::transferDst,
				.memoryUsage = rhi::MemoryUsage::gpuToCpu,
				.debugName = "Hybrid.TelemetryReadback",
			});
			if (m_readbackBuffers[i].isNull())
			{
				shutdown(renderDevice);
				return false;
			}
			m_writtenFrame[i] = 0u;
			m_slotWritten[i] = false;
		}
		m_countersCleared = false;
		m_snapshot = {};
		return true;
	}

	void RTHybridTelemetry::shutdown(RenderDevice& renderDevice)
	{
		m_snapshot = {};
		m_countersCleared = false;
		for (uint32_t i = 0u; i < kReadbackSlots; ++i)
		{
			m_slotWritten[i] = false;
			m_writtenFrame[i] = 0u;
		}
		if (!renderDevice.hasRHIDevice())
		{
			m_counterBuffer = {};
			m_readbackBuffers = {};
			return;
		}
		rhi::Device& device = renderDevice.getRHIDevice();
		auto destroy = [&device](rhi::BufferHandle& handle) {
			if (!handle.isNull())
			{
				device.destroyBuffer(handle);
				handle = {};
			}
		};
		destroy(m_counterBuffer);
		for (auto& buffer : m_readbackBuffers)
		{
			destroy(buffer);
		}
	}

	void RTHybridTelemetry::recordCopy(rhi::CommandBuffer& commandBuffer, uint64_t frameNumber)
	{
		if (!isReady())
		{
			return;
		}
		const uint32_t slot = static_cast<uint32_t>(frameNumber % kReadbackSlots);
		if (m_readbackBuffers[slot].isNull())
		{
			return;
		}
		// Several passes may ask for the snapshot in one frame (the SHaRC update pass and the trace
		// pass, whichever runs first). Capture once: re-recording would reset nothing but would add
		// a second copy and a second reset of the same slot.
		if (m_slotWritten[slot] && m_writtenFrame[slot] == frameNumber)
		{
			return;
		}
		// Zero the counters once, before the first copy, so cumulative totals start from 0
		// rather than from whatever the allocation happened to contain.
		if (!m_countersCleared)
		{
			rhi::ComputeEncoder* clear = commandBuffer.beginComputePass();
			clear->fillBuffer(m_counterBuffer, 0u, 0u, 0u);
			commandBuffer.endEncoding();
			commandBuffer.barrier(rhi::StageFlags::transfer, rhi::StageFlags::transfer,
			                      rhi::HazardFlags::bufferWrites);
			m_countersCleared = true;
		}
		rhi::ComputeEncoder* copy = commandBuffer.beginComputePass();
		copy->copyBuffer(m_counterBuffer, 0u, m_readbackBuffers[slot], 0u, kCounterBytes);
		commandBuffer.endEncoding();
		m_writtenFrame[slot] = frameNumber;
		m_slotWritten[slot] = true;
	}

	void RTHybridTelemetry::collect(rhi::Device& device, uint64_t frameNumber, uint32_t frameRingDepth)
	{
		if (!isReady())
		{
			return;
		}
		// A slot is safe to map once the frame that wrote it can no longer be in flight.
		// FrameScheduler::beginFrame waits for the same-ring frame, so `frameRingDepth`
		// frames of separation is exactly the existing completion guarantee. No waitIdle,
		// no token guess: if the slot is younger, keep the previous snapshot.
		const uint64_t minimumAge = std::max<uint64_t>(frameRingDepth, 1u);
		for (uint32_t slot = 0u; slot < kReadbackSlots; ++slot)
		{
			if (!m_slotWritten[slot] || m_readbackBuffers[slot].isNull())
			{
				continue;
			}
			if (frameNumber < m_writtenFrame[slot]
			    || frameNumber - m_writtenFrame[slot] < minimumAge)
			{
				continue;
			}
			if (const void* mapped = device.mapBuffer(m_readbackBuffers[slot]))
			{
				uint32_t words[kHybridTelemetryWordCount]{};
				std::memcpy(words, mapped, sizeof(words));
				device.unmapBuffer(m_readbackBuffers[slot]);
				m_snapshot.valid = true;
				m_snapshot.tracedDiffusePixels =
					words[static_cast<uint32_t>(HybridTelemetryCounter::tracedDiffusePixels)];
				m_snapshot.tracedSpecularPixels =
					words[static_cast<uint32_t>(HybridTelemetryCounter::tracedSpecularPixels)];
				m_snapshot.sharcQueries =
					words[static_cast<uint32_t>(HybridTelemetryCounter::sharcQueries)];
				m_snapshot.sharcHits =
					words[static_cast<uint32_t>(HybridTelemetryCounter::sharcHits)];
				m_snapshot.sharcEvictions =
					words[static_cast<uint32_t>(HybridTelemetryCounter::sharcEvictions)];
				m_snapshot.stageRecorded =
					words[static_cast<uint32_t>(HybridTelemetryCounter::stageRecorded)];
				m_snapshot.stageEarlyOut =
					words[static_cast<uint32_t>(HybridTelemetryCounter::stageEarlyOut)];
			}
			m_slotWritten[slot] = false;
			return;
		}
	}
} // namespace demo
