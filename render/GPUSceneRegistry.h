#pragma once

#include "../common/Handles.h"
#include "../rhi/RHIHandles.h"
#include "../rhi/RHIResourceLifetime.h"
#include "../rhi/RHITypes.h"
#include "ShaderInterop.h"

#include <cstdint>
#include <span>
#include <type_traits>
#include <vector>

#include <glm/glm.hpp>

namespace demo
{
	namespace rhi
	{
		class CommandBuffer;
		class Device;
	}

	struct GPUSceneRegistrationDesc
	{
		MeshHandle meshHandle{};
		uint32_t meshIndex{0};
		uint32_t materialIndex{UINT32_MAX};
		glm::mat4 transform{1.0f};
		glm::vec4 boundsSphere{0.0f};
		uint32_t flags{0};
		uint32_t indexCount{0};
		uint32_t firstIndex{0};
		int32_t vertexOffset{0};
		bool visible{true};

		// Derived LOD levels, coarse-last. Level 0 is the source mesh carried by
		// indexCount/firstIndex above, so it is not repeated. A count of zero keeps the object on
		// its source range, which is the previous behavior.
		// No shader consumes lodLevels yet and no registration populates them, so this count stays
		// zero in practice; see README.md "Mesh LOD Capability".
		uint32_t lodLevelCount{0};
		struct LodRange
		{
			uint32_t firstIndex{0};
			uint32_t indexCount{0};
			float geometricError{0.0f};
		};
		LodRange lodLevels[3]{};
	};

	struct GPUSceneObjectHandle
	{
		uint32_t index;
		uint32_t generation;

		[[nodiscard]] constexpr bool isNull() const noexcept
		{
			return index == 0u && generation == 0u;
		}
		[[nodiscard]] constexpr explicit operator bool() const noexcept { return !isNull(); }
		friend constexpr bool operator==(GPUSceneObjectHandle lhs, GPUSceneObjectHandle rhs) noexcept = default;
	};
	static_assert(std::is_trivial_v<GPUSceneObjectHandle>);
	static_assert(std::is_standard_layout_v<GPUSceneObjectHandle>);
	inline constexpr GPUSceneObjectHandle kNullGPUSceneObjectHandle{};

	// Mutable instance state only. Geometry and draw ranges require structural registration.
	struct GPUSceneDelta
	{
		GPUSceneObjectHandle handle{};
		glm::mat4 transform{1.0f};
		glm::vec4 boundsSphere{0.0f};
		bool visible{true};
		uint32_t materialIndex{UINT32_MAX};
		uint32_t flags{};
	};

	struct GPUSceneTotals
	{
		uint32_t instances{};
		uint32_t meshes{};
		uint64_t triangles{}; // Source triangle lists, counted per instance before visibility and LOD.
		uint32_t materials{}; // Referenced non-default material indices.
	};

	struct GPUSceneRemoveResult
	{
		bool removed{false};
		GPUSceneObjectHandle removedObject{};
		uint32_t removedDenseIndex{UINT32_MAX};
		GPUSceneObjectHandle movedObject{};
		uint32_t movedFromDenseIndex{UINT32_MAX};
		uint32_t movedToDenseIndex{UINT32_MAX};

		[[nodiscard]] constexpr bool hasDenseRemap() const noexcept
		{
			return removed && !movedObject.isNull() && movedFromDenseIndex != movedToDenseIndex;
		}
	};

	class GPUSceneRegistry
	{
	public:
		struct DirtyRange
		{
			uint32_t startIndex{0};
			uint32_t count{0};
		};

		void init(rhi::Device* rhiDevice, uint32_t updateSlotCount = 0);
		void deinit();
		void clear();
		[[nodiscard]] bool applyDelta(const GPUSceneDelta& delta);
		[[nodiscard]] GPUSceneTotals logicalTotals();
		// Borrowed until the next mutation or plan. Used by recording and CPU diagnostics.
		[[nodiscard]] std::span<const DirtyRange> plannedRanges(uint32_t capacity);
		[[nodiscard]] static uint64_t stagingBytes(std::span<const DirtyRange> ranges);

		[[nodiscard]] GPUSceneObjectHandle registerObject(const GPUSceneRegistrationDesc& desc);
		// Registers a candidate object at the already-reserved renderer handle from
		// RendererSceneMappingSnapshot. This is used only while constructing a
		// private scene generation; it never aliases or mutates the active registry.
		[[nodiscard]] bool registerObjectAt(
			GPUSceneObjectHandle object,
			const GPUSceneRegistrationDesc& desc);
		[[nodiscard]] GPUSceneRemoveResult removeObject(GPUSceneObjectHandle object);
		bool updateTransform(GPUSceneObjectHandle object,
		                     const glm::mat4& newTransform,
		                     const glm::vec4& newBoundsSphere);
		bool updateTransform(GPUSceneObjectHandle object,
		                     const glm::mat4& newTransform);
		bool updateVisibility(GPUSceneObjectHandle object, bool visible);
		bool updateMaterialBinding(GPUSceneObjectHandle object,
		                           uint32_t materialIndex,
		                           uint32_t flags);
		[[nodiscard]] bool isLiveObject(GPUSceneObjectHandle object) const;
		[[nodiscard]] bool tryGetRegistrationDesc(
			GPUSceneObjectHandle object,
			GPUSceneRegistrationDesc& outDesc) const;
		[[nodiscard]] bool tryGetDenseIndex(GPUSceneObjectHandle object, uint32_t& outDenseIndex) const;

		// One-shot construction uses separate storage from subsequent updates.
		void recordInitialUpload(rhi::CommandBuffer& cmd);
		// Only after the owning scheduler has retired this physical slot.
		// Keep the dirty journal intact until submission succeeds.
		void recordUpdates(rhi::CommandBuffer& cmd, uint32_t retiredSlot);
		void commitUpdates() noexcept;
		struct UploadStats
		{
			uint64_t bytes{};
			uint32_t rangeCount{};
			bool full{};
		};
		[[nodiscard]] UploadStats lastUpload() const noexcept { return m_lastUpload; }
		// Allocates the private GPU/staging storage before a transaction resource
		// journal is sealed. Recording is then allocation-free for this state.
		void prepareGpuStorage();
		// Reserves the CPU dirty journal before atomic publication so the
		// post-publication record updates cannot allocate or fail.
		void prepareUpdates(uint32_t updateCount);
		[[nodiscard]] std::vector<rhi::ResourceHandle> ownedResourceHandles() const;

		[[nodiscard]] rhi::GpuPtr getBufferAddress() const { return m_objectBufferAddress; }
		[[nodiscard]] rhi::BufferHandle getBufferHandle() const { return m_objectBufferRHI; }

		[[nodiscard]] rhi::GpuPtr getCullBufferAddress() const { return m_cullObjectBufferAddress; }

		[[nodiscard]] rhi::BufferHandle getCullBufferHandle() const { return m_cullObjectBufferRHI; }
		[[nodiscard]] uint32_t getObjectCount() const { return static_cast<uint32_t>(m_gpuObjects.size()); }
		[[nodiscard]] bool isDirty() const { return m_dirty; }
		[[nodiscard]] const std::vector<shaderio::GPUCullObject>& getOverlayObjects() const { return m_cullObjects; }

	private:
		struct ObjectSlot
		{
			bool occupied{false};
			uint32_t generation{0};
			uint32_t denseIndex{UINT32_MAX};
			GPUSceneRegistrationDesc desc{};
			shaderio::GPUSceneObject gpuObject{};
			shaderio::GPUCullObject cullObject{};
		};

		[[nodiscard]] bool isLiveHandle(GPUSceneObjectHandle object) const;
		[[nodiscard]] static uint32_t nextGeneration(uint32_t generation);
		void ensureCapacity(uint32_t requiredCount);
		struct Staging
		{
			rhi::BufferHandle buffer{};
			void* mapped{};
			uint64_t capacity{};
		};
		void ensureStagingCapacity(Staging& staging, uint64_t requiredBytes);
		void recordUpload(rhi::CommandBuffer& cmd, Staging& staging);
		void prepareRegistration();
		DirtyRange m_fullRange{};
		std::vector<uint8_t> m_dirtyFlags;
		void markDirtyDenseIndex(uint32_t denseIndex);
		[[nodiscard]] std::span<const DirtyRange> buildDirtyRanges();
		void rebuildPackedObject(uint32_t objectID);
		static shaderio::GPUSceneObject packSceneObject(const GPUSceneRegistrationDesc& desc);
		static shaderio::GPUCullObject packCullObject(const GPUSceneRegistrationDesc& desc);

		rhi::Device* m_rhiDevice{nullptr};
		rhi::BufferHandle m_objectBufferRHI{};
		rhi::BufferHandle m_cullObjectBufferRHI{};
		Staging m_initialStaging{};
		std::vector<Staging> m_updateSlots;
		UploadStats m_pendingUpload{};
		UploadStats m_lastUpload{};
		rhi::GpuPtr m_objectBufferAddress{};
		rhi::GpuPtr m_cullObjectBufferAddress{};
		uint32_t m_capacity{0};
		bool m_dirty{false};
		bool m_requiresFullUpload{true};
		bool m_gpuBuffersInitialized{false};
		std::vector<ObjectSlot> m_slots{1};
		std::vector<uint32_t> m_freeList;
		std::vector<uint32_t> m_denseSlotIds;
		GPUSceneTotals m_totals{};
		bool m_totalsDirty{true};
		std::vector<uint64_t> m_meshKeys;
		std::vector<uint32_t> m_materialKeys;
		std::vector<uint32_t> m_dirtyDenseIndices;
		std::vector<uint32_t> m_sortedDirtyIndices;
		std::vector<DirtyRange> m_dirtyRanges;
		std::vector<shaderio::GPUSceneObject> m_gpuObjects;
		std::vector<shaderio::GPUCullObject> m_cullObjects;
	};
} // namespace demo
