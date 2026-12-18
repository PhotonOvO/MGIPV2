#pragma once

#include "../Pass.h"
#include "../PassBindings.h"

#include <functional>
#include <span>
#include <utility>

namespace demo
{
	// Shared RTGI argument-table result returned by the frame owner's table
	// provider. Mirrors the SRV/UAV/sampler/CBV set the trace kernels bind.
	struct RTGITraceTables
	{
		rhi::ArgumentTableHandle srv{};
		rhi::ArgumentTableHandle uav{};
		rhi::ArgumentTableHandle sampler{};
		rhi::ArgumentTableHandle cbv{};
	};

	// Explicit inputs for one RTGI dispatch variant's argument-table update.
	// Populated by the trace pass from the frame view and the pass context; the
	// frame owner turns it into a bound table set.
	struct RTGITraceArgumentInputs
	{
		uint32_t frameIndex{0};
		uint32_t variantIndex{0};
		rhi::TextureViewHandle environmentView{};
		rhi::TextureViewHandle gbufferPackedView{};
		rhi::TextureViewHandle sceneDepthView{};
		rhi::BufferHandle instanceShadingBuffer{};
		rhi::TextureViewHandle gbuffer0View{};
		rhi::BufferHandle vertexArenaBuffer{};
		rhi::BufferHandle indexArenaBuffer{};
		rhi::BufferHandle pointLightBuffer{};
		rhi::BufferHandle spotLightBuffer{};
		rhi::TextureViewHandle prevHDRView{};
		rhi::AccelerationStructureHandle tlas{};
		rhi::TextureViewHandle prevDepthView{};
		rhi::BufferHandle materialBuffer{};
		rhi::BufferHandle activeReflectionTilesBuffer{};
		rhi::BufferHandle radianceCacheReadBuffer{};
		rhi::BufferHandle radianceCacheWriteBuffer{};
		rhi::BufferHandle sharcHashEntriesBuffer{};
		std::span<const rhi::TextureViewHandle> bindlessMaterialTextures{};
		rhi::TextureViewHandle outputView{};
		rhi::TextureViewHandle specularOutputView{};
		rhi::SamplerHandle linearSampler{};
		rhi::BufferHandle cbvBuffer{};
		uint64_t cbvOffset{0};
		uint64_t cbvSize{0};
	};

	// Pure ray-traced GI trace: dispatches the inline-RayQuery kernel against the
	// scene TLAS and writes the screen-space irradiance target consumed by the
	// deferred lighting pass. Split out of GPUDrivenLightPass (T1.1) so the trace
	// runs as its own compute pass before AO/SSR/lighting.
	class RTGITracePass final : public ComputePassNode
	{
	private:
		const FeatureSchedule* m_rtSchedule{};
		const IntroFrameSchedule* m_introSchedule{};
	public:
		void setFrameInputs(const FeatureSchedule* rtSchedule, const IntroFrameSchedule* introSchedule) noexcept
		{
			m_rtSchedule = rtSchedule;
			m_introSchedule = introSchedule;
		}

	public:
		struct Bindings
		{
			RTGITraceView view{};
			// Frame-owner callbacks for state the pass cannot own: the RTGI
			// argument tables and the lazily created furnace resources are
			// owner-side allocation/upload sequences.
			std::function<RTGITraceTables(const RTGITraceArgumentInputs&)> acquireArgumentTables{};
			std::function<void(rhi::CommandBuffer&, uint64_t)> maybeRecordFurnaceReadback{};
			std::function<uint32_t()> furnaceAlbedoOverride{};
			std::function<bool()> furnaceNormalMode{};
			std::function<bool()> furnaceHitMode{};
			std::function<rhi::TextureViewHandle()> furnaceEnvironmentView{};
			std::function<rhi::BufferHandle()> furnaceWhiteInstanceBuffer{};
		};

		RTGITracePass() = default;
		explicit RTGITracePass(Bindings bindings);
		void setBindings(Bindings bindings) { m_bindings = std::move(bindings); }
		void setView(RTGITraceView view) { m_bindings.view = view; }

		[[nodiscard]] const char* getName() const override { return "RTGITracePass"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		[[nodiscard]] bool shouldRecord(const PassContext& context) const override;
		void execute(const PassContext& context) const override;

	private:
		Bindings m_bindings{};
	};
} // namespace demo