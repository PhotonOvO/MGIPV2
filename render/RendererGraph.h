#pragma once

#include "RendererSettings.h"
#include "modules/GeometryModule.h"
#include "modules/SurfaceModule.h"
#include "modules/ShadowModule.h"
#include "modules/LightingModule.h"
#include "modules/ScreenSpaceModule.h"
#include "modules/HybridRTModule.h"
#include "modules/RadianceCacheModule.h"
#include "modules/ReconstructionModule.h"
#include "modules/PostProcessModule.h"
#include "modules/DebugDrawModule.h"

namespace demo
{
	// A reference image must never be silently replaced with a raster image.
	[[nodiscard]] inline const char* unsupportedIntroPass(const IntroFrameSchedule& schedule,
	                                                    const RendererSupport& support) noexcept
	{
		if (schedule.mode == IntroMode::Reference && !support.reference)
			return "Reference path tracing unavailable";
		if (schedule.runs(IntroPass::RTGI) && !support.rtgi) return "RTGI unavailable";
		if (schedule.runs(IntroPass::RTReflections) && !support.reflections) return "RT reflections unavailable";
		if (schedule.runs(IntroPass::DirectLighting) && !support.directLighting) return "RT direct lighting unavailable";
		if (schedule.runs(IntroPass::RTAO) && !support.rayTracedAO) return "RTAO unavailable";
		if (schedule.runs(IntroPass::UnifiedIndirect) && !support.unifiedIndirect) return "Unified indirect unavailable";
		return nullptr;
	}

	// Borrowed only while constructing the immutable pass order.
	struct RasterGraph
	{
		PassExecutor& graph;
		GeometryModule& geometry;
		SurfaceModule& surface;
		ShadowModule& shadow;
		LightingModule& lighting;
		ScreenSpaceModule& screen;
		RadianceCacheModule& gi;
		ReconstructionModule& reconstruction;
		PostProcessModule& post;
		DebugDrawModule& debug;
		PassNode* sort;
		PassNode* occurrence;

		void geometryAndShadows() const
		{
			surface.scheduleDepth(graph);
			geometry.scheduleCulling(graph);
			if (sort) graph.addPass(*sort);
			lighting.scheduleClusters(graph);
			gi.scheduleProbes(graph);
			shadow.schedule(graph);
			surface.scheduleGBuffer(graph);
			surface.scheduleVelocity(graph);
		}

		void shade() const
		{
			screen.schedule(graph);
			lighting.scheduleLighting(graph);
			surface.scheduleForward(graph);
		}

		void overlaysAndTemporal() const
		{
			if (occurrence) graph.addPass(*occurrence);
			debug.schedule(graph);
			reconstruction.scheduleTemporal(graph);
			post.scheduleBloom(graph);
		}

		void raster() const
		{
			geometryAndShadows();
			shade();
			overlaysAndTemporal();
			post.scheduleComposite(graph);
		}

		void hybrid(HybridRTModule& rays) const
		{
			geometryAndShadows();
			rays.scheduleDirect(graph);
			gi.scheduleCache(graph);
			rays.scheduleTrace(graph);
			reconstruction.scheduleDenoise(graph);
			shade();
			surface.scheduleHistoryCapture(graph);
			overlaysAndTemporal();
			rays.scheduleReference(graph);
			post.scheduleComposite(graph);
		}
	};

	struct RendererProgram
	{
		RendererType type{RendererType::legacyGpuDriven};
		void (*composeRaster)(const RasterGraph&){};
		void (*composeHybrid)(const RasterGraph&, HybridRTModule&){};
	};
}
