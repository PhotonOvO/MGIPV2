#pragma once

// Counters, readback ring and debug-view registry (feature 001-hybrid-rt-gi, tasks T017/T018).
//
// Contract: contracts/rt-diagnostics.md. Entities: data-model.md DiagnosticsCounter, DebugView.
//
// The registry exists so the final lighting shader stops enumerating view ids, and the counters
// exist so "traced nothing" is observable: the defects this refactor targets were all silent.

#include "../../rhi/RHIHandles.h"

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace demo
{
	enum class RTDebugChannel : uint8_t
	{
		RGB = 0,
		R,
		G,
		B,
		A,
		Luminance,
	};

	enum class RTDebugTransform : uint8_t
	{
		None = 0,
		NormalizePi,   // E / PI, so a correct white furnace reads exactly 1.0 before tone mapping
		ScaleBy,       // value * scale (hit distance uses 1/30)
		Normalize,     // value / reference (history length / maxHistoryLength)
	};

	struct DebugView
	{
		uint32_t id{0u};                    // 0 reserved for "off"
		std::string_view name{};
		rhi::TextureViewHandle signal{};
		RTDebugChannel channel{RTDebugChannel::RGB};
		RTDebugTransform transform{RTDebugTransform::None};
		float scale{1.0f};
		bool requiresFurnace{false};
	};

	struct RTFeatureTelemetry
	{
		uint32_t recorded{0u};
		uint32_t earlyOut{0u};
		uint32_t tracedSurfaces{0u};
		uint32_t skippedSurfaces{0u};
	};

	struct RTCounters
	{
		RTFeatureTelemetry features[4]{};

		// Fraction of path termini that contributed exactly zero. This single number is what would
		// have caught the "hard arc" defect, which no transport control could move.
		float terminalZeroFraction{1.0f};

		uint32_t giVerticesTotal{0u};
		float giVerticesAverage{0.0f};

		uint64_t propagationQueries{0u};
		uint64_t propagationHits{0u};
		uint64_t propagationRejectTag{0u};
		uint64_t propagationRejectCell{0u};
		uint64_t propagationRejectNormal{0u};
		uint64_t propagationRejectAlias{0u};

		uint32_t reflectionActiveTiles{0u};
		uint32_t reflectionTotalTiles{0u};
		uint32_t reflectionTracedSurfaces{0u};
	};

	class RTDiagnostics final
	{
	public:
		// Frame N writes one slot, the CPU reads the other, so reading never stalls the device
		// (contract C-D-1).
		RTCounters& writeSlot(uint64_t frameIndex);
		[[nodiscard]] const RTCounters& readSlot(uint64_t frameIndex) const;

		void registerView(DebugView view);
		[[nodiscard]] const DebugView* findView(uint32_t id) const;
		[[nodiscard]] std::span<const DebugView> views() const;

		[[nodiscard]] float propagationHitRate() const;

	private:
		RTCounters m_slots[2]{};
		std::vector<DebugView> m_views{};
	};
} // namespace demo
