#pragma once

// DDGI probe visualization debug pass (Wave D3-2).
//
// Instanced procedural UV-sphere draw (one instance per probe, no vertex or
// index buffer) onto the scene HDR color target with depth test on / depth
// write off, showing each probe's directional irradiance sampled from the
// octahedral irradiance atlas (LuxGI ProbeVisualization approach).
//
// Doubly gated so the default frame is untouched: DDGIConfig::enabled
// (master gate, default false) AND DebugPassOptions::ddgiDebugVisualize
// (ImGui "DDGI Probe Visualize" checkbox, default false).
//
// All resources go through rhi:: only — no native graphics types
// (DDGI hard constraint 1).

#include "../FlaxGIDebugModel.h"
#include "../Pass.h"
#include "../PassBindings.h"
#include "../../rhi/RHIDevice.h"

#include <array>
#include <functional>
#include <utility>
#include <vector>

namespace demo
{
	class DDGIDebugPass final : public RenderPassNode
	{
	private:
		const FeatureSchedule* m_rtSchedule{};
	public:
		void setFrameInputs(const FeatureSchedule* rtSchedule) noexcept
		{
			m_rtSchedule = rtSchedule;
		}

	public:
		struct Bindings
		{
			DDGIDebugDataView data{};
			std::function<FlaxGIOutputSelection()> getPublishedOutputSelection{};
		};

		// Debug sphere world-space radius (plan: unit sphere, scale 0.1).
		static constexpr float kProbeRadius = 0.1f;

		DDGIDebugPass() = default;
		explicit DDGIDebugPass(Bindings bindings);
		void setBindings(Bindings bindings) { m_bindings = std::move(bindings); }
		void setDataView(DDGIDebugDataView data) { m_bindings.data = data; }

		// Requires DDGIProbeVolume::init to have run; only called when
		// DDGIConfig::enabled is true.
		void initResources(rhi::Device& device, uint32_t frameCount);
		void shutdownResources();

		[[nodiscard]] const char* getName() const override { return "DDGIDebugPass"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		[[nodiscard]] bool shouldRecord(const PassContext& context) const override;
		void execute(const PassContext& context) const override;

	private:
		void writeUniforms(uint32_t frameIndex,
		                   uint32_t cascadeIndex,
		                   const PassContext& context) const;

		Bindings m_bindings{};
		rhi::Device* m_device{nullptr};
		uint32_t m_frameCount{0};

		// Sampled views over BOTH irradiance atlases (D4-1 ping-pong, approach
		// (2)): index = frame parity, view = that parity's WRITE atlas (the
		// one the probe update produced this frame; DDGIProbeVolume contract).
		std::array<rhi::TextureViewHandle, 2> m_irradianceViews{};
		rhi::TextureViewHandle m_probeDataView{};
		rhi::SamplerHandle m_sampler{};
		bool m_usesFlaxResources{false};
		uint32_t m_visualizedCascadeCount{0};
		std::vector<uint32_t> m_visualizedProbeCounts;

		rhi::ArgumentLayoutHandle m_layout{};
		rhi::PipelineHandle m_pipeline{};
		// Two tables per frame/cascade
		// (index = ((frameIndex * cascadeCount + cascadeIndex) * 2 + parity)).
		// Current DDGI has one cascade and uses temporal parity; FlaxGI uses its
		// published output parity. Both parity tables for a frame/cascade pair
		// share that pair's uniform buffer.
		std::vector<rhi::ArgumentTableHandle> m_tables;
		std::vector<rhi::BufferHandle> m_uniformBuffers;
	};
} // namespace demo
