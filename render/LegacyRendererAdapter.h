#pragma once

#include "IRenderer.h"
#include "LegacyCapabilities.h"
#include "../rhi/RHIFactory.h"

namespace demo
{
	// Temporary lifecycle bridge for the legacy renderer.
	class LegacyRendererAdapter final : public IRenderer
	{
	public:
		// GPUDrivenRenderer forwards this backend to RenderDevice. Device
		// creation and runtime capability checks happen in initialize().
		[[nodiscard]] static bool isBackendAvailable(rhi::BackendType backend)
		{
			return rhi::isBackendAvailable(backend);
		}

		explicit LegacyRendererAdapter(rhi::BackendType backend = rhi::defaultBackend())
			: m_renderer(backend)
		{
		}

		[[nodiscard]] bool initialize(void* window, rhi::Surface& surface, bool vSync) override
		{
			if (m_surface != nullptr)
				return false;

			m_renderer.init(window, surface, vSync);
			m_surface = &surface;
			return true;
		}

		void shutdown() override
		{
			if (m_surface != nullptr)
			{
#if !defined(__ANDROID__)
				m_scenePicking.drainForShutdown();
#endif
				m_renderer.shutdown(*m_surface);
				m_surface = nullptr;
			}
		}

		void resize(rhi::Extent2D size) override
		{
			if (m_surface != nullptr)
			{
#if !defined(__ANDROID__)
				m_scenePicking.invalidateForViewChange();
#endif
				m_renderer.resize(size);
			}
		}

		void record(const RenderInput& input, RenderOutput& output) override
		{
			output = {};
			if (m_surface != nullptr && input.params != nullptr)
				output.recorded = m_renderer.render(*input.params);
		}

	private:
		friend struct RendererCreateResult;
		GPUDrivenRenderer m_renderer;
		legacy::LegacySurfaceFactory m_surfaceFactory{m_renderer};
		legacy::LegacyRendererUi m_rendererUi{m_renderer};
#if !defined(__ANDROID__)
		legacy::LegacyScenePicking m_scenePicking{m_renderer};
#endif
		legacy::LegacySceneUpload m_sceneUpload{m_renderer
#if !defined(__ANDROID__)
			, m_scenePicking
#endif
		};
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		legacy::LegacySceneTransactions m_sceneTransactions{m_renderer
#if !defined(__ANDROID__)
			, m_scenePicking
#endif
		};
#endif
#if !defined(__ANDROID__)
		legacy::LegacyDisplayControl m_displayControl{m_renderer};
		legacy::LegacyGiDebug m_giDebug{m_renderer};
		legacy::LegacyReferenceControl m_referenceControl{m_renderer};
		legacy::LegacyShadowDebug m_shadowDebug{m_renderer};
		legacy::LegacyOutputCapture m_outputCapture{m_renderer};
		legacy::LegacyTelemetry m_telemetry{m_renderer};
		legacy::LegacySceneValidation m_sceneValidation{m_renderer};
#endif

		rhi::Surface* m_surface{nullptr}; // Borrowed through shutdown().
	};
} // namespace demo
