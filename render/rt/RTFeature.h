#pragma once

// Ray-traced feature interface (feature 001-hybrid-rt-gi, tasks T008/T009).
//
// Contract: specs/001-hybrid-rt-gi/contracts/rt-feature-contract.md
// Entities: data-model.md RTFeature.
//
// The point of this interface is that a pass never asks the renderer whether some effect is active.
// RTPipeline resolves one immutable schedule per frame and the pass substrate records exactly what
// the schedule contains. The five predicates this replaces (isRTGIEnabled, isRTAOActive,
// isPureRTReflectionActive, isHybridRTDirectLightingActive, isRTGIFurnaceEnabled) must not be read
// from render/passes/ or from a feature again.

#include "../../rhi/RHIHandles.h"

namespace demo { struct RTContext; struct TransportLaw; struct RTSignalHandle; struct RTFeatureCounters; }
namespace demo::rhi { class CommandBuffer; }

#include <cstdint>
#include <span>
#include <string_view>

namespace demo
{
	enum class RTFeatureId : uint8_t
	{
		GlobalIllumination = 0,
		DirectLight = 1,
		AmbientOcclusion = 2,
		Reflection = 3,
		Count = 4,
	};

	enum class RTStage : uint8_t
	{
		Prepare = 1u << 0,
		Record = 1u << 1,
		Resolve = 1u << 2,
	};

	// Why a feature did not trace anything. "Ran but traced nothing" must stay distinguishable from
	// "did not run" (contract C-F-3), otherwise a silently skipped pass looks like a dark surface.
	enum class RTEarlyOut : uint8_t
	{
		None = 0,
		Disabled,
		Unsupported,
		NoTraceableSurfaces,
		MissingInput,
	};

	struct RTFeatureCounters
	{
		bool recorded{false};
		RTEarlyOut earlyOut{RTEarlyOut::Disabled};
		uint32_t tracedSurfaces{0u};
		uint32_t skippedSurfaces{0u};
		float gpuMilliseconds{0.0f};
	};

	struct RTFeatureDesc
	{
		RTFeatureId id{RTFeatureId::GlobalIllumination};
		std::string_view name{};
		uint32_t stages{0u};
	};

	class RTFeature
	{
	public:
		virtual ~RTFeature() = default;

		// Once per frame, before any recording. Must not touch a command buffer and must not
		// allocate GPU resources (contract C-F-1, C-F-4).
		virtual void prepare(const RTContext& context, const TransportLaw& law) = 0;

		// Exactly one active encoder at a time (principle II).
		virtual void record(const RTContext& context, rhi::CommandBuffer& commandBuffer) = 0;

		virtual std::span<const RTSignalHandle> outputs() const = 0;

		virtual RTFeatureCounters counters() const = 0;

		[[nodiscard]] virtual RTFeatureDesc describe() const = 0;
	};

	[[nodiscard]] const char* rtFeatureName(RTFeatureId id);
	[[nodiscard]] const char* rtEarlyOutName(RTEarlyOut reason);

	inline bool rtHasStage(const RTFeatureDesc& desc, RTStage stage)
	{
		return (desc.stages & static_cast<uint32_t>(stage)) != 0u;
	}
} // namespace demo
