#include "IntroHybridPipeline.h"

namespace demo
{
	uint32_t IntroFrameSchedule::passCount() const
	{
		uint32_t count = 0u;
		for (uint32_t i = 0u; i < static_cast<uint32_t>(IntroPass::Count); ++i)
		{
			if ((activePassMask & (1u << i)) != 0u)
			{
				++count;
			}
		}
		return count;
	}

	namespace
	{
		constexpr uint32_t bit(IntroPass pass)
		{
			return 1u << static_cast<uint32_t>(pass);
		}
	} // namespace

	IntroFrameSchedule introBuildSchedule(const IntroScheduleInputs& inputs)
	{
		IntroFrameSchedule schedule{};
		schedule.mode = inputs.mode;
		schedule.furnaceMode = inputs.furnaceMode;

		// Desktop-only (FR-014): a non-desktop target or a scene without a usable acceleration
		// structure falls back to Step 0 instead of running steps that would trace nothing.
		const bool canTrace = inputs.desktopTarget && inputs.rayTracingAvailable;
		if (!canTrace && inputs.mode == IntroMode::Realtime)
		{
			schedule.activeStep = kIntroFallbackStep;
			schedule.clampedToFallback = !inputs.desktopTarget;
			schedule.activePassMask = bit(IntroPass::PrepareLights) | bit(IntroPass::DeferredCombine);
			// Step 0 keeps every raster/probe substitute: nothing is replaced.
			schedule.suppressedSubstitutes = 0u;
			return schedule;
		}

		uint32_t mask = bit(IntroPass::PrepareLights) | bit(IntroPass::DeferredCombine);

		if (inputs.mode == IntroMode::Reference)
		{
			schedule.activeStep = kIntroCustomStep;
			mask |= bit(IntroPass::PrepareGuides) | bit(IntroPass::ReferencePathTrace);
			// A reference pass replaces direct shadows, reflections, occlusion and the probe fallback.
			schedule.suppressedSubstitutes =
				static_cast<uint32_t>(IntroSubstitute::CSMShadow)
				| static_cast<uint32_t>(IntroSubstitute::ShadowAtlas)
				| static_cast<uint32_t>(IntroSubstitute::SSR)
				| static_cast<uint32_t>(IntroSubstitute::GTAO)
				| static_cast<uint32_t>(IntroSubstitute::FlaxDDGI);
			schedule.activePassMask = mask;
			return schedule;
		}

		const IntroStepPreset& preset = introPreset(inputs.step);
		schedule.activeStep = preset.stepIndex;

		uint32_t suppressed = 0u;
		mask |= bit(IntroPass::PrepareGuides);

		if (preset.useRTAO)
		{
			mask |= bit(IntroPass::RTAO);
			suppressed |= static_cast<uint32_t>(IntroSubstitute::GTAO);
		}
		if (preset.useRTGI)
		{
			mask |= bit(IntroPass::RTGI);
			suppressed |= static_cast<uint32_t>(IntroSubstitute::FlaxDDGI);
			suppressed |= static_cast<uint32_t>(IntroSubstitute::GTAO);
		}
		if (preset.useRTReflections)
		{
			mask |= bit(IntroPass::RTReflections);
			suppressed |= static_cast<uint32_t>(IntroSubstitute::SSR);
		}
		if (preset.useSHaRC)
		{
			mask |= bit(IntroPass::SharcUpdate) | bit(IntroPass::SharcResolve);
		}
		if (preset.useUnifiedIndirect)
		{
			mask |= bit(IntroPass::UnifiedIndirect);
			// Step 6+ replaces both the separate GI and reflection passes with one unified pass.
			suppressed |= static_cast<uint32_t>(IntroSubstitute::SSR);
			suppressed |= static_cast<uint32_t>(IntroSubstitute::GTAO);
			suppressed |= static_cast<uint32_t>(IntroSubstitute::FlaxDDGI);
		}
		if (preset.directLighting != IntroDirectLightingMode::RasterUnshadowed || preset.useRTGI
		    || preset.directLighting != IntroDirectLightingMode::RasterUnshadowed)
		{
			mask |= bit(IntroPass::DirectLighting);
		}
		if (preset.directLighting != IntroDirectLightingMode::RasterUnshadowed)
		{
			// Ray-traced direct lighting replaces both raster shadow producers.
			suppressed |= static_cast<uint32_t>(IntroSubstitute::CSMShadow);
			suppressed |= static_cast<uint32_t>(IntroSubstitute::ShadowAtlas);
		}

		mask |= bit(IntroPass::SignalReconstruct);
		schedule.suppressedSubstitutes = suppressed;
		schedule.activePassMask = mask;
		return schedule;
	}

	const char* introPassName(IntroPass pass)
	{
		switch (pass)
		{
		case IntroPass::PrepareLights: return "prepare-lights";
		case IntroPass::PrepareGuides: return "prepare-guides";
		case IntroPass::SharcUpdate: return "sharc-update";
		case IntroPass::SharcResolve: return "sharc-resolve";
		case IntroPass::RTAO: return "rtao";
		case IntroPass::DirectLighting: return "direct-lighting";
		case IntroPass::RTGI: return "rtgi";
		case IntroPass::RTReflections: return "rt-reflections";
		case IntroPass::UnifiedIndirect: return "unified-indirect";
		case IntroPass::ReferencePathTrace: return "reference-pt";
		case IntroPass::SignalReconstruct: return "signal-reconstruct";
		case IntroPass::DeferredCombine: return "deferred-combine";
		case IntroPass::Count: break;
		}
		return "unknown";
	}
} // namespace demo
