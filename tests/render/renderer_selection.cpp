#include "render/RendererFactory.h"

#include <array>
#include <limits>

int main()
{
	using namespace demo;
	using Backend = rhi::BackendType;
	using Layout = rhi::IndexedIndirectLayout;
	static_assert(rendererFor(Backend::vulkan) == RendererType::mobile);
	static_assert(rendererFor(Backend::d3d12) == RendererType::frontier);
	static_assert(rendererFor(Backend::metal) == RendererType::hmobile);

	constexpr std::array backends{Backend::vulkan, Backend::d3d12, Backend::metal};
	for (auto backend : backends)
	{
		const auto type = rendererFor(backend);
		if (backendFor(type, Backend::vulkan) != backend) return 20;
		for (auto other : backends)
		{
			if (other == backend) continue;
			auto rejected = RendererFactory::create(type, other);
			if (rejected || rejected.surfaceFactory || rejected.sceneUpload || rejected.diagnostic.empty()) return 1;
		}
		rhi::CapabilityReport caps{};
		if (!validateRenderer(type, backend, caps)) return 2;
		caps.coreGraphics = caps.coreCompute = caps.coreBindless = true;
		caps.indirect = {backend == Backend::d3d12 ? Layout::drawIndexThenIndexed : Layout::indexed,
		                 true, backend == Backend::metal, 1024};
		if (validateRenderer(type, backend, caps)) return 3;
		caps.indirect.counted = false;
		if (!validateRenderer(type, backend, caps)) return 4;
		caps.indirect.counted = true;
		caps.indirect.layout = backend == Backend::d3d12 ? Layout::indexed : Layout::drawIndexThenIndexed;
		if (!validateRenderer(type, backend, caps)) return 5;

		auto selected = RendererFactory::create(RendererType::automatic, backend);
		if (bool(selected) != rhi::isBackendAvailable(backend)) return 6;
		if (!selected)
		{
			if (selected.diagnostic.empty()) return 7;
			continue;
		}
		if (!selected.surfaceFactory || !selected.sceneUpload || !selected.rendererUi) return 8;
		const auto& info = selected.renderer->support();
		if (info.type != type || info.initialized || info.backend != backend) return 9;
		RenderOutput output{.recorded = true};
		selected.renderer->record({}, output);
		if (output.recorded) return 10;
		auto legacy = RendererFactory::create(RendererType::legacyGpuDriven, backend);
		if (!legacy || legacy.renderer->support().type != RendererType::legacyGpuDriven) return 11;
	}

	RendererSupport support{.type = RendererType::hmobile, .backend = Backend::metal,
	                        .initialized = true, .apiRayQuery = true};
	IntroFrameSchedule reference{.mode = IntroMode::Reference};
	if (!unsupportedIntroPass(reference, support)) return 21;
	support.reference = true;
	if (unsupportedIntroPass(reference, support)) return 22;
	IntroFrameSchedule realtime{};
	realtime.activePassMask = 1u << static_cast<unsigned>(IntroPass::RTGI);
	if (!unsupportedIntroPass(realtime, support)) return 23;
	RendererSettings settings{};
	settings.pipeline = HMobileSettings{.rtgi = true};
	// API support alone does not establish runnable shader pipelines.
	if (!validateSettings(settings, support)) return 12;
	support.rtgi = true;
	if (unsupportedIntroPass(realtime, support)) return 24;
	if (validateSettings(settings, support)) return 13;
	settings.pipeline = HMobileSettings{.rtgi = false, .reflections = true};
	support.reflections = true;
	if (!validateSettings(settings, support)) return 14;
	settings.pipeline = MobileSettings{.ambientOcclusion = false};
	if (!validateSettings(settings, support)) return 15;
	support.type = RendererType::mobile;
	support.backend = Backend::vulkan;
	if (validateSettings(settings, support)) return 16;
	settings.common.renderScale = std::numeric_limits<float>::quiet_NaN();
	if (!validateSettings(settings, support)) return 17;
	settings.common.renderScale = 0.5f;
	settings.pipeline = FrontierSettings{.clusteredLighting = false};
	if (!validateSettings(settings, support)) return 18;
	support.type = RendererType::frontier;
	support.backend = Backend::d3d12;
	if (validateSettings(settings, support)) return 19;
	return 0;
}
