#pragma once

#include "../Pass.h"
#include "../RenderDevice.h"
#include "../../rhi/RHIHandles.h"
#include "intro/DirectLightingRenderer.h"
#include "RTSignalRegistry.h"

#include <cstdint>

namespace demo
{
	class AccelerationStructureManager;
	class GPUGeometryMaterialDB;
	class SignalReconstruction;
	class TemporalSurfaceHistory;
	struct DDGIConfig;

	// Published immediately before recording. All references are borrowed.
	struct DirectLightingInputs
	{
		bool direct{};
		bool ao{};
		const AccelerationStructureManager* acceleration{};
		const GPUGeometryMaterialDB* geometry{};
		const DDGIConfig* config{};
		uint64_t temporalFrame{};
		uint32_t pointCount{};
		uint32_t spotCount{};
		uint32_t emissiveCount{};
		RenderDevice* device{};
		rhi::SamplerHandle sampler{};
		const TemporalSurfaceHistory* surface{};
		SignalReconstruction* reconstruction{};
		rhi::BufferHandle instances{};
		rhi::BufferHandle vertices{};
		rhi::BufferHandle indices{};
		rhi::BufferHandle points{};
		rhi::BufferHandle spots{};
		rhi::BufferHandle emissive{};

		[[nodiscard]] bool complete() const noexcept
		{
			return acceleration && geometry && config && device && surface && reconstruction;
		}
	};

	// Self-contained PC Hybrid RT Direct Lighting (2.B) + RTAO feature module.
	// Owns its MSC RayQuery pipelines, argument layouts, and per-signal raw /
	// temporal history / resolved targets, delegating denoising to the shared
	// SignalReconstruction service.
	class StochasticDirectLightFeature final
	{
	public:
		bool initialize(RenderDevice& renderDevice);
		// `executeUpload` runs an immediate upload command buffer; every created target is
		// explicitly cleared to transparent black because Metal private textures hold
		// undefined bytes (fp16 0xFFFF = NaN) and one NaN in a history kills the signal.
		void ensureExtent(RenderDevice& renderDevice, rhi::Extent2D extent,
		                  const std::function<void(std::function<void(rhi::CommandBuffer&)>)>&
		                      executeUpload);
		void shutdown(RenderDevice& renderDevice);

		void executeDirectLight(const DirectLightingInputs& inputs, const PassContext& context);
		void executeRTAO(const DirectLightingInputs& inputs, const PassContext& context) const;

		[[nodiscard]] bool isDirectLightReady() const { return !m_directPipeline.isNull(); }
		[[nodiscard]] bool isRestirReady() const { return !m_restirPipeline.isNull() && m_restir.isReady(); }
		[[nodiscard]] bool isRestirSpatialReady() const { return !m_restirSpatialPipeline.isNull() && m_restir.isReady(); }
		// ReSTIR DI reservoir ownership (T029): buffer + layout-revision invalidation.
		[[nodiscard]] DirectLightingRenderer& getRestir() noexcept { return m_restir; }
		[[nodiscard]] const DirectLightingRenderer& getRestir() const noexcept { return m_restir; }
		[[nodiscard]] bool isRTAOReady() const { return !m_rtaoPipeline.isNull(); }

		[[nodiscard]] rhi::TextureViewHandle getDirectDiffuseResolvedView() const { return m_directDiffuseResolvedView; }
		[[nodiscard]] rhi::TextureViewHandle getDirectSpecularResolvedView() const { return m_directSpecularResolvedView; }
		[[nodiscard]] rhi::TextureViewHandle getRTAOResolvedView() const { return m_rtaoResolvedView; }

	private:
		void destroyTargets(RenderDevice& renderDevice);
		// Cached views of the registry-owned triples (T033).
		[[nodiscard]] SignalPolicy directSignalPolicy() const;
		void cacheSignalTargets();
		void clearCachedSignalTargets();

		static constexpr uint32_t kFrameSlots = 3u;

		rhi::ArgumentLayoutHandle m_srvLayout{};
		rhi::ArgumentLayoutHandle m_directUavLayout{};
		// ReSTIR DI (T031): direct outputs + the reservoir history, so it needs its own UAV layout.
		rhi::ArgumentLayoutHandle m_restirUavLayout{};
		rhi::ArgumentLayoutHandle m_rtaoUavLayout{};
		rhi::ArgumentLayoutHandle m_samplerLayout{};
		rhi::ArgumentLayoutHandle m_cbvLayout{};

		rhi::ArgumentTableHandle m_directSrvTables[kFrameSlots]{};
		rhi::ArgumentTableHandle m_directUavTables[kFrameSlots]{};
		rhi::ArgumentTableHandle m_directSmpTables[kFrameSlots]{};
		rhi::ArgumentTableHandle m_directCbvTables[kFrameSlots]{};
		rhi::ArgumentTableHandle m_restirUavTables[kFrameSlots]{};
		rhi::ArgumentTableHandle m_restirSpatialUavTables[kFrameSlots]{};
		rhi::ArgumentTableHandle m_rtaoSrvTables[kFrameSlots]{};
		rhi::ArgumentTableHandle m_rtaoUavTables[kFrameSlots]{};
		rhi::ArgumentTableHandle m_rtaoSmpTables[kFrameSlots]{};
		rhi::ArgumentTableHandle m_rtaoCbvTables[kFrameSlots]{};

		rhi::ShaderLibraryHandle m_directShaderLib{};
		rhi::ShaderLibraryHandle m_rtaoShaderLib{};
		PipelineHandle m_directPipeline{};
		PipelineHandle m_restirPipeline{};
		rhi::ShaderLibraryHandle m_restirShaderLib{};
		PipelineHandle m_restirSpatialPipeline{};
		rhi::ShaderLibraryHandle m_restirSpatialShaderLib{};
		DirectLightingRenderer m_restir{};
		PipelineHandle m_rtaoPipeline{};

		rhi::Extent2D m_extent{};

		// Direct Diffuse targets (demodulated irradiance)
		// Feature 002 T033: the raw/history/resolved triples are owned by one registry so
		// clear-on-create and generation checks live in a single place. The handles below are cached
		// views of registry-owned textures; the registry destroys them.
		RTSignalRegistry m_signalRegistry{};
		RTSignalHandle m_directDiffuseSignal{};
		RTSignalHandle m_directSpecularSignal{};
		RTSignalHandle m_rtaoSignal{};

		rhi::TextureHandle m_directDiffuseRaw{};
		rhi::TextureViewHandle m_directDiffuseRawView{};
		rhi::TextureHandle m_directDiffuseHistory[2]{};
		rhi::TextureViewHandle m_directDiffuseHistoryView[2]{};
		rhi::TextureHandle m_directDiffuseResolved{};
		rhi::TextureViewHandle m_directDiffuseResolvedView{};

		// Direct Specular targets (GGX specular radiance)
		rhi::TextureHandle m_directSpecularRaw{};
		rhi::TextureViewHandle m_directSpecularRawView{};
		rhi::TextureHandle m_directSpecularHistory[2]{};
		rhi::TextureViewHandle m_directSpecularHistoryView[2]{};
		rhi::TextureHandle m_directSpecularResolved{};
		rhi::TextureViewHandle m_directSpecularResolvedView{};

		// RTAO targets (scalar visibility replicated in rgb)
		rhi::TextureHandle m_rtaoRaw{};
		rhi::TextureViewHandle m_rtaoRawView{};
		rhi::TextureHandle m_rtaoHistory[2]{};
		rhi::TextureViewHandle m_rtaoHistoryView[2]{};
		rhi::TextureHandle m_rtaoResolved{};
		rhi::TextureViewHandle m_rtaoResolvedView{};
	};

	class StochasticDirectLightPass final : public ComputePassNode
	{
	public:
		explicit StochasticDirectLightPass(StochasticDirectLightFeature& feature, const DirectLightingInputs& inputs)
			: m_feature(feature), m_inputs(inputs) {}
		[[nodiscard]] const char* getName() const override { return "StochasticDirectLightPass"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		StochasticDirectLightFeature& m_feature;
		const DirectLightingInputs& m_inputs;
	};

	class RTAOPass final : public ComputePassNode
	{
	public:
		explicit RTAOPass(StochasticDirectLightFeature& feature, const DirectLightingInputs& inputs)
			: m_feature(feature), m_inputs(inputs) {}
		[[nodiscard]] const char* getName() const override { return "RTAOPass"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		StochasticDirectLightFeature& m_feature;
		const DirectLightingInputs& m_inputs;
	};
} // namespace demo
