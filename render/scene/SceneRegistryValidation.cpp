#include "../RendererFacade.h"
#include "../UploadManager.h"
#include "../MeshPool.h"
#include "MaterialResources.h"
#include "../../scene/SceneAsset.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace demo
{
	namespace
	{
		using Object = shaderio::GPUSceneObject;
		using Cull = shaderio::GPUCullObject;
		constexpr uint64_t stride = sizeof(Object) + sizeof(Cull);
		constexpr uint32_t grownCount = 65; // Cross the registry's initial capacity of 64.
		constexpr uint64_t snapshotSize = grownCount * stride;
		constexpr uint32_t snapshotCount = 7;

		void requireScene(bool ok, const char* reason)
		{
			if (!ok) throw std::runtime_error(reason);
		}

		void verifyMeshGrowth(rhi::Device& device)
		{
			// Two triangles with distinct vertex data and an extra LOD range each.
			std::array<float, 72> vertices{};
			vertices[12] = vertices[25] = 1.f;
			vertices[36] = vertices[48] = vertices[60] = 2.f;
			vertices[49] = vertices[62] = 1.f;
			const std::array<uint32_t, 12> indices{0, 1, 2, 2, 1, 0, 1, 2, 0, 0, 2, 1};
			constexpr uint64_t bytes = sizeof(vertices) + sizeof(indices);
			constexpr uint64_t vertexCapacity = 4u << 20;
			constexpr uint64_t indexCapacity = 2u << 20;
			MeshPool pool;
			const auto dst = device.createBuffer(rhi::BufferDesc{
				.size = bytes, .usage = rhi::BufferUsageFlags::transferDst,
				.memoryUsage = rhi::MemoryUsage::gpuToCpu, .debugName = "MeshPoolValidation.readback",
			});
			requireScene(dst.isValid(), "mesh readback allocation failed");
			pool.init(&device);
			const std::byte* data = nullptr;
			const auto release = [&] {
				if (data) device.unmapBuffer(dst);
				device.destroyBuffer(dst);
				pool.deinit();
			};
			try
			{
				UploadManager uploads;
				uploads.init(device, 2, 4096);
				const auto append = [&](size_t n, rhi::CommandBuffer& cmd) {
					return pool.uploadMesh(SceneMeshData{
						.interleavedVertexData = {reinterpret_cast<const uint8_t*>(vertices.data() + n * 36), 144},
						.vertexCount = 3,
						.indices = {indices.data() + n * 6, 3},
						.derivedIndices = {indices.data() + n * 6 + 3, 3},
					}, cmd);
				};
				MeshHandle first{}, second{};
				const auto initial = pool.nextRetirementId();
				const auto upload = uploads.execute([&](auto& cmd) { first = append(0, cmd); });
				pool.markUploadSubmitted(initial, upload);
				const auto oldVertex = pool.getSharedVertexBufferRHIHandle();
				const auto oldIndex = pool.getSharedIndexBufferRHIHandle();
				const auto growth = pool.nextRetirementId();
				// Submit the replacement on the same queue without waiting for the first upload.
				const auto replacement = uploads.execute([&](rhi::CommandBuffer& cmd) {
					pool.reserve(vertexCapacity, indexCapacity, cmd);
					second = append(1, cmd);
					const auto* a = pool.tryGet(first);
					const auto* b = pool.tryGet(second);
					requireScene(a && b && a->vertexBuffer != oldVertex && a->indexBuffer != oldIndex &&
					             a->vertexBuffer == b->vertexBuffer && a->indexBuffer == b->indexBuffer &&
					             a->firstIndex == 0 && b->firstIndex == 6 && b->vertexOffset == 3,
					             "mesh growth: invalid rebinding or LOD offsets");
					cmd.barrier(rhi::StageFlags::transfer, rhi::StageFlags::transfer, rhi::HazardFlags::bufferWrites);
					auto* copy = cmd.beginComputePass();
					copy->copyBuffer(a->vertexBuffer, 0, dst, 0, sizeof(vertices));
					copy->copyBuffer(a->indexBuffer, 0, dst, sizeof(vertices), sizeof(indices));
					cmd.endEncoding();
				});
				requireScene(pool.getDeferredStagingBufferCount() == 6 &&
				             pool.getDeferredStagingBufferBytes() == vertexCapacity + indexCapacity + bytes,
				             "mesh growth: deferred capacity mismatch");
				pool.collectCompletedUploads();
				requireScene(pool.getDeferredStagingBufferCount() >= 4 &&
				             pool.getDeferredStagingBufferBytes() >= vertexCapacity + indexCapacity + bytes / 2,
				             "mesh growth: released untagged buffers");
				pool.markUploadSubmitted(growth, replacement);
				uploads.flush(true);
				pool.collectCompletedUploads();
				requireScene(pool.getDeferredStagingBufferCount() == 0 && pool.getDeferredStagingBufferBytes() == 0,
				             "mesh growth: completed buffers not retired");
				data = static_cast<const std::byte*>(device.mapBuffer(dst));
				requireScene(data && device.invalidateMappedBufferRange(dst, 0, bytes), "mesh readback mapping failed");
				requireScene(std::memcmp(data, vertices.data(), sizeof(vertices)) == 0 &&
				             std::memcmp(data + sizeof(vertices), indices.data(), sizeof(indices)) == 0,
				             "mesh growth: vertex or index data mismatch");
				pool.destroyMesh(first);
				requireScene(!pool.tryGet(first) && pool.tryGet(second), "mesh growth: stale mesh handle");
			}
			catch (...)
			{
				release();
				throw;
			}
			release();
			std::fprintf(stderr, "[SceneResources] mesh_bytes=%llu retired=6\n", static_cast<unsigned long long>(bytes));
		}

		void verifyMaterialSlots(rhi::Device& device)
		{
			MaterialResources materials;
			materials.maxTextures = 2;
			materials.resetBindings(2);
			const bool separate = device.getBackendInfo().type == rhi::BackendType::metal;
			const auto bindings = materials.buildLayout(separate);
			rhi::ArgumentLayoutHandle layout{};
			std::array<rhi::TextureHandle, 2> textures{};
			std::array<rhi::TextureViewHandle, 2> views{};
			const auto release = [&] {
				for (auto table : materials.materialArgumentTables)
					if (table.isValid()) device.destroyArgumentTable(table);
				if (layout.isValid()) device.destroyArgumentLayout(layout);
				if (materials.materialSamplerHandle.isValid()) device.destroySampler(materials.materialSamplerHandle);
				for (auto view : views) if (view.isValid()) device.destroyTextureView(view);
				for (auto texture : textures) if (texture.isValid()) device.destroyTexture(texture);
			};
			try
			{
				layout = device.createArgumentLayout({.bindings = bindings, .debugName = "MaterialValidation.layout"});
				materials.materialSamplerHandle = device.createSampler(rhi::SamplerDesc{});
				requireScene(layout.isValid() && materials.materialSamplerHandle.isValid(), "material layout or sampler missing");
				constexpr auto format = rhi::TextureFormat::rgba8Unorm;
				for (size_t i = 0; i < views.size(); ++i)
				{
					textures[i] = device.createTexture({
						.dimension = rhi::TextureDimension::e2D, .format = format,
						.usage = rhi::TextureUsageFlags::sampled, .extent = {1, 1, 1},
						.mipLevels = 1, .arrayLayers = 1, .debugName = "MaterialValidation.texture",
					});
					views[i] = device.createTextureView({
						.image = textures[i], .format = format, .viewType = rhi::ImageViewType::e2D,
						.aspect = rhi::TextureAspect::color, .levelCount = 1, .layerCount = 1,
						.debugName = "MaterialValidation.view",
					});
					materials.materialArgumentTables.push_back(device.createArgumentTable({
						.layout = layout, .lifetime = rhi::ArgumentTableLifetime::persistent,
						.debugName = "MaterialValidation.table",
					}));
					requireScene(views[i].isValid() && materials.materialArgumentTables.back().isValid(),
					             "material table or view missing");
				}
				// These diagnostic tables have no draw consumers. Only write the requested slot.
				const auto update = [&](uint32_t slot, rhi::TextureViewHandle expected, bool otherDirty) {
					requireScene(materials.needsUpdate(slot), "material slot skipped");
					const auto writes = materials.buildWrites(views[0], separate);
					requireScene(writes.size() == (separate ? 3u : 2u) && writes[0].textureView == views[0] &&
					             writes[1].textureView == expected && writes[1].arrayElement == 1 &&
					             writes.back().sampler == materials.materialSamplerHandle, "material binding mismatch");
					device.updateArgumentTable(materials.materialArgumentTables.at(slot), writes);
					materials.markUpdated(slot);
					requireScene(!materials.needsUpdate(slot) && materials.needsUpdate(1 - slot) == otherDirty,
					             "material update changed the wrong slot");
				};
				update(0, views[0], true);
				update(1, views[0], false);
				materials.setTexture(1, views[1]);
				update(0, views[1], true);
				materials.invalidateTexture(1);
				update(1, views[0], true);
				update(0, views[0], false);
				materials.setTexture(1, views[1]);
				update(1, views[1], true);
				update(0, views[1], false);
			}
			catch (...)
			{
				release();
				throw;
			}
			release();
			std::fprintf(stderr, "[SceneResources] material_slots=2 updates=7\n");
		}

		// Independent oracle for this fixture's translations and source triangle lists.
		void verify(const std::byte* data, const std::vector<GPUSceneRegistrationDesc>& expected)
		{
			for (size_t i = 0; i < expected.size(); ++i)
			{
				const auto& d = expected[i];
				Object object{};
				Cull cull{};
				std::memcpy(&object, data + i * sizeof(Object), sizeof(Object));
				std::memcpy(&cull, data + expected.size() * sizeof(Object) + i * sizeof(Cull), sizeof(Cull));
				for (int row = 0; row < 3; ++row)
					for (int col = 0; col < 4; ++col)
						requireScene(object.worldMatrixRows[row][col] == d.transform[col][row],
						             "scene readback: transform mismatch");
				requireScene(object.boundsSphere == d.boundsSphere && object.meshIndex == d.meshIndex &&
				             object.flags == d.flags && object.materialIndex == d.materialIndex,
				             "scene readback: instance mismatch");
				requireScene(cull.sphereCenterRadius == d.boundsSphere && cull.flags == d.flags &&
				             cull.indexCount == (d.visible ? d.indexCount : 0u) && cull.firstIndex == d.firstIndex &&
				             cull.vertexOffset == d.vertexOffset && cull.lodLevelCount == 0u,
				             "scene readback: cull mismatch");
			}
		}
	}

	void GPUDrivenRenderer::reportSubmittedSceneStats() const
	{
		const auto& recorded = m_renderer.m_recordingStats;
		const auto token = m_renderer.m_recordingStatsToken;
		auto& device = getRHIDevice();
		auto* queue = device.getQueue(rhi::QueueClass::graphics);
		requireScene(queue && token.isValid() && token.queue == queue->identity() &&
		             recorded.slot < m_renderer.m_frameSlotSubmissions.size() &&
		             m_renderer.m_frameSlotSubmissions[recorded.slot] == token &&
		             recorded.frameNumber + 1 == m_renderer.m_perFrame.frameCounter && recorded.cullInputs > 0,
		             "scene statistics: no matching submitted cull snapshot");
		// Only explicit diagnostics wait. The normal overlay continues to poll asynchronously.
		queue->wait(token);
		const auto read = [&](rhi::BufferHandle staging, auto& out) {
			requireScene(staging.isValid(), "scene statistics: missing staging buffer");
			const auto* mapped = device.mapBuffer(staging);
			requireScene(mapped != nullptr, "scene statistics: mapping failed");
			const auto valid = device.invalidateMappedBufferRange(staging, 0, sizeof(out));
			if (valid) std::memcpy(&out, mapped, sizeof(out));
			device.unmapBuffer(staging);
			requireScene(static_cast<bool>(valid), "scene statistics: invalidate failed");
		};
		shaderio::GPUCullStats stats{};
		shaderio::GPUCullDrawCounts draws{};
		read(getGPUCullingStatsStagingHandle(recorded.slot), stats);
		read(getGPUCullingDrawCountStagingHandle(recorded.slot), draws);
		const auto limit = recorded.gbufferIndirectLimit;
		const uint64_t indirect = uint64_t(std::min(limit, draws.opaqueCount)) + std::min(limit, draws.alphaTestCount);
		std::fprintf(stderr, "[SubmittedScene] serial=%llu slot=%u inputs=%u tested=%u visible=%u opaque=%u alpha=%u transparent=%u compacted=%u gbuffer_direct=%u gbuffer_limit=%u gbuffer_indirect=%llu\n",
		             static_cast<unsigned long long>(recorded.frameNumber), recorded.slot, recorded.cullInputs,
		             stats.totalCount, stats.visibleCount, draws.opaqueCount, draws.alphaTestCount,
		             draws.transparentCount, draws.totalCount, recorded.gbufferDirectDraws, limit,
		             static_cast<unsigned long long>(indirect));
		requireScene(stats.totalCount <= recorded.cullInputs && stats.visibleCount <= stats.totalCount &&
		             stats.visibleCount == draws.totalCount &&
		             uint64_t(draws.opaqueCount) + draws.alphaTestCount + draws.transparentCount == draws.totalCount,
		             "scene statistics: inconsistent cull and indirect counters");
	}

	void RendererFacade::validateSceneRegistry()
	{
		gpuDriven().reportSubmittedSceneStats();
		auto& device = gpuDriven().getRHIDevice();
		GPUSceneRegistry scene;
		scene.init(&device, 2);
		auto readback = device.createBuffer(rhi::BufferDesc{
			.size = snapshotSize * snapshotCount,
			.usage = rhi::BufferUsageFlags::transferDst,
			.memoryUsage = rhi::MemoryUsage::gpuToCpu,
			.debugName = "SceneRegistryValidation.readback",
		});
		requireScene(readback.isValid(), "scene readback: allocation failed");
		const std::byte* mapped = nullptr;
		const auto release = [&] {
			if (mapped) device.unmapBuffer(readback);
			device.destroyBuffer(readback);
			scene.deinit();
		};
		try
		{
			// Destroy the diagnostic manager first on exceptions, retiring every submitted slot.
			UploadManager uploads;
			uploads.init(device, 2, 4096);
			std::vector<GPUSceneRegistrationDesc> expected;
			std::vector<GPUSceneObjectHandle> handles;
			std::array<std::vector<GPUSceneRegistrationDesc>, snapshotCount> snapshots;
			uint32_t step = 0;
			const auto add = [&](uint32_t id) {
				GPUSceneRegistrationDesc d{};
				d.meshHandle = {id, 1};
				d.meshIndex = id;
				d.materialIndex = id % 5;
				d.transform[3].x = static_cast<float>(id);
				d.boundsSphere = {d.transform[3].x, 2, 3, 4};
				d.indexCount = 6;
				d.firstIndex = id * 6;
				d.vertexOffset = static_cast<int32_t>(id * 4);
				handles.push_back(scene.registerObject(d));
				expected.push_back(d);
			};
			const auto move = [&](uint32_t index, float x) {
				auto& d = expected[index];
				d.transform[3].x = d.boundsSphere.x = x;
				requireScene(scene.updateTransform(handles[index], d.transform, d.boundsSphere),
				             "scene readback: stale transform");
			};
			const auto capture = [&](const char* name, uint32_t changed, uint32_t ranges, bool full) {
				requireScene(step < snapshotCount && scene.getObjectCount() == expected.size(),
				             "scene readback: unexpected size");
				snapshots[step] = expected;
				const auto offset = step * snapshotSize;
				const auto token = uploads.execute([&](rhi::CommandBuffer& cmd) {
					const auto slot = uploads.graphicsRecordingSlot(cmd).value();
					// Order earlier snapshot reads before overwriting the same registry.
					if (step != 0)
						cmd.barrier(rhi::StageFlags::transfer, rhi::StageFlags::transfer, rhi::HazardFlags::readBeforeWrite);
					if (step == 0) scene.recordInitialUpload(cmd);
					else scene.recordUpdates(cmd, slot);
					cmd.barrier(rhi::StageFlags::transfer, rhi::StageFlags::transfer, rhi::HazardFlags::bufferWrites);
					auto* copy = cmd.beginComputePass();
					const auto objectBytes = expected.size() * sizeof(Object);
					copy->copyBuffer(scene.getBufferHandle(), 0, readback, offset, objectBytes);
					copy->copyBuffer(scene.getCullBufferHandle(), 0, readback, offset + objectBytes,
					                 expected.size() * sizeof(Cull));
					cmd.endEncoding();
				});
				requireScene(token.isValid(), "scene readback: submission failed");
				scene.commitUpdates();
				const auto stats = scene.lastUpload();
				requireScene(stats.bytes == changed * stride && stats.rangeCount == ranges && stats.full == full,
				             "scene readback: upload accounting mismatch");
				std::fprintf(stderr, "[SceneRegistryGPU] case=%s objects=%u bytes=%llu ranges=%u full=%d\n",
				             name, scene.getObjectCount(), static_cast<unsigned long long>(stats.bytes), ranges, full ? 1 : 0);
				++step;
			};

			for (uint32_t i = 1; i <= 4; ++i) add(i);
			scene.prepareGpuStorage();
			capture("initial", 4, 1, true);
			capture("static", 0, 0, false);
			move(0, 11);
			capture("transform", 1, 1, false);
			move(0, 12);
			move(2, 13);
			capture("disjoint", 2, 2, false);
			const auto removed = handles[1];
			const auto removal = scene.removeObject(removed);
			requireScene(removal.hasDenseRemap() && removal.movedObject == handles.back(),
			             "scene readback: wrong remap");
			expected[1] = expected.back();
			handles[1] = handles.back();
			expected.pop_back();
			handles.pop_back();
			capture("swap", 1, 1, false);
			uploads.flush(true); // Retire old buffers before forcing replacement.
			for (uint32_t id = 5; expected.size() < grownCount; ++id) add(id);
			requireScene(!scene.updateVisibility(removed, false), "scene readback: stale handle accepted");
			capture("growth", grownCount, 1, true);
			uploads.flush(true);
			move(1, 21);
			{
				// End and discard an executable command buffer without submitting or committing it.
				auto allocator = device.createCommandAllocator(rhi::QueueClass::graphics);
				requireScene(allocator != nullptr, "scene readback: allocator missing");
				auto cmd = allocator->createCommandBuffer();
				requireScene(cmd != nullptr, "scene readback: command buffer missing");
				allocator->reset();
				cmd->begin(*allocator);
				scene.recordUpdates(*cmd, 0);
				cmd->end();
			}
			requireScene(scene.isDirty() && scene.lastUpload().full, "scene readback: discarded update committed");
			auto& d = expected[2];
			d.visible = false;
			d.materialIndex = 7;
			d.flags = 2;
			requireScene(scene.applyDelta({handles[2], d.transform, d.boundsSphere, d.visible, d.materialIndex, d.flags}),
			             "scene readback: stale delta");
			capture("retry", 2, 1, false);
			uploads.flush(true);
			requireScene(step == snapshotCount, "scene readback: missing snapshots");
			mapped = static_cast<const std::byte*>(device.mapBuffer(readback));
			requireScene(mapped != nullptr, "scene readback: map failed");
			const auto result = device.invalidateMappedBufferRange(readback, 0, snapshotSize * snapshotCount);
			requireScene(static_cast<bool>(result), "scene readback: invalidate failed");
			for (uint32_t i = 0; i < step; ++i) verify(mapped + i * snapshotSize, snapshots[i]);
		}
		catch (...)
		{
			release();
			throw;
		}
		release();
		verifyMeshGrowth(device);
		verifyMaterialSlots(device);
		std::fprintf(stderr, "[SceneRegistryGPU] verified=%u stride=%llu\n", snapshotCount,
		             static_cast<unsigned long long>(stride));
	}
}
