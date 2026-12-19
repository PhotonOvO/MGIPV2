#include "AccelerationStructureManager.h"

#include "../../common/logger.h"

#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <cstring>
#include <unordered_map>

namespace demo
{
	namespace
	{
		uint64_t alignUp(uint64_t value, uint64_t alignment) noexcept
		{
			return (value + alignment - 1u) & ~(alignment - 1u);
		}
	} // namespace

	void AccelerationStructureManager::destroyAll(rhi::Device& device)
	{
		if (!m_residencySet.isNull())
		{
			(void)device.destroyResidencySet(m_residencySet);
			m_residencySet = {};
		}
		if (!m_tlas.isNull())
		{
			device.destroyAccelerationStructure(m_tlas);
			m_tlas = {};
		}
		for (rhi::AccelerationStructureHandle& blas : m_blases)
		{
			if (!blas.isNull())
			{
				device.destroyAccelerationStructure(blas);
				blas = {};
			}
		}
		m_blases.clear();
		m_instances.clear();
		m_instanceByDraw.clear();
		m_tlasUpdateScratchBytes = 0;
	}

	void AccelerationStructureManager::shutdown(rhi::Device& device)
	{
		destroyAll(device);
		if (!m_instanceBuffer.isNull())
		{
			device.destroyBuffer(m_instanceBuffer);
			m_instanceBuffer = {};
			m_instanceBufferCapacity = 0;
		}
		if (!m_scratchBuffer.isNull())
		{
			device.destroyBuffer(m_scratchBuffer);
			m_scratchBuffer = {};
			m_scratchBufferCapacity = 0;
		}
	}

	void AccelerationStructureManager::ensureScratchCapacity(rhi::Device& device, uint64_t requiredBytes)
	{
		const uint64_t aligned = alignUp(std::max<uint64_t>(requiredBytes, 4096u), 256u);
		if (!m_scratchBuffer.isNull() && m_scratchBufferCapacity >= aligned)
		{
			return;
		}
		if (!m_scratchBuffer.isNull())
		{
			device.destroyBuffer(m_scratchBuffer);
			m_scratchBuffer = {};
		}
		m_scratchBuffer = device.createBuffer(rhi::BufferDesc{
			.size = aligned,
			.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::shaderDeviceAddress,
			.memoryUsage = rhi::MemoryUsage::gpuOnly,
			.allowGpuAddress = true,
			.debugName = "ASManager.Scratch",
		});
		m_scratchBufferCapacity = aligned;
	}

	void AccelerationStructureManager::rebuildResidencySet(rhi::Device& device)
	{
		if (!m_residencySet.isNull())
		{
			(void)device.destroyResidencySet(m_residencySet);
			m_residencySet = {};
		}
		if (m_tlas.isNull())
		{
			return;
		}
		std::vector<rhi::ResidencyResource> resources;
		resources.reserve(m_blases.size() + 3u);
		resources.push_back(rhi::residencyResource(m_tlas));
		for (rhi::AccelerationStructureHandle blas : m_blases)
		{
			if (blas.isValid())
			{
				resources.push_back(rhi::residencyResource(blas));
			}
		}
		if (m_instanceBuffer.isValid())
		{
			resources.push_back(rhi::residencyResource(m_instanceBuffer));
		}
		if (m_scratchBuffer.isValid())
		{
			resources.push_back(rhi::residencyResource(m_scratchBuffer));
		}
		auto created = device.createResidencySet(rhi::ResidencySetDesc{
			.maxResources = static_cast<uint32_t>(resources.size() + 16u),
			.debugName = "ASManager.ResidencySet",
		});
		if (!created.value.isValid())
		{
			return;
		}
		m_residencySet = created.value;
		(void)device.updateResidencySet(m_residencySet, rhi::ResidencyUpdateBatch{
			.add = resources,
			.remove = {},
		});
	}

	void AccelerationStructureManager::bindResidency(rhi::CommandBuffer& cmd) const
	{
		if (!m_residencySet.isNull())
		{
			(void)cmd.useResidencySet(m_residencySet);
		}
	}

	bool AccelerationStructureManager::rebuildScene(
		rhi::Device& device,
		const std::function<void(std::function<void(rhi::CommandBuffer&)>)>& executeUpload,
		std::span<const SceneUploadResult::SceneDrawRecord> drawRecords,
		const std::function<const MeshRecord*(MeshHandle)>& meshLookup,
		rhi::BufferHandle sharedVertexArray,
		rhi::BufferHandle sharedIndexArray)
	{
		const rhi::CapabilityReport caps = device.queryCapabilities();
		if (!caps.rayQueryInCompute || !executeUpload)
		{
			return false;
		}

		if (!m_tlas.isNull() || !m_blases.empty())
		{
			device.waitIdle();
		}
		destroyAll(device);

		struct BlasEntry
		{
			rhi::RTTriangleGeometryDesc geometry{};
			rhi::AccelerationStructureSizes sizes{};
		};
		std::vector<BlasEntry> blasEntries;
		std::unordered_map<uint64_t, uint32_t> meshKeyToBlas;

		struct PendingInstance
		{
			uint32_t blasIndex{0};
			glm::mat4 transform{1.0f};
			uint32_t customIndex{0};
			bool opaque{true};
		};
		std::vector<PendingInstance> pendingInstances;
		pendingInstances.reserve(drawRecords.size());
		m_instanceByDraw.assign(drawRecords.size(), UINT32_MAX);

		for (const auto& rec : drawRecords)
		{
			const MeshRecord* mesh = meshLookup(rec.meshHandle);
			if (mesh == nullptr || mesh->indexCount < 3u || mesh->vertexCount == 0u)
			{
				continue;
			}
			const rhi::BufferHandle vb = !mesh->vertexBuffer.isNull() ? mesh->vertexBuffer : sharedVertexArray;
			const rhi::BufferHandle ib = !mesh->indexBuffer.isNull() ? mesh->indexBuffer : sharedIndexArray;
			if (vb.isNull() || ib.isNull())
			{
				continue;
			}

			const uint64_t meshKey = packMeshHandleKey(rec.meshHandle);
			uint32_t blasIndex = 0u;
			const auto found = meshKeyToBlas.find(meshKey);
			if (found == meshKeyToBlas.end())
			{
				blasIndex = static_cast<uint32_t>(blasEntries.size());
				meshKeyToBlas.emplace(meshKey, blasIndex);

				BlasEntry entry{};
				entry.geometry = rhi::RTTriangleGeometryDesc{
					.vertexBuffer = vb,
					.vertexOffset = mesh->vertexBufferOffset,
					.vertexCount = mesh->vertexCount,
					.vertexStride = mesh->vertexStride,
					.indexBuffer = ib,
					.indexOffset = mesh->indexBufferOffset,
					.indexCount = mesh->indexCount,
					.indexFormat = rhi::IndexFormat::uint32,
					.flags = (rec.alphaMode == 0u)
						? rhi::RTGeometryFlags::opaque
						: rhi::RTGeometryFlags::noDuplicateAnyHitInvocation,
				};
				const rhi::AccelerationStructureBuildFlags blasFlags =
					rhi::AccelerationStructureBuildFlags::preferFastTrace
					| (caps.accelerationStructureCompaction
						   ? rhi::AccelerationStructureBuildFlags::allowCompaction
						   : rhi::AccelerationStructureBuildFlags::none);
				const rhi::AccelerationStructureBuildDesc sizeDesc{
					.type = rhi::AccelerationStructureType::bottomLevel,
					.buildFlags = blasFlags,
					.geometries = std::span{&entry.geometry, 1},
				};
				entry.sizes = device.queryAccelerationStructureSizes(sizeDesc);
				blasEntries.push_back(entry);
			}
			else
			{
				blasIndex = found->second;
			}

			PendingInstance inst{};
			inst.blasIndex = blasIndex;
			inst.transform = rec.worldTransform;
			inst.customIndex = static_cast<uint32_t>(pendingInstances.size());
			inst.opaque = (rec.alphaMode == 0u);
			m_instanceByDraw[static_cast<size_t>(&rec - drawRecords.data())] = inst.customIndex;
			pendingInstances.push_back(inst);
		}

		if (blasEntries.empty() || pendingInstances.empty())
		{
			return false;
		}

		// --- Step 1: Allocate uncompacted BLASes + scratch + compacted-size query buffer ---
		const rhi::AccelerationStructureBuildFlags blasBuildFlags =
			rhi::AccelerationStructureBuildFlags::preferFastTrace
			| (caps.accelerationStructureCompaction
				   ? rhi::AccelerationStructureBuildFlags::allowCompaction
				   : rhi::AccelerationStructureBuildFlags::none);

		uint64_t maxScratchBytes = 0u;
		uint64_t totalUncompactedBytes = 0u;
		std::vector<rhi::AccelerationStructureHandle> uncompactedBlases;
		uncompactedBlases.reserve(blasEntries.size());

		for (const BlasEntry& entry : blasEntries)
		{
			maxScratchBytes = std::max(maxScratchBytes, entry.sizes.buildScratchSize);
			totalUncompactedBytes += entry.sizes.accelerationStructureSize;
			uncompactedBlases.push_back(device.createAccelerationStructure(rhi::AccelerationStructureDesc{
				.type = rhi::AccelerationStructureType::bottomLevel,
				.sizeBytes = entry.sizes.accelerationStructureSize,
				.debugName = "ASManager.BLAS.Uncompacted",
			}));
		}

		ensureScratchCapacity(device, maxScratchBytes);

		rhi::BufferHandle compactedSizeBuffer{};
		if (caps.accelerationStructureCompaction)
		{
			compactedSizeBuffer = device.createBuffer(rhi::BufferDesc{
				.size = static_cast<uint64_t>(blasEntries.size()) * sizeof(uint64_t),
				.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::transferDst,
				.memoryUsage = rhi::MemoryUsage::gpuToCpu,
				.debugName = "ASManager.CompactedSizes",
			});
		}

		// Record all BLAS builds + compacted-size queries on Metal 4 ComputeEncoder.
		executeUpload([&](rhi::CommandBuffer& cmd)
		{
			rhi::ComputeEncoder* enc = cmd.beginComputePass();
			for (size_t i = 0; i < blasEntries.size(); ++i)
			{
				const rhi::AccelerationStructureBuildDesc buildDesc{
					.type = rhi::AccelerationStructureType::bottomLevel,
					.buildFlags = blasBuildFlags,
					.geometries = std::span{&blasEntries[i].geometry, 1},
				};
				enc->buildAccelerationStructure(uncompactedBlases[i], buildDesc, m_scratchBuffer, 0u);
				// Scratch buffer is reused per BLAS sequentially: serialize each BLAS build.
				cmd.barrier(rhi::StageFlags::accelerationStructureBuild,
				            rhi::StageFlags::accelerationStructureBuild,
				            rhi::HazardFlags::accelerationStructure);
				if (caps.accelerationStructureCompaction && compactedSizeBuffer.isValid())
				{
					enc->writeCompactedAccelerationStructureSize(
						uncompactedBlases[i], compactedSizeBuffer, i * sizeof(uint64_t));
				}
			}
			cmd.endEncoding();
		});

		// --- Step 2: Compact BLASes when compaction reduces memory ---
		// UploadManager::execute() submits asynchronously; wait for BLAS builds
		// and compacted-size writes to complete before CPU readback and TLAS build.
		device.waitIdle();

		uint64_t totalCompactedBytes = totalUncompactedBytes;
		if (caps.accelerationStructureCompaction && compactedSizeBuffer.isValid())
		{
			std::vector<uint64_t> compactedSizes(blasEntries.size(), 0u);
			if (void* mapped = device.mapBuffer(compactedSizeBuffer))
			{
				std::memcpy(compactedSizes.data(), mapped, compactedSizes.size() * sizeof(uint64_t));
				device.unmapBuffer(compactedSizeBuffer);
			}
			device.destroyBuffer(compactedSizeBuffer);
			compactedSizeBuffer = {};

			m_blases.resize(blasEntries.size());
			std::vector<size_t> toCompactIndices;
			toCompactIndices.reserve(blasEntries.size());
			totalCompactedBytes = 0u;
			for (size_t i = 0; i < blasEntries.size(); ++i)
			{
				const uint64_t origSize = blasEntries[i].sizes.accelerationStructureSize;
				const uint64_t compSize = compactedSizes[i];
				if (compSize > 0u && compSize < origSize)
				{
					m_blases[i] = device.createAccelerationStructure(rhi::AccelerationStructureDesc{
						.type = rhi::AccelerationStructureType::bottomLevel,
						.sizeBytes = compSize,
						.debugName = "ASManager.BLAS.Compacted",
					});
					toCompactIndices.push_back(i);
					totalCompactedBytes += compSize;
				}
				else
				{
					m_blases[i] = uncompactedBlases[i];
					uncompactedBlases[i] = {};
					totalCompactedBytes += origSize;
				}
			}

			if (!toCompactIndices.empty())
			{
				executeUpload([&](rhi::CommandBuffer& cmd)
				{
					rhi::ComputeEncoder* enc = cmd.beginComputePass();
					for (size_t idx : toCompactIndices)
					{
						enc->copyAndCompactAccelerationStructure(uncompactedBlases[idx], m_blases[idx]);
					}
					cmd.endEncoding();
				});
				device.waitIdle();
			}

			for (rhi::AccelerationStructureHandle& tmp : uncompactedBlases)
			{
				if (!tmp.isNull())
				{
					device.destroyAccelerationStructure(tmp);
					tmp = {};
				}
			}
		}
		else
		{
			m_blases = std::move(uncompactedBlases);
		}

		// --- Step 3: Pack RT instances and build TLAS (preferFastTrace | allowUpdate) ---
		m_instances.resize(pendingInstances.size());
		for (size_t i = 0; i < pendingInstances.size(); ++i)
		{
			const PendingInstance& src = pendingInstances[i];
			rhi::RTInstanceDesc& dst = m_instances[i];
			std::memcpy(dst.transform, glm::value_ptr(src.transform), sizeof(dst.transform));
			dst.instanceCustomIndex = src.customIndex;
			dst.mask = src.opaque ? 0x01u : 0x02u;
			// Keep bit2 (0x04) shadow-caster & bit3 (0x08) reflection-visible set for all instances.
			dst.mask |= 0xFCu;
			dst.flags = src.opaque
				? (rhi::RTInstanceFlags::forceOpaque | rhi::RTInstanceFlags::triangleCullDisable)
				: (rhi::RTInstanceFlags::forceNonOpaque | rhi::RTInstanceFlags::triangleCullDisable);
			dst.blas = m_blases[src.blasIndex];
		}

		const uint32_t stride = device.getRTInstanceStride();
		const uint64_t instanceBytes = static_cast<uint64_t>(m_instances.size()) * static_cast<uint64_t>(stride);
		if (stride == 0u || instanceBytes == 0u)
		{
			destroyAll(device);
			return false;
		}
		if (m_instanceBuffer.isNull() || m_instanceBufferCapacity < instanceBytes)
		{
			if (!m_instanceBuffer.isNull())
			{
				device.destroyBuffer(m_instanceBuffer);
			}
			const uint64_t capacity = alignUp(std::max<uint64_t>(instanceBytes, 4096u), 256u);
			m_instanceBuffer = device.createBuffer(rhi::BufferDesc{
				.size = capacity,
				.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::shaderDeviceAddress,
				.memoryUsage = rhi::MemoryUsage::cpuToGpu,
				.allowGpuAddress = true,
				.debugName = "ASManager.Instances",
			});
			m_instanceBufferCapacity = capacity;
		}
		if (void* mapped = device.mapBuffer(m_instanceBuffer))
		{
			const bool packed = device.writeRTInstances(
				m_instances,
				std::span<std::byte>(static_cast<std::byte*>(mapped), static_cast<size_t>(instanceBytes)));
			device.unmapBuffer(m_instanceBuffer);
			if (!packed)
			{
				destroyAll(device);
				return false;
			}
		}

		const rhi::AccelerationStructureBuildFlags tlasFlags =
			rhi::AccelerationStructureBuildFlags::preferFastTrace
			| rhi::AccelerationStructureBuildFlags::allowUpdate;
		const rhi::AccelerationStructureBuildDesc tlasDesc{
			.type = rhi::AccelerationStructureType::topLevel,
			.buildFlags = tlasFlags,
			.instanceBuffer = m_instanceBuffer,
			.instanceBufferOffset = 0u,
			.instanceCount = static_cast<uint32_t>(m_instances.size()),
		};
		const rhi::AccelerationStructureSizes tlasSizes =
			device.queryAccelerationStructureSizes(tlasDesc);
		m_tlasUpdateScratchBytes = tlasSizes.updateScratchSize;
		ensureScratchCapacity(device, std::max(tlasSizes.buildScratchSize, tlasSizes.updateScratchSize));

		m_tlas = device.createAccelerationStructure(rhi::AccelerationStructureDesc{
			.type = rhi::AccelerationStructureType::topLevel,
			.sizeBytes = tlasSizes.accelerationStructureSize,
			.debugName = "ASManager.TLAS",
		});

		// Build ResidencySet BEFORE building TLAS so Metal 4 sees every referenced BLAS as resident!
		rebuildResidencySet(device);

		executeUpload([&](rhi::CommandBuffer& cmd)
		{
			bindResidency(cmd);
			rhi::ComputeEncoder* enc = cmd.beginComputePass();
			enc->buildAccelerationStructure(m_tlas, tlasDesc, m_scratchBuffer, 0u);
			cmd.endEncoding();
			cmd.barrier(rhi::StageFlags::accelerationStructureBuild,
			            rhi::StageFlags::compute,
			            rhi::HazardFlags::accelerationStructure);
		});
		device.waitIdle();

		const double savedPct = totalUncompactedBytes > 0u
			? 100.0 * (1.0 - static_cast<double>(totalCompactedBytes) / static_cast<double>(totalUncompactedBytes))
			: 0.0;
		LOGI("[ASManager] built %zu BLASes (%.2f MiB -> %.2f MiB compacted, -%.1f%%), %zu instances, TLAS %.2f MiB (gpuID=%llu)",
		     m_blases.size(),
		     static_cast<double>(totalUncompactedBytes) / (1024.0 * 1024.0),
		     static_cast<double>(totalCompactedBytes) / (1024.0 * 1024.0),
		     savedPct,
		     m_instances.size(),
		     static_cast<double>(tlasSizes.accelerationStructureSize) / (1024.0 * 1024.0),
		     static_cast<unsigned long long>(getTlasGpuId(device)));
		return !m_tlas.isNull();
	}

	bool AccelerationStructureManager::refitTLAS(
		rhi::Device& device,
		rhi::CommandBuffer& cmd,
		std::span<const glm::mat4> worldTransforms)
	{
		if (m_tlas.isNull() || m_instances.empty() || worldTransforms.size() != m_instances.size())
		{
			return false;
		}
		for (size_t i = 0; i < m_instances.size(); ++i)
		{
			std::memcpy(m_instances[i].transform, glm::value_ptr(worldTransforms[i]), sizeof(m_instances[i].transform));
		}
		const uint32_t stride = device.getRTInstanceStride();
		const uint64_t instanceBytes = static_cast<uint64_t>(m_instances.size()) * static_cast<uint64_t>(stride);
		if (void* mapped = device.mapBuffer(m_instanceBuffer))
		{
			const bool packed = device.writeRTInstances(
				m_instances,
				std::span<std::byte>(static_cast<std::byte*>(mapped), static_cast<size_t>(instanceBytes)));
			device.unmapBuffer(m_instanceBuffer);
			if (!packed)
			{
				return false;
			}
		}

		else return false;
		encodeRefit(cmd);
		return true;
	}

	bool AccelerationStructureManager::refitChanged(
		rhi::Device& device, rhi::CommandBuffer& cmd, std::span<const TransformPatch> changes)
	{
		const size_t stride = device.getRTInstanceStride();
		if (!isValid() || changes.empty() || !stride || m_instances.size() > m_instanceBufferCapacity / stride)
			return false;
		std::vector<rhi::RTInstanceDesc> records;
		records.reserve(changes.size());
		for (const auto& change : changes)
		{
			if (change.instance >= m_instances.size()) return false;
			auto& record = records.emplace_back(m_instances[change.instance]);
			std::memcpy(record.transform, glm::value_ptr(change.world), sizeof(record.transform));
		}
		std::vector<std::byte> packed(records.size() * stride);
		if (!device.writeRTInstances(records, packed)) return false;
		auto* dst = static_cast<std::byte*>(device.mapBuffer(m_instanceBuffer));
		if (!dst) return false;
		for (size_t i = 0; i < records.size(); ++i)
		{
			const auto index = changes[i].instance;
			std::memcpy(dst + index * stride, packed.data() + i * stride, stride);
			m_instances[index] = records[i];
		}
		device.unmapBuffer(m_instanceBuffer);
		encodeRefit(cmd);
		return true;
	}

	void AccelerationStructureManager::encodeRefit(rhi::CommandBuffer& cmd)
	{
		const rhi::AccelerationStructureBuildDesc tlasDesc{
			.type = rhi::AccelerationStructureType::topLevel,
			.buildFlags = rhi::AccelerationStructureBuildFlags::preferFastTrace
			            | rhi::AccelerationStructureBuildFlags::allowUpdate,
			.instanceBuffer = m_instanceBuffer,
			.instanceBufferOffset = 0u,
			.instanceCount = static_cast<uint32_t>(m_instances.size()),
		};
		bindResidency(cmd);
		rhi::ComputeEncoder* enc = cmd.beginComputePass();
		enc->refitAccelerationStructure(
			m_tlas, m_tlas, tlasDesc,
			m_tlasUpdateScratchBytes > 0u ? m_scratchBuffer : rhi::BufferHandle{}, 0u);
		cmd.endEncoding();
		cmd.barrier(rhi::StageFlags::accelerationStructureBuild,
		            rhi::StageFlags::compute,
		            rhi::HazardFlags::accelerationStructure);
	}
} // namespace demo
