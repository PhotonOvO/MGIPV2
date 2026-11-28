#pragma once

#include "RHIAccelerationStructure.h"
#include "RHIArgumentTable.h"
#include "RHIBackend.h"
#include "RHIBindlessTypes.h"
#include "RHICapabilities.h"
#include "RHICommandAllocator.h"
#include "RHIDebugCounters.h"
#include "RHIEncoder.h"
#include "RHIHandles.h"
#include "RHIPipeline.h"
#include "RHIQueue.h"
#include "RHIResidency.h"
#include "RHISurface.h"
#include "RHISwapchain.h"
#include "RHITypes.h"

#include <cassert>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>


namespace demo::rhi
{

	// Vulkan-specific fields have been moved to VulkanDeviceCreateInfo (D-08).
	// D3D12/Metal paths use only these backend-neutral fields.
	struct DeviceCreateInfo
	{
		CapabilityRequirements capabilityRequirements{};
		bool enableValidationLayers{true};
	};

	struct PhysicalDeviceInfo
	{
		std::string deviceName;
		uint32_t nativeApiVersion{0};
		uint32_t driverVersion{0};
		uint32_t vendorId{0};
		uint32_t deviceId{0};
		uint32_t deviceType{0};
	};

	struct DeviceFeatureInfo
	{
		bool timelineSemaphore{false};
		bool synchronization2{false};
		bool dynamicRendering{false};
		bool maintenance5{false};
		bool maintenance6{false};
	};

	struct MemoryTypeInfo
	{
		uint32_t propertyFlags{0};
		uint32_t heapIndex{0};
	};

	struct MemoryHeapInfo
	{
		uint64_t size{0};
		uint32_t flags{0};
	};

	struct MemoryProperties
	{
		std::vector<MemoryTypeInfo> memoryTypes;
		std::vector<MemoryHeapInfo> memoryHeaps;
	};

	class Device
	{
	public:
		virtual ~Device() = default;

		virtual void init(const DeviceCreateInfo& createInfo) = 0;
		virtual void deinit() = 0;

		virtual BackendInfo getBackendInfo() const = 0;
		virtual const char* getDeviceName() const = 0;
		virtual const PhysicalDeviceInfo& getPhysicalDeviceInfo() const = 0;
		virtual const DeviceFeatureInfo& getEnabledFeatureInfo() const = 0;
		virtual CapabilityReport queryCapabilities() const = 0;
		virtual bool supports(CapabilityTier tier) const = 0;
		virtual const MemoryProperties& getPhysicalMemoryProperties() const = 0;


		virtual Queue* getQueue(QueueClass queueClass) = 0;
		virtual std::unique_ptr<CommandAllocator> createCommandAllocator(QueueClass queueClass) = 0;
		virtual void collectGarbage() {}
		[[nodiscard]] virtual RHIHotPathCounters getHotPathCounters() const noexcept
		{
			return snapshotHotPathCounters(getBackendInfo().type);
		}
		virtual void resetHotPathCounters() noexcept
		{
			demo::rhi::resetHotPathCounters(getBackendInfo().type);
		}

		// --- Backend object factories (init sink, RDEV-06) ---
		// initSurface initializes the WSI surface from the backend-internal
		// instance/physicalDevice; the render layer never touches the natives.
		virtual void initSurface(Surface& surface, const WindowHandle& window) = 0;

		// createSwapchain builds the backend swapchain for an initialized surface.
		// All native handles (device/queue/surface/cmd pool) stay backend-internal.
		virtual std::unique_ptr<Swapchain> createSwapchain(Surface& surface, bool vSync) = 0;

		// GPU timestamp tick period in nanoseconds (for GPU profiling). 0 when unknown.
		virtual float getTimestampPeriodNs() const { return 0.0f; }

		// D3D12/Metal: conservative default — no capability assumed until backend overrides.
		// Vulkan backend queries vkGetPhysicalDeviceFormatProperties with optimalTilingFeatures.
		virtual bool isFormatSupported(TextureFormat /*format*/, FormatFeatureFlag /*feature*/) const { return false; }

		virtual void waitIdle() = 0;

		// --- Texture views ---
		// createTextureView builds a backend view from the desc and registers an owned handle.
		virtual TextureViewHandle createTextureView(const TextureViewCreateDesc& desc) = 0;
		virtual void destroyTextureView(TextureViewHandle handle) = 0;

		// --- Textures (images) ---
		// createTexture creates an RHI-owned texture.
		// destroyTexture invalidates the logical handle and retires owned storage.
		virtual TextureHandle createTexture(const TextureDesc&) = 0;

		virtual void destroyTexture(TextureHandle handle) = 0;

		// ----- Modern GPU interface (Wave 0 contract) ----------------------------
		// destroy* invalidates the logical handle immediately. For owned resources,
		// physical backend destruction is delayed until the backend retirement point.

		// --- Buffers ---
		virtual BufferHandle createBuffer(const BufferDesc&) = 0;

		virtual void destroyBuffer(BufferHandle) = 0;

		virtual GpuPtr getBufferGpuAddress(BufferHandle) const = 0;

		virtual void* mapBuffer(BufferHandle) = 0;

		virtual void unmapBuffer(BufferHandle) = 0;

		virtual Result<MappedBufferRange> mapBufferRange(BufferHandle, const BufferMapDesc&)
		{
			return Result<MappedBufferRange>::fail(RHIErrorCode::unsupported, "Explicit buffer mapping is unsupported" );
		}
		virtual RHIResult flushMappedBufferRange(BufferHandle, uint64_t, uint64_t)
		{
			return RHIResult::fail(RHIErrorCode::unsupported, "Mapped-range flush is unsupported" );
		}
		virtual RHIResult invalidateMappedBufferRange(BufferHandle, uint64_t, uint64_t)
		{
			return RHIResult::fail(RHIErrorCode::unsupported, "Mapped-range invalidate is unsupported" );
		}

		// --- Sampler ---
		virtual SamplerHandle createSampler(const SamplerDesc&) = 0;

		virtual void destroySampler(SamplerHandle) = 0;

		// --- Temporal upscaling (MetalFX on Metal; unsupported elsewhere) --------
		// Reconstructs a display-resolution image from input-resolution color +
		// depth + motion + sub-pixel jitter. The backend owns the output texture;
		// the returned handle is stable until the next resize/deinit and is fed to
		// the post chain in place of the internal TAA resolve.
		struct TemporalUpscaleDesc
		{
			TextureHandle color{};   // input-resolution HDR color
			TextureHandle depth{};   // input-resolution depth
			TextureHandle motion{};  // input-resolution motion vectors (RG16F)
			TextureHandle output{};  // optional external display-res output (needs storage usage); if null the backend owns one
			uint32_t inputWidth{0};
			uint32_t inputHeight{0};
			uint32_t outputWidth{0};
			uint32_t outputHeight{0};
			float jitterX{0.0f};     // pixel-space Halton offset (-0.5..0.5)
			float jitterY{0.0f};
			bool depthReversed{true};
			bool resetHistory{false};
		};
		virtual bool supportsTemporalUpscaling() const { return false; }
		virtual TextureHandle encodeTemporalUpscale(CommandBuffer&, const TemporalUpscaleDesc&)
		{
			return {};
		}

		// --- Generic Hardware Ray Tracing Acceleration Structures (cross-backend symmetric) ---
		virtual AccelerationStructureSizes queryAccelerationStructureSizes(
			const AccelerationStructureBuildDesc&) const { return {}; }
		virtual AccelerationStructureHandle createAccelerationStructure(
			const AccelerationStructureDesc&) { return {}; }
		virtual void destroyAccelerationStructure(AccelerationStructureHandle) {}
		virtual uint32_t getRTInstanceStride() const { return 0; }
		virtual bool writeRTInstances(
			std::span<const RTInstanceDesc>, std::span<std::byte>) const { return false; }
		virtual uint64_t getAccelerationStructureGpuId(
			AccelerationStructureHandle) const { return 0; }

		// --- Scene ray-tracing acceleration structure (Metal on Metal; no-op elsewhere) ---
		// Builds BLAS-per-mesh + instance TLAS from scene geometry for hardware RT
		// (DDGI / reflections). Indices must be local to each mesh's vertex range.
		struct SceneBlasGeometryDesc
		{
			BufferHandle vertexBuffer{};
			uint64_t vertexBufferOffset{0};
			uint32_t vertexStride{48};
			uint32_t vertexCount{0};
			BufferHandle indexBuffer{};
			uint64_t indexBufferOffset{0};
			uint32_t indexCount{0};
		};
		struct SceneInstanceDesc
		{
			uint32_t blasIndex{0};
			float transform[16]{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
			bool opaque{true};
		};
		virtual bool buildSceneAccelerationStructure(
			const std::vector<SceneBlasGeometryDesc>&,
			const std::vector<SceneInstanceDesc>&) { return false; }
		virtual bool sceneAccelerationStructureValid() const { return false; }
		// Native TLAS resource ID for RT shader binding (0 when invalid).
		virtual uint64_t sceneTlasResourceID() const { return 0; }

		// --- DDGI hardware-RT probe trace (inline RayQuery vs scene TLAS) ---
		// Encodes the MSC-compiled inline-RayQuery DDGI trace kernel using the
		// Metal shader converter GRS + descriptor-table binding model, makes the
		// TLAS/BLAS and argument buffers resident, and issues the indirect
		// dispatch on the supplied compute encoder. Returns false when the
		// backend has no hardware-RT path (caller falls back to SDF marching).
		struct DDGIRayQueryTraceDesc
		{
			PipelineHandle pipeline{};              // MSC inline-RayQuery kernel
			TextureViewHandle probesData{};         // t0
			TextureViewHandle globalSDF{};          // t1 (Texture3D)
			BufferHandle ddgiData{};                // t4 (StructuredBuffer)
			TextureViewHandle globalAlbedo{};       // t5 (Texture3D)
			TextureViewHandle environment{};        // t6
			TextureViewHandle probesDataHistory{};      // t7
			TextureViewHandle probesDistanceHistory{};  // t8
			TextureViewHandle probesIrradianceHistory{};// t9
			BufferHandle activeProbes{};            // u0 (RWStructuredBuffer)
			TextureViewHandle probesTrace{};        // u1 (RWTexture2D)
			SamplerHandle linearSampler{};          // s0
			SamplerHandle sdfSampler{};             // s1
			SamplerHandle dataHistorySampler{};     // s2
			SamplerHandle distanceHistorySampler{}; // s3
			SamplerHandle irradianceHistorySampler{}; // s4
			uint32_t cascadeIndex{0};               // b0 CBV (FlaxDDGICascadePush)
			// Unique in-flight slot (frame*cascade). Each slot gets its own GRS /
			// descriptor tables so CPU writes cannot race ahead of GPU reads.
			uint32_t slotIndex{0};
			BufferHandle indirectArgs{};
			uint64_t indirectOffset{0};
		};
		virtual bool encodeDDGIRayQueryTrace(
			CommandBuffer&, ComputeEncoder&, const DDGIRayQueryTraceDesc&) { return false; }

		// Encodes the MSC-compiled inline-RayQuery RTGI kernel: one dispatch per
		// shaded pixel traces hemisphere rays against the scene TLAS and writes a
		// screen-space irradiance texture consumed by the lighting pass.
		struct RTGIRayQueryTraceDesc
		{
			PipelineHandle pipeline{};            // MSC inline-RayQuery kernel
			TextureViewHandle environment{};      // t0 (equirect)
			TextureViewHandle gbufferPacked{};    // t1 (oct normal, metallic, ao)
			BufferHandle instanceShading{};       // t3 (instance-ordered RTGIInstance array)
			TextureViewHandle sceneDepth{};       // t2
			TextureViewHandle gbuffer0{};         // t4 (baseColor + roughness)
			BufferHandle vertexArena{};           // t5 (shared vertex ByteAddressBuffer)
			BufferHandle indexArena{};            // t6 (shared index ByteAddressBuffer)
			BufferHandle pointLights{};           // t7 (StructuredBuffer point lights)
			BufferHandle spotLights{};            // t8 (StructuredBuffer spot lights)
			TextureViewHandle prevHDR{};          // t9 (previous-frame HDR feedback)
			TextureViewHandle prevDepth{};        // t11 (previous-frame depth)
			TextureViewHandle output{};           // u0 (RWTexture2D irradiance)
			SamplerHandle linearSampler{};        // s0
			uint32_t slotIndex{0};                // per-in-flight GRS / descriptor set
			uint32_t kernelIndex{0};              // 0 = diffuse, 1 = reflection (T1.3)
			// b0 CBV (matches RTGIParams in shaders/rtgi_trace.slang).
			float viewProjection[16]{};
			float inverseViewProjection[16]{};
			float cameraPosition[3]{};
			float sunDirection[3]{};
			float sunIntensity{1.0f};
			float sunColor[3]{};
			float maxDistance{30.0f};
			uint32_t raysPerPixel{8};
			float intensity{1.0f};
			uint32_t frameIndex{0};
			float normalBias{0.02f};
			float hitBias{0.01f};
			float environmentIntensity{1.0f};
			uint32_t outputWidth{0};
			uint32_t outputHeight{0};
			// Extended CBV (T1.3): appended float4-aligned blocks after params1.
			float prevViewProjection[16]{};
			uint32_t instanceCount{0};
			uint32_t pointLightCount{0};
			uint32_t spotLightCount{0};
			uint32_t maxLocalLights{4};
			float reflectionRoughnessCutoff{0.6f};
			float multiBounceIntensity{1.0f};
			uint32_t flags{0};                    // bit0 multiBounce, bit1 localLights, bit2 emissive, bit3 sunShadow
			float resolutionScale{1.0f};
			float feedbackNearPlane{0.1f};        // reverse-Z near for prev-depth linearization (T2.6)
		};
		virtual bool encodeRTGIRayQueryTrace(
			CommandBuffer&, ComputeEncoder&, const RTGIRayQueryTraceDesc&) { return false; }

		// --- Argument layout / table ---
		virtual ArgumentLayoutHandle createArgumentLayout(const ArgumentLayoutDesc&) = 0;

		virtual void destroyArgumentLayout(ArgumentLayoutHandle) = 0;

		virtual ArgumentTableHandle createArgumentTable(const ArgumentTableCreateDesc&) = 0;

		virtual void destroyArgumentTable(ArgumentTableHandle) = 0;

		virtual void updateArgumentTable(ArgumentTableHandle, ArgumentWriteBatch writes) = 0;

		virtual ArgumentLayoutHandle getArgumentTableLayout(ArgumentTableHandle) const = 0;

		// --- Pipeline ---
		virtual PipelineHandle createGraphicsPipeline(const GraphicsPipelineDesc&) = 0;

		virtual PipelineHandle createComputePipeline(const ComputePipelineDesc&) = 0;

		virtual void destroyPipeline(PipelineHandle) = 0;

		// --- Query pool ---
		virtual QueryPoolHandle createQueryPool(uint32_t queryCount) = 0;

		virtual void destroyQueryPool(QueryPoolHandle) = 0;

		virtual uint64_t getQueryPoolResult(QueryPoolHandle, uint32_t queryIndex) = 0;

		// Non-blocking batch read. Writes queryCount (value, availability) pairs into outPairs
		// (size >= queryCount*2). availability==0 means the result is not yet ready. Returns
		// false if the whole batch could not be read.
		virtual bool getQueryPoolResultsWithAvailability(QueryPoolHandle, uint32_t firstQuery,
		                                                 std::span<uint64_t> outValueAvailabilityPairs) = 0;

		virtual ShaderLibraryHandle createShaderLibrary(const ShaderLibraryDesc&) = 0;

		virtual void destroyShaderLibrary(ShaderLibraryHandle) = 0;

		virtual Result<ResidencySetHandle> createResidencySet(const ResidencySetDesc&)
		{
			return Result<ResidencySetHandle>::fail(RHIErrorCode::unsupported, "Explicit residency is unsupported" );
		}
		virtual RHIResult destroyResidencySet(ResidencySetHandle)
		{
			return RHIResult::fail(RHIErrorCode::unsupported, "Explicit residency is unsupported" );
		}
		virtual RHIResult updateResidencySet(ResidencySetHandle, const ResidencyUpdateBatch&)
		{
			return RHIResult::fail(RHIErrorCode::unsupported, "Explicit residency is unsupported" );
		}

	};
} // namespace demo::rhi
