#pragma once

// Signal ownership, generations and retirement (feature 001-hybrid-rt-gi, tasks T011-T014).
//
// Contract: specs/001-hybrid-rt-gi/contracts/rt-signal-contract.md
// Entities: data-model.md RTSignal, SignalPolicy.
//
// Replaces five per-feature target triples. The invariants it centralises are the ones that already
// caused defects: private rgba16Sfloat content is 0xFFFF (= NaN) so every target is cleared at
// creation (C-S-1); history must be invalidated as a unit (C-S-3); and a slot may only be recycled
// after its submission token signals, never on CPU frame index (retirement rule).

#include "../../rhi/RHIHandles.h"
#include "../../rhi/RHITypes.h"

#include <cstdint>
#include <string_view>
#include <span>
#include <vector>

namespace demo
{
	class RenderDevice;
	namespace rhi { class Device; }

	enum class RTSignalKind : uint8_t
	{
		DiffuseGI = 0,
		SpecularReflection = 1,
		DirectDiffuse = 2,
		DirectSpecular = 3,
		AmbientOcclusion = 4,
		Count = 5,
	};

	struct SignalPolicy
	{
		uint32_t denoiseIterations{1u};      // 0..5; 0 disables the spatial filter (raw gate)
		bool varianceGuided{true};           // spatial weights use the temporal variance
		float depthTolerance{0.08f};         // 0.02..0.15; >0.2 is a regression guard (C-S-5)
		float normalTolerance{0.85f};        // dot(N_center, N_neighbour)
		bool ghostSuppression{true};
		uint32_t maxHistoryLength{32u};
	};

	struct RTSignalHandle
	{
		uint32_t index{0xFFFFFFFFu};
		uint32_t generation{0u};

		[[nodiscard]] bool valid() const { return index != 0xFFFFFFFFu; }
	};

	struct RTSignal
	{
		RTSignalKind kind{RTSignalKind::DiffuseGI};
		std::string_view name{};
		rhi::TextureHandle raw{};
		rhi::TextureViewHandle rawView{};
		rhi::TextureHandle history[2]{};
		rhi::TextureViewHandle historyView[2]{};
		rhi::TextureHandle resolved{};
		rhi::TextureViewHandle resolvedView{};
		rhi::Extent2D extent{};
		float resolutionScale{1.0f};
		SignalPolicy policy{};
		uint32_t generation{1u};
		uint32_t validHistoryFrames{0u};
	};

	// Clears a freshly created target. Implemented by the renderer through its upload path and
	// injected into create(), so the invariant lives inside the registry instead of in every caller
	// (contract C-S-1: an uncleared private rgba16Sfloat target holds 0xFFFF = NaN and poisons the
	// history permanently).
	class RTSignalClearSink
	{
	public:
		virtual ~RTSignalClearSink() = default;
		virtual void clearSignalTarget(rhi::TextureHandle image, rhi::TextureViewHandle view,
		                               std::string_view debugName) = 0;
	};

	class RTSignalRegistry final
	{
	public:
		// Creates the raw/history[2]/resolved triple and clears every target through `sink`.
		RTSignalHandle create(rhi::Device& device, RTSignalClearSink& sink, RTSignalKind kind,
		                      std::string_view name, rhi::Extent2D renderExtent, float resolutionScale,
		                      SignalPolicy policy);

		// Destroys every target this registry created and drops the signals. The registry owns the
		// textures, so this is the only place they are released (feature 002, T033 wiring).
		void release(rhi::Device& device);

		// Bumps the generation and invalidates both history slots (C-S-3).
		void invalidate(RTSignalHandle handle);

		// Rejects a stale generation on the Debug path instead of resolving to a recycled slot (C-S-2).
		[[nodiscard]] const RTSignal* resolve(RTSignalHandle handle) const;
		[[nodiscard]] RTSignal* resolveMutable(RTSignalHandle handle);

		// Queue a history slot for recycling; it becomes reusable only once the token signals.
		void retireHistorySlot(RTSignalHandle handle, uint32_t slot, uint64_t submissionToken);
		void onSubmissionComplete(uint64_t completedToken);

		[[nodiscard]] uint32_t stalledHistorySlots() const { return m_stalledHistorySlots; }

	private:
		struct Retirement
		{
			uint32_t signalIndex{0u};
			uint32_t slot{0u};
			uint64_t token{0u};
		};

		std::vector<RTSignal> m_signals{};
		std::vector<Retirement> m_pending{};
		uint32_t m_stalledHistorySlots{0u};
	};
} // namespace demo
