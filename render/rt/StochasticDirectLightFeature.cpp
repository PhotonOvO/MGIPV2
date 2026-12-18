#include "StochasticDirectLightFeature.h"

#include "../ArgumentTables.h"
#include "../GPUDrivenRenderer.h"
#include "AccelerationStructureManager.h"
#include "SignalReconstruction.h"
#include "../scene/GPUGeometryMaterialDB.h"
#include "../../shaders/shader_io.h"

#if defined(DEMO_HAS_RT_DIRECT_LIGHT_KERNEL) && DEMO_HAS_RT_DIRECT_LIGHT_KERNEL
#include "_autogen/rt_direct_light.metallib.h"
#endif
#if defined(DEMO_HAS_RTAO_KERNEL) && DEMO_HAS_RTAO_KERNEL
#include "_autogen/rtao_trace.metallib.h"
#endif
#if defined(DEMO_HAS_INTRO_RESTIR_KERNEL) && DEMO_HAS_INTRO_RESTIR_KERNEL
#include "_autogen/intro_restir_di.metallib.h"
#endif
#if defined(DEMO_HAS_INTRO_RESTIR_SPATIAL_KERNEL) && DEMO_HAS_INTRO_RESTIR_SPATIAL_KERNEL
#include "_autogen/intro_restir_di_spatial.metallib.h"
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <glm/glm.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <span>
#include <vector>

namespace demo
{
	namespace
	{
		struct alignas(16) RTDirectParamsCBV
		{
			float inverseViewProjection[16];
			float cameraPosition[4];
			float sunDirection[4];
			float sunColorAndRadius[4];
			float extentAndInvExtent[4];
			float params0[4];
			float params1[4];
			// ReSTIR DI (T031).
			float prevViewProjection[16];
			float params2[4];
			// P0-2: x = emissive instance count sampled as an area light by the direct pass.
			float params3[4];
		};

		struct alignas(16) RTAOParamsCBV
		{
			float inverseViewProjection[16];
			float cameraPosition[4];
			float extentAndInvExtent[4];
			float params0[4];
			float params1[4];
		};

		// A reservoir stores a light index, so any change to the point/spot layout invalidates
		// every stored sample (contract C-DI-1). Counts are enough: the direct kernel re-reads the
		// light buffers every dispatch and the sample is re-evaluated at the receiver.
		uint32_t directLightLayoutRevision(uint32_t pointCount, uint32_t spotCount)
		{
			uint32_t h = pointCount * 73856093u ^ spotCount * 19349663u;
			h ^= h >> 13u;
			return h == 0u ? 1u : h;
		}

		void clearTargetToBlack(
			const std::function<void(std::function<void(rhi::CommandBuffer&)>)>& executeUpload,
			rhi::TextureHandle image)
		{
			if (executeUpload == nullptr || image.isNull())
			{
				return;
			}
			executeUpload([image](rhi::CommandBuffer& cmdBuffer)
			{
				const rhi::TextureSubresourceRange range{
					.aspect = rhi::TextureAspect::color,
					.baseMipLevel = 0,
					.levelCount = 1,
					.baseArrayLayer = 0,
					.layerCount = 1,
				};
				const rhi::TextureBarrier barrier{
					.texture = image,
					.before = rhi::ResourceState::Undefined,
					.after = rhi::ResourceState::General,
					.range = range,
				};
				cmdBuffer.resourceBarrier(std::span{&barrier, 1}, {});
				cmdBuffer.clearColorTexture(
					image, range, rhi::ClearColorValue{0.0f, 0.0f, 0.0f, 0.0f});
				const rhi::TextureBarrier wawBarrier{
					.texture = image,
					.before = rhi::ResourceState::General,
					.after = rhi::ResourceState::General,
					.range = range,
				};
				cmdBuffer.resourceBarrier(std::span{&wawBarrier, 1}, {});
			});
		}

		// Clear-on-create sink: the registry asks for it inside create(), before any caller can see
		// the target (contract C-S-1), so no code path can forget to clear.
		class UploadClearSink final : public RTSignalClearSink
		{
		public:
			explicit UploadClearSink(
				const std::function<void(std::function<void(rhi::CommandBuffer&)>)>& executeUpload)
				: m_executeUpload(executeUpload)
			{
			}

			void clearSignalTarget(rhi::TextureHandle image, rhi::TextureViewHandle view,
			                       std::string_view debugName) override
			{
				(void)view;
				(void)debugName;
				clearTargetToBlack(m_executeUpload, image);
			}

		private:
			const std::function<void(std::function<void(rhi::CommandBuffer&)>)> m_executeUpload;
		};

		void createColorTarget(rhi::Device& device, rhi::Extent2D extent, const char* name,
		                       rhi::TextureHandle& outImg, rhi::TextureViewHandle& outView)
		{
			outImg = device.createTexture(rhi::TextureDesc{
				.dimension = rhi::TextureDimension::e2D,
				.format = rhi::TextureFormat::rgba16Sfloat,
				.usage = rhi::TextureUsageFlags::storage | rhi::TextureUsageFlags::sampled
					| rhi::TextureUsageFlags::transferSrc | rhi::TextureUsageFlags::transferDst,
				.extent = {extent.width, extent.height, 1u},
				.mipLevels = 1u,
				.arrayLayers = 1u,
				.debugName = name,
			});
			if (!outImg.isNull())
			{
				outView = device.createTextureView(rhi::TextureViewCreateDesc{
					.image = outImg,
					.format = rhi::TextureFormat::rgba16Sfloat,
					.viewType = rhi::ImageViewType::e2D,
					.aspect = rhi::TextureAspect::color,
					.levelCount = 1u,
					.layerCount = 1u,
					.debugName = name,
				});
			}
		}

	} // namespace

	bool StochasticDirectLightFeature::initialize(RenderDevice& renderDevice)
	{
		shutdown(renderDevice);
		rhi::Device& device = renderDevice.getRHIDevice();
		if (!device.queryCapabilities().rayQueryInCompute)
		{
			return false;
		}

		const std::array<rhi::ArgumentBinding, 12> srvBindings{{
			{0,  rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute, 1},
			{1,  rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute, 1},
			{2,  rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute, 1},
			{3,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
			{5,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
			{6,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
			{7,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
			{8,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
			// P0-2: emissive instances sampled as an area light by the direct pass.
			{9,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
			{10, rhi::ArgumentType::accelerationStructure, rhi::ShaderStage::compute, 1},
			{12, rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
			{16, rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute,
			 GPUGeometryMaterialDB::kMaxBindlessMaterialTextures, true},
		}};
		m_srvLayout = device.createArgumentLayout(rhi::ArgumentLayoutDesc{
			.bindings = srvBindings, .debugName = "rt-direct-srv"});

		const std::array<rhi::ArgumentBinding, 2> directUavBindings{{
			{0, rhi::ArgumentType::storageTexture, rhi::ShaderStage::compute, 1},
			{1, rhi::ArgumentType::storageTexture, rhi::ShaderStage::compute, 1},
		}};
		m_directUavLayout = device.createArgumentLayout(rhi::ArgumentLayoutDesc{
			.bindings = directUavBindings, .debugName = "rt-direct-uav"});

		// ReSTIR adds ping-pong reservoir history buffers on u2 (prev) and u3 (curr) (T031).
		const std::array<rhi::ArgumentBinding, 4> restirUavBindings{{
			{0, rhi::ArgumentType::storageTexture, rhi::ShaderStage::compute, 1},
			{1, rhi::ArgumentType::storageTexture, rhi::ShaderStage::compute, 1},
			{2, rhi::ArgumentType::storageBuffer,  rhi::ShaderStage::compute, 1},
			{3, rhi::ArgumentType::storageBuffer,  rhi::ShaderStage::compute, 1},
		}};
		m_restirUavLayout = device.createArgumentLayout(rhi::ArgumentLayoutDesc{
			.bindings = restirUavBindings, .debugName = "rt-restir-uav"});

		const std::array<rhi::ArgumentBinding, 1> rtaoUavBindings{{
			{0, rhi::ArgumentType::storageTexture, rhi::ShaderStage::compute, 1},
		}};
		m_rtaoUavLayout = device.createArgumentLayout(rhi::ArgumentLayoutDesc{
			.bindings = rtaoUavBindings, .debugName = "rtao-uav"});

		const std::array<rhi::ArgumentBinding, 1> samplerBindings{{
			{0, rhi::ArgumentType::sampler, rhi::ShaderStage::compute, 1},
		}};
		m_samplerLayout = device.createArgumentLayout(rhi::ArgumentLayoutDesc{
			.bindings = samplerBindings, .debugName = "rt-direct-sampler"});

		const std::array<rhi::ArgumentBinding, 1> cbvBindings{{
			{0, rhi::ArgumentType::uniformBuffer, rhi::ShaderStage::compute, 1},
		}};
		m_cbvLayout = device.createArgumentLayout(rhi::ArgumentLayoutDesc{
			.bindings = cbvBindings, .debugName = "rt-direct-cbv"});

		for (uint32_t i = 0; i < kFrameSlots; ++i)
		{
			m_directSrvTables[i] = createOwnedTable(renderDevice.getRHIDevice(), m_srvLayout, "rt-direct-srv");
			m_directUavTables[i] = createOwnedTable(renderDevice.getRHIDevice(), m_directUavLayout, "rt-direct-uav");
			m_directSmpTables[i] = createOwnedTable(renderDevice.getRHIDevice(), m_samplerLayout, "rt-direct-smp");
			m_directCbvTables[i] = createOwnedTable(renderDevice.getRHIDevice(), m_cbvLayout, "rt-direct-cbv");
			m_restirUavTables[i] = createOwnedTable(renderDevice.getRHIDevice(), m_restirUavLayout, "rt-restir-uav");
			m_restirSpatialUavTables[i] = createOwnedTable(renderDevice.getRHIDevice(), m_restirUavLayout, "rt-restir-spatial-uav");
			m_rtaoSrvTables[i] = createOwnedTable(renderDevice.getRHIDevice(), m_srvLayout, "rtao-srv");
			m_rtaoUavTables[i] = createOwnedTable(renderDevice.getRHIDevice(), m_rtaoUavLayout, "rtao-uav");
			m_rtaoSmpTables[i] = createOwnedTable(renderDevice.getRHIDevice(), m_samplerLayout, "rtao-smp");
			m_rtaoCbvTables[i] = createOwnedTable(renderDevice.getRHIDevice(), m_cbvLayout, "rtao-cbv");
		}

#if defined(DEMO_HAS_RT_DIRECT_LIGHT_KERNEL) && DEMO_HAS_RT_DIRECT_LIGHT_KERNEL
		{
			const std::array<rhi::ArgumentLayoutHandle, 4> layouts{
				m_srvLayout, m_directUavLayout, m_samplerLayout, m_cbvLayout};
			const rhi::PipelineBindingSchemaStorage schema{layouts, {}};
			m_directShaderLib = device.createShaderLibrary(rhi::ShaderLibraryDesc{
				.format = rhi::ShaderIRFormat::metalLibrary,
				.data = std::as_bytes(std::span{rt_direct_light_metallib, std::size(rt_direct_light_metallib)}),
				.debugName = "rt-direct-light-lib",
			});
			if (!m_directShaderLib.isNull())
			{
				m_directPipeline = device.createComputePipeline(rhi::ComputePipelineDesc{
					.shaderStage = {.stage = rhi::ShaderStage::compute,
					                .library = m_directShaderLib,
					                .entryPoint = "CS_StochasticDirectLight"},
					.bindingSchema = schema.view(),
					.threadgroupSize = {8u, 8u, 1u},
					.bindingABI = rhi::ComputeBindingABI::mscRootSignature,
				});
			}
		}
#endif

#if defined(DEMO_HAS_INTRO_RESTIR_KERNEL) && DEMO_HAS_INTRO_RESTIR_KERNEL
		{
			const std::array<rhi::ArgumentLayoutHandle, 4> layouts{
				m_srvLayout, m_restirUavLayout, m_samplerLayout, m_cbvLayout};
			const rhi::PipelineBindingSchemaStorage schema{layouts, {}};
			m_restirShaderLib = device.createShaderLibrary(rhi::ShaderLibraryDesc{
				.format = rhi::ShaderIRFormat::metalLibrary,
				.data = std::as_bytes(std::span{intro_restir_di_metallib,
				                                std::size(intro_restir_di_metallib)}),
				.debugName = "rt-restir-di-lib",
			});
			if (!m_restirShaderLib.isNull())
			{
				m_restirPipeline = device.createComputePipeline(rhi::ComputePipelineDesc{
					.shaderStage = {.stage = rhi::ShaderStage::compute,
					                .library = m_restirShaderLib,
					                .entryPoint = "CS_ReSTIRDIReuse"},
					.bindingSchema = schema.view(),
					.threadgroupSize = {8u, 8u, 1u},
					.bindingABI = rhi::ComputeBindingABI::mscRootSignature,
				});
			}
		}
#endif

#if defined(DEMO_HAS_INTRO_RESTIR_SPATIAL_KERNEL) && DEMO_HAS_INTRO_RESTIR_SPATIAL_KERNEL
		{
			const std::array<rhi::ArgumentLayoutHandle, 4> layouts{
				m_srvLayout, m_restirUavLayout, m_samplerLayout, m_cbvLayout};
			const rhi::PipelineBindingSchemaStorage schema{layouts, {}};
			m_restirSpatialShaderLib = device.createShaderLibrary(rhi::ShaderLibraryDesc{
				.format = rhi::ShaderIRFormat::metalLibrary,
				.data = std::as_bytes(std::span{intro_restir_di_spatial_metallib,
				                                std::size(intro_restir_di_spatial_metallib)}),
				.debugName = "rt-restir-di-spatial-lib",
			});
			if (!m_restirSpatialShaderLib.isNull())
			{
				m_restirSpatialPipeline = device.createComputePipeline(rhi::ComputePipelineDesc{
					.shaderStage = {.stage = rhi::ShaderStage::compute,
					                .library = m_restirSpatialShaderLib,
					                .entryPoint = "CS_ReSTIRDISpatial"},
					.bindingSchema = schema.view(),
					.threadgroupSize = {8u, 8u, 1u},
					.bindingABI = rhi::ComputeBindingABI::mscRootSignature,
				});
			}
		}
#endif

#if defined(DEMO_HAS_RTAO_KERNEL) && DEMO_HAS_RTAO_KERNEL
		{
			const std::array<rhi::ArgumentLayoutHandle, 4> layouts{
				m_srvLayout, m_rtaoUavLayout, m_samplerLayout, m_cbvLayout};
			const rhi::PipelineBindingSchemaStorage schema{layouts, {}};
			m_rtaoShaderLib = device.createShaderLibrary(rhi::ShaderLibraryDesc{
				.format = rhi::ShaderIRFormat::metalLibrary,
				.data = std::as_bytes(std::span{rtao_trace_metallib, std::size(rtao_trace_metallib)}),
				.debugName = "rtao-trace-lib",
			});
			if (!m_rtaoShaderLib.isNull())
			{
				m_rtaoPipeline = device.createComputePipeline(rhi::ComputePipelineDesc{
					.shaderStage = {.stage = rhi::ShaderStage::compute,
					                .library = m_rtaoShaderLib,
					                .entryPoint = "CS_TraceRTAO"},
					.bindingSchema = schema.view(),
					.threadgroupSize = {8u, 8u, 1u},
					.bindingABI = rhi::ComputeBindingABI::mscRootSignature,
				});
			}
		}
#endif
		return isDirectLightReady() || isRTAOReady();
	}

	void StochasticDirectLightFeature::ensureExtent(
		RenderDevice& renderDevice, rhi::Extent2D extent,
		const std::function<void(std::function<void(rhi::CommandBuffer&)>)>& executeUpload)
	{
		if (extent.width == 0u || extent.height == 0u)
			return;
		if (m_extent.width == extent.width && m_extent.height == extent.height
			&& !m_directDiffuseRaw.isNull())
		{
			return;
		}
		destroyTargets(renderDevice);
		rhi::Device& device = renderDevice.getRHIDevice();

		// T033: one registry owns the three demodulated triples. create() clears every target
		// through the sink before returning (C-S-1), so the local clear loop is gone.
		UploadClearSink clearSink(executeUpload);
		SignalPolicy policy{};
		policy.denoiseIterations = 2u;
		policy.depthTolerance = 0.10f; // single linear depth space (T034)
		policy.maxHistoryLength = 20u; // 1-ray soft sun penumbra needs >=16 frames to stop boiling on edges
		m_signalRegistry.release(device);
		m_directDiffuseSignal = m_signalRegistry.create(
			device, clearSink, RTSignalKind::DirectDiffuse, "RTDirectDiffuse", extent, 1.0f, policy);
		m_directSpecularSignal = m_signalRegistry.create(
			device, clearSink, RTSignalKind::DirectSpecular, "RTDirectSpecular", extent, 1.0f, policy);
		m_rtaoSignal = m_signalRegistry.create(
			device, clearSink, RTSignalKind::AmbientOcclusion, "RTAO", extent, 1.0f, policy);
		cacheSignalTargets();
		if (m_directDiffuseRaw.isNull() || m_directSpecularRaw.isNull() || m_rtaoRaw.isNull())
		{
			// A failed create leaves the feature with no targets; the callers already treat that as
			// "direct lighting unavailable" instead of binding null views.
			m_extent = {};
			return;
		}
		// ReSTIR DI reservoir history (T029). Allocated here, never during recording, and it keeps
		// its last light-layout revision so a layout change only schedules a clear.
		m_restir.ensure(renderDevice, extent, m_restir.getLightLayoutRevision());
		m_extent = extent;
	}

	void StochasticDirectLightFeature::destroyTargets(RenderDevice& renderDevice)
	{
		rhi::Device& device = renderDevice.getRHIDevice();
		// The registry owns the textures; dropping its signals is the release (T033).
		m_signalRegistry.release(device);
		m_directDiffuseSignal = {};
		m_directSpecularSignal = {};
		m_rtaoSignal = {};
		clearCachedSignalTargets();
		m_extent = {};
	}

	SignalPolicy StochasticDirectLightFeature::directSignalPolicy() const
	{
		const RTSignal* signal = m_signalRegistry.resolve(m_directDiffuseSignal);
		return signal != nullptr ? signal->policy : SignalPolicy{};
	}

	void StochasticDirectLightFeature::cacheSignalTargets()
	{
		clearCachedSignalTargets();
		const RTSignal* diffuse = m_signalRegistry.resolve(m_directDiffuseSignal);
		const RTSignal* specular = m_signalRegistry.resolve(m_directSpecularSignal);
		const RTSignal* rtao = m_signalRegistry.resolve(m_rtaoSignal);
		if (diffuse != nullptr)
		{
			m_directDiffuseRaw = diffuse->raw;
			m_directDiffuseRawView = diffuse->rawView;
			m_directDiffuseHistory[0] = diffuse->history[0];
			m_directDiffuseHistoryView[0] = diffuse->historyView[0];
			m_directDiffuseHistory[1] = diffuse->history[1];
			m_directDiffuseHistoryView[1] = diffuse->historyView[1];
			m_directDiffuseResolved = diffuse->resolved;
			m_directDiffuseResolvedView = diffuse->resolvedView;
		}
		if (specular != nullptr)
		{
			m_directSpecularRaw = specular->raw;
			m_directSpecularRawView = specular->rawView;
			m_directSpecularHistory[0] = specular->history[0];
			m_directSpecularHistoryView[0] = specular->historyView[0];
			m_directSpecularHistory[1] = specular->history[1];
			m_directSpecularHistoryView[1] = specular->historyView[1];
			m_directSpecularResolved = specular->resolved;
			m_directSpecularResolvedView = specular->resolvedView;
		}
		if (rtao != nullptr)
		{
			m_rtaoRaw = rtao->raw;
			m_rtaoRawView = rtao->rawView;
			m_rtaoHistory[0] = rtao->history[0];
			m_rtaoHistoryView[0] = rtao->historyView[0];
			m_rtaoHistory[1] = rtao->history[1];
			m_rtaoHistoryView[1] = rtao->historyView[1];
			m_rtaoResolved = rtao->resolved;
			m_rtaoResolvedView = rtao->resolvedView;
		}
	}

	void StochasticDirectLightFeature::clearCachedSignalTargets()
	{
		m_directDiffuseRaw = {};
		m_directDiffuseRawView = {};
		m_directDiffuseHistory[0] = {};
		m_directDiffuseHistoryView[0] = {};
		m_directDiffuseHistory[1] = {};
		m_directDiffuseHistoryView[1] = {};
		m_directDiffuseResolved = {};
		m_directDiffuseResolvedView = {};
		m_directSpecularRaw = {};
		m_directSpecularRawView = {};
		m_directSpecularHistory[0] = {};
		m_directSpecularHistoryView[0] = {};
		m_directSpecularHistory[1] = {};
		m_directSpecularHistoryView[1] = {};
		m_directSpecularResolved = {};
		m_directSpecularResolvedView = {};
		m_rtaoRaw = {};
		m_rtaoRawView = {};
		m_rtaoHistory[0] = {};
		m_rtaoHistoryView[0] = {};
		m_rtaoHistory[1] = {};
		m_rtaoHistoryView[1] = {};
		m_rtaoResolved = {};
		m_rtaoResolvedView = {};
	}

	void StochasticDirectLightFeature::shutdown(RenderDevice& renderDevice)
	{
		destroyTargets(renderDevice);
		rhi::Device& device = renderDevice.getRHIDevice();
		if (!m_directPipeline.isNull()) device.destroyPipeline(m_directPipeline);
		if (!m_restirPipeline.isNull()) device.destroyPipeline(m_restirPipeline);
		if (!m_restirSpatialPipeline.isNull()) device.destroyPipeline(m_restirSpatialPipeline);
		if (!m_rtaoPipeline.isNull()) device.destroyPipeline(m_rtaoPipeline);
		if (!m_directShaderLib.isNull()) device.destroyShaderLibrary(m_directShaderLib);
		if (!m_restirShaderLib.isNull()) device.destroyShaderLibrary(m_restirShaderLib);
		if (!m_restirSpatialShaderLib.isNull()) device.destroyShaderLibrary(m_restirSpatialShaderLib);
		m_restir.shutdown(renderDevice);
		if (!m_rtaoShaderLib.isNull()) device.destroyShaderLibrary(m_rtaoShaderLib);
		for (uint32_t i = 0; i < kFrameSlots; ++i)
		{
			const auto destroyTbl = [&](rhi::ArgumentTableHandle& t)
			{
				if (!t.isNull()) renderDevice.getRHIDevice().destroyArgumentTable(t);
				t = {};
			};
			destroyTbl(m_directSrvTables[i]);
			destroyTbl(m_directUavTables[i]);
			destroyTbl(m_directSmpTables[i]);
			destroyTbl(m_directCbvTables[i]);
			destroyTbl(m_restirUavTables[i]);
			destroyTbl(m_restirSpatialUavTables[i]);
			destroyTbl(m_rtaoSrvTables[i]);
			destroyTbl(m_rtaoUavTables[i]);
			destroyTbl(m_rtaoSmpTables[i]);
			destroyTbl(m_rtaoCbvTables[i]);
		}
		if (!m_srvLayout.isNull()) device.destroyArgumentLayout(m_srvLayout);
		if (!m_directUavLayout.isNull()) device.destroyArgumentLayout(m_directUavLayout);
		if (!m_restirUavLayout.isNull()) device.destroyArgumentLayout(m_restirUavLayout);
		if (!m_rtaoUavLayout.isNull()) device.destroyArgumentLayout(m_rtaoUavLayout);
		if (!m_samplerLayout.isNull()) device.destroyArgumentLayout(m_samplerLayout);
		if (!m_cbvLayout.isNull()) device.destroyArgumentLayout(m_cbvLayout);
		m_directPipeline = {};
		m_restirPipeline = {};
		m_restirSpatialPipeline = {};
		m_rtaoPipeline = {};
		m_directShaderLib = {};
		m_restirShaderLib = {};
		m_restirSpatialShaderLib = {};
		m_rtaoShaderLib = {};
		m_srvLayout = {};
		m_directUavLayout = {};
		m_restirUavLayout = {};
		m_rtaoUavLayout = {};
		m_samplerLayout = {};
		m_cbvLayout = {};
	}

	void StochasticDirectLightFeature::executeDirectLight(GPUDrivenRenderer& renderer,
	                                                      const PassContext& context)
	{
		if (!isDirectLightReady() || context.commandBuffer == nullptr || context.params == nullptr
			|| context.params->cameraUniforms == nullptr || context.transientAllocator == nullptr
			|| !renderer.isHybridRTDirectLightingActive())
		{
			return;
		}
		const auto& asManager = renderer.getASManager();
		const GPUDrivenFrameTargets* frameTargets = context.params->frameTargets;
		if (!asManager.isValid() || frameTargets == nullptr || frameTargets->surface.sceneDepthView.isNull()
			|| m_extent.width == 0u || m_extent.height == 0u)
		{
			return;
		}

		const auto& geomMatDB = renderer.getGeometryMaterialDB();
		const auto bindlessTexViews = geomMatDB.getBindlessTextureViews();
		const demo::DDGIConfig& cfg = renderer.getDDGIConfig();
		const shaderio::CameraUniforms& camera = *context.params->cameraUniforms;
		const glm::mat4 invViewProj = glm::inverse(camera.viewProjection);

		RTDirectParamsCBV params{};
		std::memcpy(params.inverseViewProjection, glm::value_ptr(invViewProj), sizeof(float) * 16);
		params.cameraPosition[0] = camera.cameraPosition.x;
		params.cameraPosition[1] = camera.cameraPosition.y;
		params.cameraPosition[2] = camera.cameraPosition.z;
		params.cameraPosition[3] = 1.0f;

		const glm::vec3 toSun = glm::normalize(-context.params->lightSettings.direction);
		params.sunDirection[0] = toSun.x;
		params.sunDirection[1] = toSun.y;
		params.sunDirection[2] = toSun.z;
		params.sunDirection[3] = 1.0f;
		params.sunColorAndRadius[0] = context.params->lightSettings.color.r;
		params.sunColorAndRadius[1] = context.params->lightSettings.color.g;
		params.sunColorAndRadius[2] = context.params->lightSettings.color.b;
		params.sunColorAndRadius[3] = std::max(cfg.rtSunAngularRadius, 0.0f);

		params.extentAndInvExtent[0] = static_cast<float>(m_extent.width);
		params.extentAndInvExtent[1] = static_cast<float>(m_extent.height);
		params.extentAndInvExtent[2] = 1.0f / static_cast<float>(m_extent.width);
		params.extentAndInvExtent[3] = 1.0f / static_cast<float>(m_extent.height);

		params.params0[0] = static_cast<float>(renderer.getTemporalFrameCounter());
		// Diagnostic mask (E4): bit1 gates the direct-pass local candidates.
		const char* directMaskEnv = std::getenv("MGIP_LOCAL_LIGHTS_MASK");
		const bool directLocalOn = directMaskEnv == nullptr
			|| (static_cast<uint32_t>(std::strtoul(directMaskEnv, nullptr, 10)) & 1u) != 0u;
		params.params0[1] = directLocalOn ? static_cast<float>(renderer.getActivePointLightCount()) : 0.0f;
		params.params0[2] = directLocalOn ? static_cast<float>(renderer.getActiveSpotLightCount()) : 0.0f;
		// 1 = single-sample MC NEE (Step 4), 8 = streaming RIS (Step 7). Same kernel and the same
		// one visibility ray per pixel either way; only the candidate stream length changes.
		params.params0[3] = static_cast<float>(std::clamp(cfg.rtDirectRisCandidates, 1u, 8u));

		params.params1[0] = 0.035f; // normalBias (prevents grazing normal-map self-shadowing)
		params.params1[1] = (!geomMatDB.getMaterialBuffer().isNull() && !bindlessTexViews.empty()) ? 1.0f : 0.0f;
		params.params1[2] = static_cast<float>(bindlessTexViews.size());
		params.params1[3] = static_cast<float>(std::clamp(cfg.rtDirectShadowRaysPerPixel, 1u, 4u));

		// ReSTIR DI (T031): reproject into the previous frame's actual (jittered) clip space so
		// reservoir history lookups land on the exact pixel under TAA / MetalFX jitter.
		std::memcpy(params.prevViewProjection,
		            glm::value_ptr(camera.prevJitteredViewProjection), sizeof(params.prevViewProjection));
		const uint32_t totalLocalLights =
			static_cast<uint32_t>(params.params0[1]) + static_cast<uint32_t>(params.params0[2]);
		const uint32_t lightLayoutRevision = directLightLayoutRevision(
			static_cast<uint32_t>(params.params0[1]), static_cast<uint32_t>(params.params0[2]));
		m_restir.noteLightLayoutRevision(lightLayoutRevision);
		const bool useRestir = cfg.rtDirectRestirEnabled && isRestirReady();
		const bool useRestirSpatial = useRestir && isRestirSpatialReady()
			&& cfg.rtDirectRestirSpatialNeighbors > 0u && totalLocalLights > 0u;
		params.params2[0] = static_cast<float>(lightLayoutRevision);
		params.params2[1] = static_cast<float>(std::clamp(cfg.rtDirectRestirMaxTemporalM, 1u, 32u));
		params.params2[2] = useRestirSpatial
			? static_cast<float>(std::clamp(cfg.rtDirectRestirSpatialNeighbors, 1u, 8u))
			: 0.0f;
		params.params2[3] = std::clamp(cfg.rtDirectRestirSpatialRadiusPx, 2.0f, 48.0f);
		// P0-2: emissive instances the direct pass samples as an area light (0 = feature off).
		params.params3[0] = static_cast<float>(renderer.getEmissiveLightCount());

		if (std::getenv("MGIP_EMITTER_TRACE") != nullptr)
		{
			static int logged = 0;
			if (logged < 2)
			{
				++logged;
				LOGI("[EmitterTrace] direct params3.x(emitters)=%.0f srv9bound=%d",
				     params.params3[0], renderer.getEmissiveLightBuffer().isNull() ? 0 : 1);
			}
		}
		const TransientAllocator::Allocation cbvAlloc =
			context.transientAllocator->allocate(sizeof(RTDirectParamsCBV), 256u);
		if (cbvAlloc.cpuPtr == nullptr)
			return;
		std::memcpy(cbvAlloc.cpuPtr, &params, sizeof(RTDirectParamsCBV));
		context.transientAllocator->flushAllocation(cbvAlloc, sizeof(RTDirectParamsCBV));

		RenderDevice& rd = renderer.getRenderDevice();
		std::vector<rhi::ArgumentWrite> srvWrites;
		srvWrites.reserve(11u + bindlessTexViews.size());
		srvWrites.push_back({.binding = 0, .type = rhi::ArgumentType::sampledTexture, .textureView = frameTargets->surface.gbufferViews[0]});
		srvWrites.push_back({.binding = 1, .type = rhi::ArgumentType::sampledTexture, .textureView = frameTargets->surface.gbufferViews[1]});
		srvWrites.push_back({.binding = 2, .type = rhi::ArgumentType::sampledTexture, .textureView = frameTargets->surface.sceneDepthView});
		if (!renderer.getRTGIInstanceBuffer().isNull())
			srvWrites.push_back({.binding = 3, .type = rhi::ArgumentType::storageBuffer, .buffer = renderer.getRTGIInstanceBuffer()});
		if (!renderer.getRTGeometryVertexArena().isNull())
			srvWrites.push_back({.binding = 5, .type = rhi::ArgumentType::storageBuffer, .buffer = renderer.getRTGeometryVertexArena()});
		if (!renderer.getRTGeometryIndexArena().isNull())
			srvWrites.push_back({.binding = 6, .type = rhi::ArgumentType::storageBuffer, .buffer = renderer.getRTGeometryIndexArena()});
		const rhi::BufferHandle pointBuf = renderer.getRTGIPointLightBuffer(context.frameIndex);
		const rhi::BufferHandle spotBuf = renderer.getRTGISpotLightBuffer(context.frameIndex);
		if (!pointBuf.isNull())
			srvWrites.push_back({.binding = 7, .type = rhi::ArgumentType::storageBuffer, .buffer = pointBuf});
		if (!spotBuf.isNull())
			srvWrites.push_back({.binding = 8, .type = rhi::ArgumentType::storageBuffer, .buffer = spotBuf});
		const rhi::BufferHandle emissiveBuf = renderer.getEmissiveLightBuffer();
		if (!emissiveBuf.isNull())
		{
			srvWrites.push_back({.binding = 9, .type = rhi::ArgumentType::storageBuffer, .buffer = emissiveBuf});
		}
		srvWrites.push_back({.binding = 10, .type = rhi::ArgumentType::accelerationStructure, .accelerationStructure = asManager.getTLAS()});
		if (!geomMatDB.getMaterialBuffer().isNull())
			srvWrites.push_back({.binding = 12, .type = rhi::ArgumentType::storageBuffer, .buffer = geomMatDB.getMaterialBuffer()});
		const uint32_t texLimit = static_cast<uint32_t>(std::min<size_t>(
			bindlessTexViews.size(), GPUGeometryMaterialDB::kMaxBindlessMaterialTextures));
		for (uint32_t i = 0; i < texLimit; ++i)
		{
			if (!bindlessTexViews[i].isNull())
			{
				srvWrites.push_back({.binding = 16u, .arrayElement = i,
				                     .type = rhi::ArgumentType::sampledTexture,
				                     .textureView = bindlessTexViews[i]});
			}
		}

		const std::array<rhi::ArgumentWrite, 2> uavWrites{{
			{.binding = 0, .type = rhi::ArgumentType::storageTexture, .textureView = m_directDiffuseRawView},
			{.binding = 1, .type = rhi::ArgumentType::storageTexture, .textureView = m_directSpecularRawView},
		}};
		const std::array<rhi::ArgumentWrite, 1> smpWrites{{
			{.binding = 0, .type = rhi::ArgumentType::sampler, .sampler = renderer.getLinearRepeatSampler()},
		}};
		const std::array<rhi::ArgumentWrite, 1> cbvWrites{{
			{.binding = 0, .type = rhi::ArgumentType::uniformBuffer,
			 .buffer = context.transientAllocator->getBufferHandle(),
			 .offset = cbvAlloc.offset, .size = sizeof(RTDirectParamsCBV)},
		}};

		const uint32_t slot = context.frameIndex % kFrameSlots;
		const auto srvTable = m_directSrvTables[slot];
		const auto uavTable = m_directUavTables[slot];
		const auto smpTable = m_directSmpTables[slot];
		const auto cbvTable = m_directCbvTables[slot];
		if (srvTable.isNull() || uavTable.isNull() || smpTable.isNull() || cbvTable.isNull())
			return;
		rhi::Device& dev = rd.getRHIDevice();
		dev.updateArgumentTable(srvTable, srvWrites);
		dev.updateArgumentTable(uavTable, uavWrites);
		dev.updateArgumentTable(smpTable, smpWrites);
		dev.updateArgumentTable(cbvTable, cbvWrites);

		// Step 8: ReSTIR DI temporal + pairwise-MIS spatial reuse when enabled and reservoirs exist.
		context.commandBuffer->beginEvent("StochasticDirectLightPass");
		asManager.bindResidency(*context.commandBuffer);
		const uint32_t gx = (m_extent.width + 7u) / 8u;
		const uint32_t gy = (m_extent.height + 7u) / 8u;
		if (useRestir)
		{
			if (m_restir.clearPending())
			{
				// Creation/resize/light-layout change: stale light indices must not be shaded.
				rhi::ComputeEncoder* clear = context.commandBuffer->beginComputePass();
				clear->fillBuffer(m_restir.getBuffer(0u), 0u, 0u, 0u);
				clear->fillBuffer(m_restir.getBuffer(1u), 0u, 0u, 0u);
				context.commandBuffer->endEncoding();
				context.commandBuffer->barrier(rhi::StageFlags::transfer, rhi::StageFlags::compute,
				                               rhi::HazardFlags::bufferWrites);
				m_restir.consumeClearPending();
			}
			const uint64_t temporalFrame = renderer.getTemporalFrameCounter();
			const rhi::BufferHandle prevReservoirBuf = m_restir.getReadBuffer(temporalFrame);
			const rhi::BufferHandle currReservoirBuf = m_restir.getWriteBuffer(temporalFrame);
			const std::array<rhi::ArgumentWrite, 4> restirUavWrites{{
				{.binding = 0, .type = rhi::ArgumentType::storageTexture, .textureView = m_directDiffuseRawView},
				{.binding = 1, .type = rhi::ArgumentType::storageTexture, .textureView = m_directSpecularRawView},
				{.binding = 2, .type = rhi::ArgumentType::storageBuffer, .buffer = prevReservoirBuf},
				{.binding = 3, .type = rhi::ArgumentType::storageBuffer, .buffer = currReservoirBuf},
			}};
			const auto restirUavTable = m_restirUavTables[slot];
			if (restirUavTable.isNull())
			{
				return;
			}
			dev.updateArgumentTable(restirUavTable, restirUavWrites);
			rhi::ComputeEncoder* enc = context.commandBuffer->beginComputePass();
			enc->setPipeline(m_restirPipeline);
			enc->setArgumentTable(0, srvTable);
			enc->setArgumentTable(1, restirUavTable);
			enc->setArgumentTable(2, smpTable);
			enc->setArgumentTable(3, cbvTable);
			enc->dispatch(rhi::DispatchDesc{gx, gy, 1u});
			context.commandBuffer->endEncoding();

			if (useRestirSpatial)
			{
				context.commandBuffer->barrier(rhi::StageFlags::compute, rhi::StageFlags::compute,
				                               rhi::HazardFlags::bufferWrites);
				// Spatial reuse reads post-temporal currReservoirBuf on u2 (read-only across all threads)
				// via its own persistent ArgumentTable so Metal 4 never mutates the table used above.
				const std::array<rhi::ArgumentWrite, 4> spatialUavWrites{{
					{.binding = 0, .type = rhi::ArgumentType::storageTexture, .textureView = m_directDiffuseRawView},
					{.binding = 1, .type = rhi::ArgumentType::storageTexture, .textureView = m_directSpecularRawView},
					{.binding = 2, .type = rhi::ArgumentType::storageBuffer, .buffer = currReservoirBuf},
					{.binding = 3, .type = rhi::ArgumentType::storageBuffer, .buffer = prevReservoirBuf},
				}};
				const auto spatialUavTable = m_restirSpatialUavTables[slot];
				if (!spatialUavTable.isNull())
				{
					dev.updateArgumentTable(spatialUavTable, spatialUavWrites);
					rhi::ComputeEncoder* spatialEnc = context.commandBuffer->beginComputePass();
					spatialEnc->setPipeline(m_restirSpatialPipeline);
					spatialEnc->setArgumentTable(0, srvTable);
					spatialEnc->setArgumentTable(1, spatialUavTable);
					spatialEnc->setArgumentTable(2, smpTable);
					spatialEnc->setArgumentTable(3, cbvTable);
					spatialEnc->dispatch(rhi::DispatchDesc{gx, gy, 1u});
					context.commandBuffer->endEncoding();
				}
			}
		}
		else
		{
			rhi::ComputeEncoder* enc = context.commandBuffer->beginComputePass();
			enc->setPipeline(m_directPipeline);
			enc->setArgumentTable(0, srvTable);
			enc->setArgumentTable(1, uavTable);
			enc->setArgumentTable(2, smpTable);
			enc->setArgumentTable(3, cbvTable);
			enc->dispatch(rhi::DispatchDesc{gx, gy, 1u});
			context.commandBuffer->endEncoding();
		}
		context.commandBuffer->barrier(rhi::StageFlags::compute, rhi::StageFlags::compute,
		                               rhi::HazardFlags::textureWrites);

		// Reconstruct both demodulated diffuse and GGX specular via unified SignalReconstruction.
		const uint32_t readIdx = static_cast<uint32_t>(renderer.getTemporalFrameCounter() & 1u);
		const uint32_t writeIdx = readIdx ^ 1u;
		const auto& surfaceHistory = renderer.getTemporalSurfaceHistory();
		const rhi::BufferHandle cameraBuffer =
			context.cameraAllocValid ? context.transientAllocator->getBufferHandle() : rhi::BufferHandle{};

		SignalReconstruction::DenoiseRequest base{};
		base.extent = m_extent;
		base.historyReadIndex = readIdx;
		base.historyWriteIndex = writeIdx;
		base.depthView = frameTargets->surface.sceneDepthView;
		base.gbuffer0View = frameTargets->surface.gbufferViews[0];
		base.gbuffer1View = frameTargets->surface.gbufferViews[1];
		base.velocityView = frameTargets->temporal.velocityView;
		base.prevDepthView = surfaceHistory.getPrevDepthView();
		base.prevNormalView = surfaceHistory.getPrevNormalView();
		base.cameraBuffer = cameraBuffer;
		base.cameraOffset = context.cameraAlloc.offset;
		base.temporalEnabled = true;
		base.spatialEnabled = true;
		// Single source for the reconstruction policy (T033): the registry owns the triple's
		// history length / depth tolerance, so the request cannot drift from it.
		const SignalPolicy policy = directSignalPolicy();
		base.maxHistoryFrames = policy.maxHistoryLength;
		base.depthTolerance = policy.depthTolerance;
		base.fastHistoryMaxFrames = 3u;
		base.spatialIterations = policy.denoiseIterations;
		base.varianceClampSigma = 2.0f;
		base.antiLagStrength = 1.0f;
		base.rawHasHitDistance = true;
		base.hitDistAdaptiveStrength = 1.0f;
		base.sunTanAngularRadius = std::tan(std::max(cfg.rtSunAngularRadius, 0.0f));


		{
			SignalReconstruction::DenoiseRequest req = base;
			req.kind = SignalReconstruction::SignalKind::DirectDiffuse;
			req.rawView = m_directDiffuseRawView;
			req.rawImage = m_directDiffuseRaw;
			req.historyReadView = m_directDiffuseHistoryView[readIdx];
			req.historyWriteView = m_directDiffuseHistoryView[writeIdx];
			req.historyWriteImage = m_directDiffuseHistory[writeIdx];
			req.resolvedView = m_directDiffuseResolvedView;
			req.resolvedImage = m_directDiffuseResolved;
			req.variancePhiL = 3.5f;
			req.roughnessEdgeWeight = 0.0f;
			renderer.getSignalReconstruction().execute(rd, context, req);
		}
		{
			SignalReconstruction::DenoiseRequest req = base;
			req.kind = SignalReconstruction::SignalKind::DirectSpecular;
			req.rawView = m_directSpecularRawView;
			req.rawImage = m_directSpecularRaw;
			req.historyReadView = m_directSpecularHistoryView[readIdx];
			req.historyWriteView = m_directSpecularHistoryView[writeIdx];
			req.historyWriteImage = m_directSpecularHistory[writeIdx];
			req.resolvedView = m_directSpecularResolvedView;
			req.resolvedImage = m_directSpecularResolved;
			req.variancePhiL = 3.0f;
			req.roughnessEdgeWeight = 12.0f;
			renderer.getSignalReconstruction().execute(rd, context, req);
		}

		context.commandBuffer->endEvent();
	}

	void StochasticDirectLightFeature::executeRTAO(GPUDrivenRenderer& renderer,
	                                               const PassContext& context) const
	{
		if (!isRTAOReady() || context.commandBuffer == nullptr || context.params == nullptr
			|| context.params->cameraUniforms == nullptr || context.transientAllocator == nullptr
			|| !renderer.isRTAOActive())
		{
			return;
		}
		const auto& asManager = renderer.getASManager();
		const GPUDrivenFrameTargets* frameTargets = context.params->frameTargets;
		if (!asManager.isValid() || frameTargets == nullptr || frameTargets->surface.sceneDepthView.isNull()
			|| m_extent.width == 0u || m_extent.height == 0u)
		{
			return;
		}

		const auto& geomMatDB = renderer.getGeometryMaterialDB();
		const auto bindlessTexViews = geomMatDB.getBindlessTextureViews();
		const demo::DDGIConfig& cfg = renderer.getDDGIConfig();
		const shaderio::CameraUniforms& camera = *context.params->cameraUniforms;
		const glm::mat4 invViewProj = glm::inverse(camera.viewProjection);

		RTAOParamsCBV params{};
		std::memcpy(params.inverseViewProjection, glm::value_ptr(invViewProj), sizeof(float) * 16);
		params.cameraPosition[0] = camera.cameraPosition.x;
		params.cameraPosition[1] = camera.cameraPosition.y;
		params.cameraPosition[2] = camera.cameraPosition.z;
		params.cameraPosition[3] = 1.0f;
		params.extentAndInvExtent[0] = static_cast<float>(m_extent.width);
		params.extentAndInvExtent[1] = static_cast<float>(m_extent.height);
		params.extentAndInvExtent[2] = 1.0f / static_cast<float>(m_extent.width);
		params.extentAndInvExtent[3] = 1.0f / static_cast<float>(m_extent.height);
		params.params0[0] = static_cast<float>(renderer.getTemporalFrameCounter());
		params.params0[1] = std::max(cfg.rtaoRadius, 0.25f);
		params.params0[2] = static_cast<float>(std::clamp(cfg.rtaoRaysPerPixel, 1u, 4u));
		params.params0[3] = 0.015f;
		params.params1[0] = (!geomMatDB.getMaterialBuffer().isNull() && !bindlessTexViews.empty()) ? 1.0f : 0.0f;
		params.params1[1] = static_cast<float>(bindlessTexViews.size());

		const TransientAllocator::Allocation cbvAlloc =
			context.transientAllocator->allocate(sizeof(RTAOParamsCBV), 256u);
		if (cbvAlloc.cpuPtr == nullptr)
			return;
		std::memcpy(cbvAlloc.cpuPtr, &params, sizeof(RTAOParamsCBV));
		context.transientAllocator->flushAllocation(cbvAlloc, sizeof(RTAOParamsCBV));

		RenderDevice& rd = renderer.getRenderDevice();
		std::vector<rhi::ArgumentWrite> srvWrites;
		srvWrites.reserve(10u + bindlessTexViews.size());
		srvWrites.push_back({.binding = 1, .type = rhi::ArgumentType::sampledTexture, .textureView = frameTargets->surface.gbufferViews[1]});
		srvWrites.push_back({.binding = 2, .type = rhi::ArgumentType::sampledTexture, .textureView = frameTargets->surface.sceneDepthView});
		if (!renderer.getRTGIInstanceBuffer().isNull())
			srvWrites.push_back({.binding = 3, .type = rhi::ArgumentType::storageBuffer, .buffer = renderer.getRTGIInstanceBuffer()});
		if (!renderer.getRTGeometryVertexArena().isNull())
			srvWrites.push_back({.binding = 5, .type = rhi::ArgumentType::storageBuffer, .buffer = renderer.getRTGeometryVertexArena()});
		if (!renderer.getRTGeometryIndexArena().isNull())
			srvWrites.push_back({.binding = 6, .type = rhi::ArgumentType::storageBuffer, .buffer = renderer.getRTGeometryIndexArena()});
		srvWrites.push_back({.binding = 10, .type = rhi::ArgumentType::accelerationStructure, .accelerationStructure = asManager.getTLAS()});
		if (!geomMatDB.getMaterialBuffer().isNull())
			srvWrites.push_back({.binding = 12, .type = rhi::ArgumentType::storageBuffer, .buffer = geomMatDB.getMaterialBuffer()});
		const uint32_t texLimit = static_cast<uint32_t>(std::min<size_t>(
			bindlessTexViews.size(), GPUGeometryMaterialDB::kMaxBindlessMaterialTextures));
		for (uint32_t i = 0; i < texLimit; ++i)
		{
			if (!bindlessTexViews[i].isNull())
			{
				srvWrites.push_back({.binding = 16u, .arrayElement = i,
				                     .type = rhi::ArgumentType::sampledTexture,
				                     .textureView = bindlessTexViews[i]});
			}
		}

		const std::array<rhi::ArgumentWrite, 1> uavWrites{{
			{.binding = 0, .type = rhi::ArgumentType::storageTexture, .textureView = m_rtaoRawView},
		}};
		const std::array<rhi::ArgumentWrite, 1> smpWrites{{
			{.binding = 0, .type = rhi::ArgumentType::sampler, .sampler = renderer.getLinearRepeatSampler()},
		}};
		const std::array<rhi::ArgumentWrite, 1> cbvWrites{{
			{.binding = 0, .type = rhi::ArgumentType::uniformBuffer,
			 .buffer = context.transientAllocator->getBufferHandle(),
			 .offset = cbvAlloc.offset, .size = sizeof(RTAOParamsCBV)},
		}};

		const uint32_t slot = context.frameIndex % kFrameSlots;
		const auto srvTable = m_rtaoSrvTables[slot];
		const auto uavTable = m_rtaoUavTables[slot];
		const auto smpTable = m_rtaoSmpTables[slot];
		const auto cbvTable = m_rtaoCbvTables[slot];
		if (srvTable.isNull() || uavTable.isNull() || smpTable.isNull() || cbvTable.isNull())
			return;
		rhi::Device& dev = rd.getRHIDevice();
		dev.updateArgumentTable(srvTable, srvWrites);
		dev.updateArgumentTable(uavTable, uavWrites);
		dev.updateArgumentTable(smpTable, smpWrites);
		dev.updateArgumentTable(cbvTable, cbvWrites);

		context.commandBuffer->beginEvent("RTAOPass");
		asManager.bindResidency(*context.commandBuffer);
		const uint32_t gx = (m_extent.width + 7u) / 8u;
		const uint32_t gy = (m_extent.height + 7u) / 8u;
		rhi::ComputeEncoder* enc = context.commandBuffer->beginComputePass();
		enc->setPipeline(m_rtaoPipeline);
		enc->setArgumentTable(0, srvTable);
		enc->setArgumentTable(1, uavTable);
		enc->setArgumentTable(2, smpTable);
		enc->setArgumentTable(3, cbvTable);
		enc->dispatch(rhi::DispatchDesc{gx, gy, 1u});
		context.commandBuffer->endEncoding();
		context.commandBuffer->barrier(rhi::StageFlags::compute, rhi::StageFlags::compute,
		                               rhi::HazardFlags::textureWrites);

		const uint32_t readIdx = static_cast<uint32_t>(renderer.getTemporalFrameCounter() & 1u);
		const uint32_t writeIdx = readIdx ^ 1u;
		const auto& surfaceHistory = renderer.getTemporalSurfaceHistory();
		const rhi::BufferHandle cameraBuffer =
			context.cameraAllocValid ? context.transientAllocator->getBufferHandle() : rhi::BufferHandle{};

		SignalReconstruction::DenoiseRequest req{};
		req.kind = SignalReconstruction::SignalKind::AmbientOcclusion;
		req.extent = m_extent;
		req.historyReadIndex = readIdx;
		req.historyWriteIndex = writeIdx;
		req.rawView = m_rtaoRawView;
		req.rawImage = m_rtaoRaw;
		req.historyReadView = m_rtaoHistoryView[readIdx];
		req.historyWriteView = m_rtaoHistoryView[writeIdx];
		req.historyWriteImage = m_rtaoHistory[writeIdx];
		req.resolvedView = m_rtaoResolvedView;
		req.resolvedImage = m_rtaoResolved;
		req.depthView = frameTargets->surface.sceneDepthView;
		req.gbuffer0View = frameTargets->surface.gbufferViews[0];
		req.gbuffer1View = frameTargets->surface.gbufferViews[1];
		req.velocityView = frameTargets->temporal.velocityView;
		req.prevDepthView = surfaceHistory.getPrevDepthView();
		req.prevNormalView = surfaceHistory.getPrevNormalView();
		req.cameraBuffer = cameraBuffer;
		req.cameraOffset = context.cameraAlloc.offset;
		req.temporalEnabled = true;
		req.spatialEnabled = true;
		req.maxHistoryFrames = 12u;
		req.fastHistoryMaxFrames = 3u;
		req.spatialIterations = 2u;
		req.varianceClampSigma = 1.5f;
		req.antiLagStrength = 1.0f;
		req.rawHasHitDistance = false;
		req.variancePhiL = 3.0f;
		req.hitDistAdaptiveStrength = 0.0f;
		req.roughnessEdgeWeight = 0.0f;
		renderer.getSignalReconstruction().execute(rd, context, req);

		context.commandBuffer->endEvent();
	}

	PassNode::HandleSlice<PassResourceDependency> StochasticDirectLightPass::getDependencies() const
	{
		static const std::array<PassResourceDependency, 4> deps = {
			PassResourceDependency::texture(kPassGBuffer0Handle, ResourceAccess::read, rhi::StageFlags::compute, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).required(),
			PassResourceDependency::texture(kPassGBuffer1Handle, ResourceAccess::read, rhi::StageFlags::compute, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).required(),
			PassResourceDependency::texture(kPassSceneDepthHandle, ResourceAccess::read, rhi::StageFlags::compute, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).required(),
			PassResourceDependency::texture(kPassVelocityHandle, ResourceAccess::read, rhi::StageFlags::compute, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).required(),
		};
		return {deps.data(), static_cast<uint32_t>(deps.size())};
	}

	void StochasticDirectLightPass::execute(const PassContext& context) const
	{
		if (m_renderer != nullptr)
			m_renderer->getStochasticDirectLightFeature().executeDirectLight(*m_renderer, context);
	}

	PassNode::HandleSlice<PassResourceDependency> RTAOPass::getDependencies() const
	{
		static const std::array<PassResourceDependency, 4> deps = {
			PassResourceDependency::texture(kPassGBuffer0Handle, ResourceAccess::read, rhi::StageFlags::compute, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).required(),
			PassResourceDependency::texture(kPassGBuffer1Handle, ResourceAccess::read, rhi::StageFlags::compute, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).required(),
			PassResourceDependency::texture(kPassSceneDepthHandle, ResourceAccess::read, rhi::StageFlags::compute, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).required(),
			PassResourceDependency::texture(kPassVelocityHandle, ResourceAccess::read, rhi::StageFlags::compute, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).required(),
		};
		return {deps.data(), static_cast<uint32_t>(deps.size())};
	}

	void RTAOPass::execute(const PassContext& context) const
	{
		if (m_renderer != nullptr)
			m_renderer->getStochasticDirectLightFeature().executeRTAO(*m_renderer, context);
	}
} // namespace demo
