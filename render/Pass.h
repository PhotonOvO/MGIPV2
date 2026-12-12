#pragma once

#include "../common/Handles.h"
#include "DrawStream.h"
#include "TransientAllocator.h"
#include "../rhi/RHICommandBuffer.h"

#include <cstdint>
#include <vector>

namespace demo
{
	// Forward declaration to allow PassContext to carry render params without a
	// hard dependency on the full RenderParams type from RenderDevice.
	struct RenderParams;
	struct SceneUploadResult;
	struct FeatureSchedule;
	// Forward declared for the same reason as FeatureSchedule: PassContext carries a pointer and must
	// not pull the whole intro pipeline header into every pass translation unit.
	struct IntroFrameSchedule;
	// A314/A319: explicit per-frame binding environment (argument tables,
	// extents, temporal counter). Passes read it here instead of calling back
	// into GPUDrivenRenderer.
	struct PassBindings;
	// A301: explicit Visibility module inputs (culling pipeline/tables/buffers).
	struct VisibilityFrameData;
	class PassExecutor;

	// CPU recording evidence. GPU counts are read from the matching retired slot only.
	struct PassRecordingStats
	{
		uint32_t slot{};
		uint64_t frameNumber{};
		uint32_t cullInputs{};
		uint32_t gbufferDirectDraws{};
		uint32_t gbufferIndirectLimit{};
	};

	struct PassContext
	{
		TransientAllocator* transientAllocator{nullptr};
		uint32_t frameIndex{0};
		// Monotonically increasing frame serial (never wraps within a session).
		// frameIndex is the in-flight ring slot and cycles; use frameNumber for
		// per-frame decorrelation (e.g. RTGI ray seeds).
		uint64_t frameNumber{0};
		uint32_t passIndex{0};
		// Optional per-pass rendering parameters. This enables passes to access
		// high-level render state without needing direct access to RenderDevice.
		const RenderParams* params{nullptr};
		std::vector<StreamEntry>* drawStream{nullptr};
		// glTF model data for rendering meshes
		const SceneUploadResult* gltfModel{nullptr};
		// Global bindless resource (bind once at pass start)
		rhi::ArgumentTableHandle globalBindlessGroup{};
		// Shared camera uniform allocation (set once per frame by RenderDevice)
		TransientAllocator::Allocation cameraAlloc{};
		bool cameraAllocValid{false};
		// One-shot recording facade for the frame.
		rhi::CommandBuffer* commandBuffer{nullptr};
		// Wave 9 (P0-3): lets a pass mirror a native image into the backend registry so its
		// own layout transitions can be expressed with handle-based barriers.
		// Set by the executor.
		const PassExecutor* executor{nullptr};
		// Hybrid RT schedule for this frame (feature 001-hybrid-rt-gi, T022). A pass consults this
		// instead of asking the renderer whether its effect is active. Null when no hybrid RT
		// pipeline is present, which reads as "no ray-traced feature runs".
		const FeatureSchedule* rtSchedule{nullptr};
		// Feature 002 intro schedule. Separate from rtSchedule on purpose: rtSchedule answers "which
		// hybrid features are on this frame" (feature 001, extracted from renderer predicates), while
		// this answers "which RTXPT IntroSample step is active and therefore which passes must run".
		// Merging them would put two different ownership models behind one pointer.
		const IntroFrameSchedule* introSchedule{nullptr};
		// A314: binding environment for this frame. Null only for callers that do
		// not own the frame (unit tests / contract checks); a pass that needs it
		// must treat null as "no bindings provided" rather than reaching for a
		// renderer singleton.
		const PassBindings* passBindings{nullptr};
		// A301: visibility module inputs for this frame. Null means the frame owner
		// did not publish them; the culling pass then records nothing.
		const VisibilityFrameData* visibility{nullptr};
		PassRecordingStats* recordingStats{nullptr};
	};

	enum class ResourceAccess : uint8_t
	{
		read,
		write,
		readWrite,
	};

	enum class PassResourceType : uint8_t
	{
		texture,
		buffer,
	};

	struct PassResourceDependency
	{
		PassResourceType type{PassResourceType::buffer};
		ResourceAccess access{ResourceAccess::read};
		rhi::ShaderStage stageMask{rhi::ShaderStage::none};
		rhi::StageFlags stages{rhi::StageFlags::none};
		rhi::HazardFlags hazards{rhi::HazardFlags::none};
		rhi::ResourceState requiredState{rhi::ResourceState::Undefined};
		TextureHandle textureHandle{};
		BufferHandle bufferHandle{};

		static PassResourceDependency texture(TextureHandle handle, ResourceAccess accessMode, rhi::ShaderStage stages,
		                                      rhi::ResourceState textureState = rhi::ResourceState::Undefined)
		{
			PassResourceDependency dependency{};
			dependency.type = PassResourceType::texture;
			dependency.access = accessMode;
			dependency.stageMask = stages;
			dependency.hazards = rhi::HazardFlags::textureWrites;
			dependency.requiredState = textureState;
			dependency.textureHandle = handle;
			return dependency;
		}

		static PassResourceDependency buffer(BufferHandle handle, ResourceAccess accessMode, rhi::ShaderStage stages)
		{
			PassResourceDependency dependency{};
			dependency.type = PassResourceType::buffer;
			dependency.access = accessMode;
			dependency.stageMask = stages;
			dependency.hazards = rhi::HazardFlags::bufferWrites;
			dependency.bufferHandle = handle;
			return dependency;
		}

		static PassResourceDependency texture(TextureHandle handle, ResourceAccess accessMode,
		                                      rhi::StageFlags dependencyStages,
		                                      rhi::HazardFlags dependencyHazards,
		                                      rhi::ResourceState textureState = rhi::ResourceState::Undefined)
		{
			PassResourceDependency dependency = texture(handle, accessMode, rhi::ShaderStage::none, textureState);
			dependency.stages = dependencyStages;
			dependency.hazards = dependencyHazards;
			return dependency;
		}

		static PassResourceDependency buffer(BufferHandle handle, ResourceAccess accessMode,
		                                     rhi::StageFlags dependencyStages,
		                                     rhi::HazardFlags dependencyHazards)
		{
			PassResourceDependency dependency = buffer(handle, accessMode, rhi::ShaderStage::none);
			dependency.stages = dependencyStages;
			dependency.hazards = dependencyHazards;
			return dependency;
		}
	};

	inline constexpr BufferHandle kPassVertexBufferHandle{0xF001u, 1u};
	inline constexpr BufferHandle kPassPointLightBufferHandle{0xF002u, 1u};
	inline constexpr BufferHandle kPassSpotLightBufferHandle{0xF003u, 1u};
	inline constexpr BufferHandle kPassPointLightCoarseBoundsHandle{0xF004u, 1u};
	inline constexpr BufferHandle kPassSpotLightCoarseBoundsHandle{0xF005u, 1u};
	inline constexpr BufferHandle kPassLightCoarseCullingUniformHandle{0xF006u, 1u};
	inline constexpr BufferHandle kPassGPUCullObjectBufferHandle{0xF007u, 1u};
	inline constexpr BufferHandle kPassGPUCullIndirectBufferHandle{0xF008u, 1u};
	inline constexpr BufferHandle kPassGPUCullStatsBufferHandle{0xF009u, 1u};
	inline constexpr BufferHandle kPassGPUCullUniformBufferHandle{0xF00Au, 1u};
	inline constexpr BufferHandle kPassGPUCullResultBufferHandle{0xF00Bu, 1u};
	inline constexpr BufferHandle kPassGPUDrivenSortKeyBufferHandle{0xF00Cu, 1u};
	inline constexpr BufferHandle kPassGPUDrivenSortValueBufferHandle{0xF00Du, 1u};
	inline constexpr BufferHandle kPassClusterLightCountsHandle{0xF00Eu, 1u};
	inline constexpr BufferHandle kPassClusterLightIndicesHandle{0xF00Fu, 1u};
	inline constexpr BufferHandle kPassClusterLightStatsHandle{0xF010u, 1u};
	inline constexpr BufferHandle kPassClusteredLightUniformHandle{0xF011u, 1u};
	inline constexpr uint32_t kPackedGBufferTargetCount = 3u;
	inline constexpr TextureHandle kPassGBuffer0Handle{0xF101u, 1u};
	inline constexpr TextureHandle kPassGBuffer1Handle{0xF102u, 1u};
	inline constexpr TextureHandle kPassGBuffer2Handle{0xF103u, 1u};
	inline constexpr TextureHandle kPassSceneDepthHandle{0xF104u, 1u};
	inline constexpr TextureHandle kPassShadowHandle{0xF105u, 1u};
	inline constexpr TextureHandle kPassOutputHandle{0xF106u, 1u}; // OutputTexture (PBR result)
	inline constexpr TextureHandle kPassCSMShadowHandle{0xF107u, 1u}; // CSM cascade array
	inline constexpr TextureHandle kPassDepthPyramidHandle{0xF108u, 1u};
	inline constexpr TextureHandle kPassSceneColorHdrHandle{0xF109u, 1u};
	inline constexpr TextureHandle kPassBloomHalfHandle{0xF10Au, 1u};
	inline constexpr TextureHandle kPassBloomQuarterHandle{0xF10Bu, 1u};
	inline constexpr TextureHandle kPassVelocityHandle{0xF10Cu, 1u};
	inline constexpr TextureHandle kPassSceneColorHistoryReadHandle{0xF10Du, 1u};
	inline constexpr TextureHandle kPassSceneColorHistoryWriteHandle{0xF10Eu, 1u};
	inline constexpr TextureHandle kPassGPUDrivenShadowAtlasHandle{0xF10Fu, 1u};
	inline constexpr TextureHandle kPassBloomEighthHandle{0xF110u, 1u};
	inline constexpr TextureHandle kPassBloomSixteenthHandle{0xF111u, 1u};
	inline constexpr TextureHandle kPassBloomThirtySecondHandle{0xF112u, 1u};
	inline constexpr TextureHandle kPassBloomUpsampleSixteenthHandle{0xF113u, 1u};
	inline constexpr TextureHandle kPassBloomUpsampleEighthHandle{0xF114u, 1u};
	inline constexpr TextureHandle kPassBloomUpsampleQuarterHandle{0xF115u, 1u};
	inline constexpr TextureHandle kPassBloomOutputHandle{0xF116u, 1u};
	// Phase-7 screen-space compute outputs. They are storage-written by their own passes and
	// sampled by the lighting pass, so they must be declared as pass resources to get the
	// General -> ShaderRead transition the texture array binding requires.
	inline constexpr TextureHandle kPassAODenoisedHandle{0xF117u, 1u};
	inline constexpr TextureHandle kPassSSRDenoisedHandle{0xF118u, 1u};
	inline constexpr TextureHandle kPassSSRRawHandle{0xF119u, 1u};
	inline constexpr TextureHandle kPassSwapchainHandle{0xF201u, 1u};
	// Software DDGI (FlaxDDGI + Global SDF) pass handle block (0xF4xx).
	// (0xF3xx is taken by kTransientAllocatorBufferHandle in TransientAllocator.h).
	inline constexpr TextureHandle kPassDDGIDebugVisualizeHandle{0xF406u, 1u};
	inline constexpr TextureHandle kPassGlobalSDFComposeHandle{0xF407u, 1u};
	inline constexpr TextureHandle kPassGlobalSDFClearHandle{0xF408u, 1u};
	inline constexpr TextureHandle kPassGlobalSDFMipmapHandle{0xF409u, 1u};

	namespace detail
	{
		template <typename HandleT, size_t N>
		consteval bool arePassHandlesUnique(const HandleT (&handles)[N])
		{
			for (size_t i = 0; i < N; ++i)
			{
				for (size_t j = i + 1; j < N; ++j)
				{
					if (handles[i].index == handles[j].index && handles[i].generation == handles[j].generation)
					{
						return false;
					}
				}
			}
			return true;
		}
	} // namespace detail

	static_assert(detail::arePassHandlesUnique<BufferHandle>({
		kPassVertexBufferHandle,
		kPassPointLightBufferHandle,
		kPassSpotLightBufferHandle,
		kPassPointLightCoarseBoundsHandle,
		kPassSpotLightCoarseBoundsHandle,
		kPassLightCoarseCullingUniformHandle,
		kPassGPUCullObjectBufferHandle,
		kPassGPUCullIndirectBufferHandle,
		kPassGPUCullStatsBufferHandle,
		kPassGPUCullUniformBufferHandle,
		kPassGPUCullResultBufferHandle,
		kPassGPUDrivenSortKeyBufferHandle,
		kPassGPUDrivenSortValueBufferHandle,
		kPassClusterLightCountsHandle,
		kPassClusterLightIndicesHandle,
		kPassClusterLightStatsHandle,
		kPassClusteredLightUniformHandle,
	}), "Pass buffer handles must be unique");

	static_assert(detail::arePassHandlesUnique<TextureHandle>({
		kPassGBuffer0Handle,
		kPassGBuffer1Handle,
		kPassGBuffer2Handle,
		kPassSceneDepthHandle,
		kPassShadowHandle,
		kPassOutputHandle,
		kPassCSMShadowHandle,
		kPassDepthPyramidHandle,
		kPassSceneColorHdrHandle,
		kPassBloomHalfHandle,
		kPassBloomQuarterHandle,
		kPassVelocityHandle,
		kPassSceneColorHistoryReadHandle,
		kPassSceneColorHistoryWriteHandle,
		kPassGPUDrivenShadowAtlasHandle,
		kPassBloomEighthHandle,
		kPassBloomSixteenthHandle,
		kPassBloomThirtySecondHandle,
		kPassBloomUpsampleSixteenthHandle,
		kPassBloomUpsampleEighthHandle,
		kPassBloomUpsampleQuarterHandle,
		kPassBloomOutputHandle,
		kPassAODenoisedHandle,
		kPassSSRDenoisedHandle,
		kPassSSRRawHandle,
		kPassSwapchainHandle,
		kPassDDGIDebugVisualizeHandle,
		kPassGlobalSDFComposeHandle,
		kPassGlobalSDFClearHandle,
		kPassGlobalSDFMipmapHandle,
	}), "Pass texture handles must be unique");

	class PassNode
	{
	public:
		template <typename T>
		struct HandleSlice
		{
			const T* data{nullptr};
			uint32_t count{0};
		};

		virtual ~PassNode() = default;

		[[nodiscard]] virtual const char* getName() const = 0;
		[[nodiscard]] virtual HandleSlice<PassResourceDependency> getDependencies() const = 0;
		virtual void execute(const PassContext& context) const = 0;
	};

	class ComputePassNode : public PassNode
	{
	};

	class RenderPassNode : public PassNode
	{
	};
} // namespace demo
