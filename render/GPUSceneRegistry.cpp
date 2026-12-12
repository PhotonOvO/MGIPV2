#include "GPUSceneRegistry.h"

#include "../common/Common.h"
#include "../rhi/RHICommandBuffer.h"
#include "../rhi/RHIDevice.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <span>

namespace demo
{
	namespace
	{
		constexpr uint64_t kBufferCopyAlignment = 4u;
		constexpr uint64_t kMinimumStagingCapacity = 4096u;

		static_assert(sizeof(shaderio::GPUSceneObject) % kBufferCopyAlignment == 0u);
		static_assert(sizeof(shaderio::GPUCullObject) % kBufferCopyAlignment == 0u);

		uint64_t alignStagingOffset(uint64_t offset)
		{
			ASSERT(offset <= std::numeric_limits<uint64_t>::max() - (kBufferCopyAlignment - 1u),
			       "GPUSceneRegistry staging offset overflow");
			return (offset + kBufferCopyAlignment - 1u) & ~(kBufferCopyAlignment - 1u);
		}

		glm::vec4 packRow(const glm::mat4& matrix, int row)
		{
			return glm::vec4(matrix[0][row], matrix[1][row], matrix[2][row], matrix[3][row]);
		}

		template <typename T>
		uint64_t requiredStagingBytesForRanges(
			uint64_t stagingOffset,
			std::span<const GPUSceneRegistry::DirtyRange> ranges)
		{
			for (const GPUSceneRegistry::DirtyRange& range : ranges)
			{
				const uint64_t byteCount = sizeof(T) * static_cast<uint64_t>(range.count);
				stagingOffset = alignStagingOffset(stagingOffset);
				ASSERT(stagingOffset <= std::numeric_limits<uint64_t>::max() - byteCount,
				       "GPUSceneRegistry staging size overflow");
				stagingOffset += byteCount;
			}
			return stagingOffset;
		}

		template <typename T>
		uint64_t copyRangesToGpu(rhi::ComputeEncoder& copy,
		                         void* stagingMapped,
		                         uint64_t stagingCapacityBytes,
		                         rhi::BufferHandle stagingBufferHandle,
		                         uint64_t stagingOffset,
		                         const std::vector<T>& source,
		                         rhi::BufferHandle destinationBuffer,
		                         std::span<const GPUSceneRegistry::DirtyRange> ranges)
		{
			for (const GPUSceneRegistry::DirtyRange& range : ranges)
			{
				const uint64_t byteCount = sizeof(T) * static_cast<uint64_t>(range.count);
				const uint64_t sourceOffset = alignStagingOffset(stagingOffset);
				ASSERT(sourceOffset <= stagingCapacityBytes
				           && byteCount <= stagingCapacityBytes - sourceOffset,
				       "GPUSceneRegistry staging slice exceeds the mapped upload buffer");
				std::memcpy(static_cast<std::byte*>(stagingMapped) + sourceOffset,
				            source.data() + range.startIndex,
				            static_cast<size_t>(byteCount));

				copy.copyBuffer(stagingBufferHandle,
				                sourceOffset,
				                destinationBuffer,
				                sizeof(T) * static_cast<uint64_t>(range.startIndex),
				                byteCount);
				stagingOffset = sourceOffset + byteCount;
			}
			return stagingOffset;
		}
	} // namespace

	void GPUSceneRegistry::init(rhi::Device* rhiDevice, uint32_t updateSlotCount)
	{
		m_rhiDevice = rhiDevice;
		m_updateSlots.resize(updateSlotCount);
	}

	void GPUSceneRegistry::deinit()
	{
		clear();
		if (m_rhiDevice != nullptr)
		{
			const auto release = [this](Staging& staging)
			{
				if (!staging.buffer.isNull())
				{
					if (staging.mapped)
						m_rhiDevice->unmapBuffer(staging.buffer);
					m_rhiDevice->destroyBuffer(staging.buffer);
				}
				staging = {};
			};
			release(m_initialStaging);
			for (auto& slot : m_updateSlots)
				release(slot);
			if (!m_objectBufferRHI.isNull()) m_rhiDevice->destroyBuffer(m_objectBufferRHI);
			if (!m_cullObjectBufferRHI.isNull()) m_rhiDevice->destroyBuffer(m_cullObjectBufferRHI);
		}
		m_updateSlots.clear();
		m_objectBufferRHI = {};
		m_cullObjectBufferRHI = {};
		m_objectBufferAddress = {};
		m_cullObjectBufferAddress = {};
		m_capacity = 0;
		m_gpuBuffersInitialized = false;
		m_rhiDevice = nullptr;
	}

	void GPUSceneRegistry::clear()
	{
		m_pendingUpload = {};
		m_lastUpload = {};
		m_freeList.clear();
		if (m_slots.empty())
		{
			m_slots.resize(1);
		}
		m_slots[0] = {};
		for (uint32_t objectID = 1u; objectID < static_cast<uint32_t>(m_slots.size()); ++objectID)
		{
			ObjectSlot& slot = m_slots[objectID];
			slot.occupied = false;
			slot.generation = nextGeneration(slot.generation);
			slot.denseIndex = UINT32_MAX;
			slot.desc = {};
			slot.gpuObject = {};
			slot.cullObject = {};
		}
		for (uint32_t objectID = static_cast<uint32_t>(m_slots.size()); objectID-- > 1u;)
		{
			m_freeList.push_back(objectID);
		}
		m_totalsDirty = true;
		m_denseSlotIds.clear();
		m_dirtyFlags.clear();
		m_dirtyDenseIndices.clear();
		m_sortedDirtyIndices.clear();
		m_dirtyRanges.clear();
		m_gpuObjects.clear();
		m_cullObjects.clear();
		m_dirty = true;
		m_requiresFullUpload = true;
	}

	void GPUSceneRegistry::prepareRegistration()
	{
		m_totalsDirty = true;
		if (m_denseSlotIds.size() >= m_meshKeys.capacity() || m_denseSlotIds.size() >= m_materialKeys.capacity())
		{
			const auto capacity = std::max<size_t>(64u, m_denseSlotIds.size() * 2u);
			m_meshKeys.reserve(capacity);
			m_materialKeys.reserve(capacity);
		}
		m_dirtyFlags.push_back(0u);
	}

	GPUSceneObjectHandle GPUSceneRegistry::registerObject(const GPUSceneRegistrationDesc& desc)
	{
		uint32_t objectID = 0;
		if (!m_freeList.empty())
		{
			objectID = m_freeList.back();
			m_freeList.pop_back();
		}
		else
		{
			objectID = static_cast<uint32_t>(m_slots.size());
			m_slots.push_back(ObjectSlot{});
			m_slots.back().generation = 1u;
		}

		ObjectSlot& slot = m_slots[objectID];
		if (slot.generation == 0u)
		{
			slot.generation = 1u;
		}
		prepareRegistration();
		slot.occupied = true;
		slot.denseIndex = static_cast<uint32_t>(m_gpuObjects.size());
		slot.desc = desc;
		slot.gpuObject = packSceneObject(desc);
		slot.cullObject = packCullObject(desc);

		m_denseSlotIds.push_back(objectID);
		m_gpuObjects.push_back(slot.gpuObject);
		m_cullObjects.push_back(slot.cullObject);
		markDirtyDenseIndex(slot.denseIndex);
		m_dirty = true;
		return GPUSceneObjectHandle{
			.index = objectID,
			.generation = slot.generation,
		};
	}

	GPUSceneRemoveResult GPUSceneRegistry::removeObject(GPUSceneObjectHandle object)
	{
		if (!isLiveHandle(object))
		{
			return {};
		}

		const uint32_t objectID = object.index;
		ObjectSlot& slot = m_slots[objectID];
		const uint32_t denseIndex = slot.denseIndex;
		const uint32_t lastDenseIndex = static_cast<uint32_t>(m_gpuObjects.size() - 1u);
		GPUSceneRemoveResult result{
			.removed = true,
			.removedObject = object,
			.removedDenseIndex = denseIndex,
		};
		if (denseIndex != lastDenseIndex)
		{
			m_gpuObjects[denseIndex] = m_gpuObjects[lastDenseIndex];
			m_cullObjects[denseIndex] = m_cullObjects[lastDenseIndex];
			const uint32_t movedObjectID = m_denseSlotIds[lastDenseIndex];
			m_denseSlotIds[denseIndex] = movedObjectID;
			m_slots[movedObjectID].denseIndex = denseIndex;
			result.movedObject = GPUSceneObjectHandle{
				.index = movedObjectID,
				.generation = m_slots[movedObjectID].generation,
			};
			result.movedFromDenseIndex = lastDenseIndex;
			result.movedToDenseIndex = denseIndex;
			markDirtyDenseIndex(denseIndex);
		}

		m_gpuObjects.pop_back();
		m_cullObjects.pop_back();
		m_denseSlotIds.pop_back();
		m_dirtyFlags.pop_back();
		m_totalsDirty = true;
		m_dirtyDenseIndices.erase(
			std::remove_if(
				m_dirtyDenseIndices.begin(),
				m_dirtyDenseIndices.end(),
				[this](uint32_t dirtyDenseIndex)
				{
					return dirtyDenseIndex >= m_gpuObjects.size();
				}),
			m_dirtyDenseIndices.end());

		slot.occupied = false;
		slot.generation = nextGeneration(slot.generation);
		slot.denseIndex = UINT32_MAX;
		slot.desc = {};
		slot.gpuObject = {};
		slot.cullObject = {};
		m_freeList.push_back(objectID);
		m_dirty = !m_dirtyDenseIndices.empty() || m_requiresFullUpload;
		return result;
	}

	GPUSceneTotals GPUSceneRegistry::logicalTotals()
	{
		if (!m_totalsDirty) return m_totals;
		m_meshKeys.clear();
		m_materialKeys.clear();
		m_totals = {.instances = getObjectCount()};
		for (const auto id : m_denseSlotIds)
		{
			const auto& desc = m_slots[id].desc;
			if (desc.meshHandle) m_meshKeys.push_back(packMeshHandleKey(desc.meshHandle));
			if (desc.materialIndex != UINT32_MAX) m_materialKeys.push_back(desc.materialIndex);
			m_totals.triangles += desc.indexCount / 3u;
		}
		const auto distinct = [](auto& keys)
		{
			std::sort(keys.begin(), keys.end());
			return static_cast<uint32_t>(std::unique(keys.begin(), keys.end()) - keys.begin());
		};
		m_totals.meshes = distinct(m_meshKeys);
		m_totals.materials = distinct(m_materialKeys);
		m_totalsDirty = false;
		return m_totals;
	}

	bool GPUSceneRegistry::applyDelta(const GPUSceneDelta& delta)
	{
		if (!isLiveHandle(delta.handle)) return false;
		auto& slot = m_slots[delta.handle.index];
		auto& desc = slot.desc;
		if (desc.transform == delta.transform && desc.boundsSphere == delta.boundsSphere &&
		    desc.visible == delta.visible && desc.materialIndex == delta.materialIndex &&
		    desc.flags == delta.flags)
			return true;
		m_totalsDirty |= desc.materialIndex != delta.materialIndex;
		desc.transform = delta.transform;
		desc.boundsSphere = delta.boundsSphere;
		desc.visible = delta.visible;
		desc.materialIndex = delta.materialIndex;
		desc.flags = delta.flags;
		rebuildPackedObject(delta.handle.index);
		markDirtyDenseIndex(slot.denseIndex);
		m_dirty = true;
		return true;
	}

	bool GPUSceneRegistry::updateTransform(GPUSceneObjectHandle object,
	                                       const glm::mat4& newTransform,
	                                       const glm::vec4& newBoundsSphere)
	{
		if (!isLiveHandle(object)) return false;
		const auto& d = m_slots[object.index].desc;
		return applyDelta({object, newTransform, newBoundsSphere, d.visible, d.materialIndex, d.flags});
	}

	bool GPUSceneRegistry::registerObjectAt(
		GPUSceneObjectHandle object,
		const GPUSceneRegistrationDesc& desc)
	{
		if (object.index == 0u || object.generation == 0u)
		{
			return false;
		}
		if (object.index >= m_slots.size())
		{
			m_slots.resize(static_cast<size_t>(object.index) + 1u);
		}
		ObjectSlot& slot = m_slots[object.index];
		if (slot.occupied)
		{
			return false;
		}

		prepareRegistration();
		slot.occupied = true;
		slot.generation = object.generation;
		slot.denseIndex = static_cast<uint32_t>(m_gpuObjects.size());
		slot.desc = desc;
		slot.gpuObject = packSceneObject(desc);
		slot.cullObject = packCullObject(desc);
		m_denseSlotIds.push_back(object.index);
		m_gpuObjects.push_back(slot.gpuObject);
		m_cullObjects.push_back(slot.cullObject);
		markDirtyDenseIndex(slot.denseIndex);
		m_dirty = true;

		m_freeList.erase(
			std::remove(m_freeList.begin(), m_freeList.end(), object.index),
			m_freeList.end());
		return true;
	}

	bool GPUSceneRegistry::updateTransform(GPUSceneObjectHandle object,
	                                       const glm::mat4& newTransform)
	{
		if (!isLiveHandle(object))
		{
			return false;
		}

		const ObjectSlot& slot = m_slots[object.index];
		glm::vec4 transformedSphere = slot.desc.boundsSphere;
		const float determinant = glm::determinant(slot.desc.transform);
		if (std::isfinite(determinant) && std::abs(determinant) > 1.0e-8f)
		{
			const glm::mat4 delta = newTransform * glm::inverse(slot.desc.transform);
			const glm::vec4 center = delta * glm::vec4(glm::vec3(slot.desc.boundsSphere), 1.0f);
			const float scale = std::max({
				glm::length(glm::vec3(delta[0])),
				glm::length(glm::vec3(delta[1])),
				glm::length(glm::vec3(delta[2])),
			});
			if (std::isfinite(center.x) && std::isfinite(center.y) &&
				std::isfinite(center.z) && std::isfinite(scale))
			{
				transformedSphere = glm::vec4(
					glm::vec3(center), slot.desc.boundsSphere.w * scale);
			}
		}
		return updateTransform(object, newTransform, transformedSphere);
	}

	bool GPUSceneRegistry::updateVisibility(GPUSceneObjectHandle object, bool visible)
	{
		if (!isLiveHandle(object)) return false;
		const auto& d = m_slots[object.index].desc;
		return applyDelta({object, d.transform, d.boundsSphere, visible, d.materialIndex, d.flags});
	}

	bool GPUSceneRegistry::updateMaterialBinding(GPUSceneObjectHandle object, uint32_t materialIndex, uint32_t flags)
	{
		if (!isLiveHandle(object)) return false;
		const auto& d = m_slots[object.index].desc;
		return applyDelta({object, d.transform, d.boundsSphere, d.visible, materialIndex, flags});
	}

	bool GPUSceneRegistry::isLiveObject(GPUSceneObjectHandle object) const
	{
		return isLiveHandle(object);
	}

	bool GPUSceneRegistry::tryGetRegistrationDesc(
		GPUSceneObjectHandle object,
		GPUSceneRegistrationDesc& outDesc) const
	{
		if (!isLiveHandle(object))
		{
			return false;
		}
		outDesc = m_slots[object.index].desc;
		return true;
	}

	bool GPUSceneRegistry::tryGetDenseIndex(GPUSceneObjectHandle object, uint32_t& outDenseIndex) const
	{
		if (!isLiveHandle(object))
		{
			return false;
		}
		outDenseIndex = m_slots[object.index].denseIndex;
		return true;
	}

	bool GPUSceneRegistry::isLiveHandle(GPUSceneObjectHandle object) const
	{
		return object.index != 0u
			&& object.index < m_slots.size()
			&& m_slots[object.index].occupied
			&& m_slots[object.index].generation == object.generation;
	}

	uint32_t GPUSceneRegistry::nextGeneration(uint32_t generation)
	{
		++generation;
		return generation == 0u ? 1u : generation;
	}

	void GPUSceneRegistry::recordInitialUpload(rhi::CommandBuffer& cmd)
	{
		recordUpload(cmd, m_initialStaging);
	}

	void GPUSceneRegistry::recordUpdates(rhi::CommandBuffer& cmd, uint32_t retiredSlot)
	{
		ASSERT(retiredSlot < m_updateSlots.size(), "GPUSceneRegistry invalid staging slot");
		recordUpload(cmd, m_updateSlots.at(retiredSlot));
	}

	std::span<const GPUSceneRegistry::DirtyRange> GPUSceneRegistry::plannedRanges(uint32_t capacity)
	{
		if (!m_dirty || getObjectCount() == 0u) return {};
		if (!m_requiresFullUpload && getObjectCount() <= capacity) return buildDirtyRanges();
		m_fullRange = {0u, getObjectCount()};
		return {&m_fullRange, 1u};
	}

	uint64_t GPUSceneRegistry::stagingBytes(std::span<const DirtyRange> ranges)
	{
		const auto objects = requiredStagingBytesForRanges<shaderio::GPUSceneObject>(0u, ranges);
		return requiredStagingBytesForRanges<shaderio::GPUCullObject>(objects, ranges);
	}

	void GPUSceneRegistry::recordUpload(rhi::CommandBuffer& cmd, Staging& staging)
	{
		m_pendingUpload = {};
		const uint32_t objectCount = static_cast<uint32_t>(m_gpuObjects.size());
		if (!m_dirty || objectCount == 0)
			return;

		ensureCapacity(objectCount);
		const auto dirtyRanges = plannedRanges(m_capacity);
		const uint64_t requiredStagingBytes = stagingBytes(dirtyRanges);
		ASSERT(requiredStagingBytes > 0u, "GPUSceneRegistry dirty upload must contain at least one staging slice");
		ensureStagingCapacity(staging, requiredStagingBytes);

		// executeImmediateUpload and the normal frame submit both target the graphics
		// queue. A barrier at the head of this later submission therefore orders prior
		// compute/vertex shader readers before transfer overwrites of the shared buffers.
		// Newly allocated destination buffers have no prior readers and skip this WAR edge.
		if (m_gpuBuffersInitialized)
		{
			cmd.barrier(rhi::StageFlags::compute | rhi::StageFlags::vertexShader,
			            rhi::StageFlags::transfer,
			            rhi::HazardFlags::readBeforeWrite);
		}

		rhi::ComputeEncoder* copy = cmd.beginComputePass();
		uint64_t stagingOffset = 0;
		stagingOffset = copyRangesToGpu(
			*copy,
			staging.mapped,
			staging.capacity,
			staging.buffer,
			stagingOffset,
			m_gpuObjects,
			m_objectBufferRHI,
			dirtyRanges);
		stagingOffset = copyRangesToGpu(
			*copy,
			staging.mapped,
			staging.capacity,
			staging.buffer,
			stagingOffset,
			m_cullObjects,
			m_cullObjectBufferRHI,
			dirtyRanges);
		ASSERT(stagingOffset <= requiredStagingBytes,
		       "GPUSceneRegistry staging cursor exceeded its precomputed upload size");
		cmd.endEncoding();
		cmd.barrier(rhi::StageFlags::transfer,
		            rhi::StageFlags::compute | rhi::StageFlags::vertexShader,
		            rhi::HazardFlags::bufferWrites);

		const auto flush = m_rhiDevice->flushMappedBufferRange(staging.buffer, 0, stagingOffset);
		ASSERT(flush || flush.error.code == rhi::RHIErrorCode::unsupported,
		       "GPUSceneRegistry failed to flush staging writes");
		m_pendingUpload = {stagingOffset, static_cast<uint32_t>(dirtyRanges.size()), m_requiresFullUpload};
	}

	void GPUSceneRegistry::commitUpdates() noexcept
	{
		m_lastUpload = m_pendingUpload;
		if (std::getenv("MGIP_FRAME_TRACE") != nullptr)
			std::fprintf(stderr, "[SceneUpload] committed objects=%zu ranges=%u bytes=%llu full=%d\n",
			             m_gpuObjects.size(), m_lastUpload.rangeCount,
			             static_cast<unsigned long long>(m_lastUpload.bytes), m_lastUpload.full ? 1 : 0);
		m_pendingUpload = {};
		m_dirty = false;
		m_requiresFullUpload = false;
		if (m_lastUpload.bytes != 0)
			m_gpuBuffersInitialized = true;
		for (const auto dense : m_dirtyDenseIndices) m_dirtyFlags[dense] = 0u;
		m_dirtyDenseIndices.clear();
	}

	void GPUSceneRegistry::prepareGpuStorage()
	{
		const uint32_t objectCount = static_cast<uint32_t>(m_gpuObjects.size());
		if (objectCount == 0u)
		{
			return;
		}
		ensureCapacity(objectCount);
		const std::array<DirtyRange, 1> ranges{{DirtyRange{0u, objectCount}}};
		const uint64_t requiredStagingBytes = stagingBytes(ranges);
		ensureStagingCapacity(m_initialStaging, requiredStagingBytes);
		for (auto& slot : m_updateSlots)
			ensureStagingCapacity(slot, requiredStagingBytes);
	}

	void GPUSceneRegistry::prepareUpdates(uint32_t updateCount)
	{
		const size_t required = m_dirtyDenseIndices.size() +
			static_cast<size_t>(updateCount);
		if (required > m_dirtyDenseIndices.capacity())
		{
			m_dirtyDenseIndices.reserve(required);
		}
		if (required > m_sortedDirtyIndices.capacity())
		{
			m_sortedDirtyIndices.reserve(required);
		}
		if (required > m_dirtyRanges.capacity())
		{
			m_dirtyRanges.reserve(required);
		}
	}

	std::vector<rhi::ResourceHandle> GPUSceneRegistry::ownedResourceHandles() const
	{
		std::vector<rhi::ResourceHandle> result;
		result.reserve(3u + m_updateSlots.size());
		const auto append = [&result](rhi::BufferHandle handle)
		{
			if (!handle.isNull())
			{
				result.push_back(rhi::ResourceHandle{
					.kind = rhi::ResourceKind::Buffer,
					.index = handle.index,
					.generation = handle.generation,
				});
			}
		};
		append(m_objectBufferRHI);
		append(m_cullObjectBufferRHI);
		append(m_initialStaging.buffer);
		for (const auto& slot : m_updateSlots)
			append(slot.buffer);
		return result;
	}

	void GPUSceneRegistry::ensureCapacity(uint32_t requiredCount)
	{
		if (requiredCount <= m_capacity)
		{
			return;
		}

		ASSERT(m_rhiDevice != nullptr, "GPUSceneRegistry requires an RHI device for buffer allocation");
		const uint32_t newCapacity = std::max(requiredCount, std::max(64u, m_capacity * 2u));
		if (!m_objectBufferRHI.isNull()) m_rhiDevice->destroyBuffer(m_objectBufferRHI);
		if (!m_cullObjectBufferRHI.isNull()) m_rhiDevice->destroyBuffer(m_cullObjectBufferRHI);
		m_objectBufferRHI = {};
		m_cullObjectBufferRHI = {};

		m_objectBufferRHI = m_rhiDevice->createBuffer(rhi::BufferDesc{
			.size = sizeof(shaderio::GPUSceneObject) * static_cast<uint64_t>(newCapacity),
			.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::transferDst
			         | rhi::BufferUsageFlags::transferSrc,
			.memoryUsage = rhi::MemoryUsage::gpuOnly,
			.allowGpuAddress = true,
			.debugName = "GPUSceneRegistry.objects",
		});
		m_objectBufferAddress = m_rhiDevice->getBufferGpuAddress(m_objectBufferRHI);
		m_cullObjectBufferRHI = m_rhiDevice->createBuffer(rhi::BufferDesc{
			.size = sizeof(shaderio::GPUCullObject) * static_cast<uint64_t>(newCapacity),
			.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::transferDst
			         | rhi::BufferUsageFlags::transferSrc,
			.memoryUsage = rhi::MemoryUsage::gpuOnly,
			.allowGpuAddress = true,
			.debugName = "GPUSceneRegistry.cullObjects",
		});
		m_cullObjectBufferAddress = m_rhiDevice->getBufferGpuAddress(m_cullObjectBufferRHI);
		m_capacity = newCapacity;
		m_requiresFullUpload = true;
		m_gpuBuffersInitialized = false;
	}

	void GPUSceneRegistry::ensureStagingCapacity(Staging& staging, uint64_t requiredBytes)
	{
		if (requiredBytes <= staging.capacity
			&& !staging.buffer.isNull()
			&& staging.mapped != nullptr)
		{
			return;
		}

		ASSERT(m_rhiDevice != nullptr, "GPUSceneRegistry requires an RHI device for staging allocation");
		ASSERT(requiredBytes > 0u, "GPUSceneRegistry staging allocation must be non-empty");

		uint64_t newCapacityBytes =
			std::max(kMinimumStagingCapacity, staging.capacity);
		while (newCapacityBytes < requiredBytes)
		{
			if (newCapacityBytes > std::numeric_limits<uint64_t>::max() / 2u)
			{
				newCapacityBytes = requiredBytes;
				break;
			}
			newCapacityBytes *= 2u;
		}
		newCapacityBytes = alignStagingOffset(std::max(newCapacityBytes, requiredBytes));

		if (!staging.buffer.isNull() && staging.mapped != nullptr)
		{
			m_rhiDevice->unmapBuffer(staging.buffer);
		}
		if (!staging.buffer.isNull())
		{
			m_rhiDevice->destroyBuffer(staging.buffer);
		}
		staging = {};
		staging.buffer = m_rhiDevice->createBuffer(rhi::BufferDesc{
			.size = newCapacityBytes,
			.usage = rhi::BufferUsageFlags::transferSrc,
			.memoryUsage = rhi::MemoryUsage::cpuToGpu,
			.debugName = "GPUSceneRegistry.staging",
		});
		staging.mapped = m_rhiDevice->mapBuffer(staging.buffer);
		ASSERT(staging.mapped != nullptr, "GPUSceneRegistry staging buffer mapping failed");
		staging.capacity = newCapacityBytes;
	}

	void GPUSceneRegistry::markDirtyDenseIndex(uint32_t denseIndex)
	{
		if (denseIndex >= m_gpuObjects.size())
		{
			return;
		}

		if (!m_dirtyFlags[denseIndex])
		{
			m_dirtyDenseIndices.push_back(denseIndex);
			m_dirtyFlags[denseIndex] = 1u;
		}
	}

	std::span<const GPUSceneRegistry::DirtyRange> GPUSceneRegistry::buildDirtyRanges()
	{
		if (m_dirtyDenseIndices.empty())
		{
			return {};
		}

		m_sortedDirtyIndices.assign(
			m_dirtyDenseIndices.begin(), m_dirtyDenseIndices.end());
		std::sort(m_sortedDirtyIndices.begin(), m_sortedDirtyIndices.end());

		m_dirtyRanges.clear();
		uint32_t rangeStart = m_sortedDirtyIndices.front();
		uint32_t previous = m_sortedDirtyIndices.front();
		for (size_t i = 1; i < m_sortedDirtyIndices.size(); ++i)
		{
			const uint32_t current = m_sortedDirtyIndices[i];
			if (current == previous + 1u)
			{
				previous = current;
				continue;
			}

			m_dirtyRanges.push_back(DirtyRange{
				.startIndex = rangeStart,
				.count = previous - rangeStart + 1u,
			});
			rangeStart = current;
			previous = current;
		}

		m_dirtyRanges.push_back(DirtyRange{
			.startIndex = rangeStart,
			.count = previous - rangeStart + 1u,
		});
		return m_dirtyRanges;
	}

	void GPUSceneRegistry::rebuildPackedObject(uint32_t objectID)
	{
		ObjectSlot& slot = m_slots[objectID];
		slot.gpuObject = packSceneObject(slot.desc);
		slot.cullObject = packCullObject(slot.desc);
		m_gpuObjects[slot.denseIndex] = slot.gpuObject;
		m_cullObjects[slot.denseIndex] = slot.cullObject;
	}

	shaderio::GPUSceneObject GPUSceneRegistry::packSceneObject(const GPUSceneRegistrationDesc& desc)
	{
		shaderio::GPUSceneObject object{};
		object.worldMatrixRows[0] = packRow(desc.transform, 0);
		object.worldMatrixRows[1] = packRow(desc.transform, 1);
		object.worldMatrixRows[2] = packRow(desc.transform, 2);
		object.boundsSphere = desc.boundsSphere;
		object.materialIndex = desc.materialIndex;
		object.meshIndex = desc.meshIndex;
		object.flags = desc.flags;
		return object;
	}

	shaderio::GPUCullObject GPUSceneRegistry::packCullObject(const GPUSceneRegistrationDesc& desc)
	{
		shaderio::GPUCullObject object{
			.sphereCenterRadius = desc.boundsSphere,
			.indexCount = desc.visible ? desc.indexCount : 0u,
			.firstIndex = desc.firstIndex,
			.vertexOffset = desc.vertexOffset,
			.flags = desc.flags,
		};

		// A hidden object keeps no level ranges, so it cannot become visible through a stale chain.
		const uint32_t levelCount = desc.visible
			? std::min(desc.lodLevelCount, static_cast<uint32_t>(shaderio::LGPUCullDerivedLodCount))
			: 0u;
		object.lodLevelCount = levelCount;
		// Registration carries the asset-relative level offset; the shared index buffer holds the
		// derived levels directly after the source range, so the drawable offset is
		// firstIndex + sourceIndexCount + levelOffset.
		const uint32_t derivedBase = desc.firstIndex + desc.indexCount;
		for(uint32_t level = 0u; level < levelCount; ++level)
		{
			object.lodLevels[level] = shaderio::GPUCullLodRange{
				.firstIndex = derivedBase + desc.lodLevels[level].firstIndex,
				.indexCount = desc.lodLevels[level].indexCount,
				.geometricError = desc.lodLevels[level].geometricError,
			};
		}
		return object;
	}
} // namespace demo
