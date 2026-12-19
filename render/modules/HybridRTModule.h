#pragma once
#include "../PersistentRenderTargets.h"

#include "../rt/RTPipeline.h"
#include "../rt/intro/IntroHybridPipeline.h"
#include "../rt/RTHybridTelemetry.h"
#include "../rt/RTSubstituteCounters.h"
#include "../rt/RayScheduler.h"
#include "../rt/StochasticDirectLightFeature.h"
#include "../PassExecutor.h"
#include "../RenderTypes.h"
#include "../passes/RTGITracePass.h"
#include "../passes/UnifiedPathTracePass.h"
#include <memory>
#include <vector>

namespace demo
{
	struct HybridRTModule
	{
		HybridRTTargets targets{};
		FeatureSchedule rtSchedule{};
		IntroFrameSchedule introSchedule{};
		uint32_t rtScheduleLoggedState{0xFFFFFFFFu};
		RTHybridTelemetry hybridTelemetry{};
		RTSubstituteCounters substituteCounters{};
		RayScheduler rayScheduler{};
		StochasticDirectLightFeature stochasticDirectLightFeature{};
		DirectLightingInputs directInputs{};
		rhi::ArgumentLayoutHandle rtgiSrvLayout{};
		rhi::ArgumentLayoutHandle rtgiUavLayout{};
		rhi::ArgumentLayoutHandle rtgiSamplerLayout{};
		rhi::ArgumentLayoutHandle rtgiCbvLayout{};
		rhi::ArgumentTableHandle rtgiSrvTables[3][2]{};
		rhi::ArgumentTableHandle rtgiUavTables[3][2]{};
		rhi::ArgumentTableHandle rtgiSamplerTables[3][2]{};
		rhi::ArgumentTableHandle rtgiCbvTables[3][2]{};
		PipelineHandle rtgiPipeline{};
		PipelineHandle rtReflectionPipeline{};
		PipelineHandle introIndirectPipeline{};
		std::unique_ptr<RTGITracePass> rtgiTracePass;
		std::unique_ptr<UnifiedPathTracePass> unifiedPathTracePass;
		std::unique_ptr<StochasticDirectLightPass> stochasticDirectLightPass;
		std::unique_ptr<RTAOPass> rtaoPass;

		void scheduleDirect(PassExecutor& graph) const
		{
			graph.addPass(*stochasticDirectLightPass);
			graph.addPass(*rtaoPass);
		}

		void scheduleTrace(PassExecutor& graph) const
		{
			graph.addPass(*rtgiTracePass);
		}

		void scheduleReference(PassExecutor& graph) const
		{
			graph.addPass(*unifiedPathTracePass);
		}

		void releasePasses()
		{
			rtaoPass.reset();
			stochasticDirectLightPass.reset();
			unifiedPathTracePass.reset();
			rtgiTracePass.reset();
		}
	};
}
