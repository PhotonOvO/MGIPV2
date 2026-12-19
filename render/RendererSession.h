#pragma once

#include "IRenderer.h"
#include "../common/logger.h"
#include <string_view>
#include "LegacyCapabilities.h"
#include "../rhi/RHIFactory.h"

namespace demo
{
	// Common window, scene and device lifetime. Each renderer supplies its graph at construction.
	class RendererSession : public IRenderer
	{
	protected:
		RendererSession(rhi::BackendType backend, RendererProgram program)
			: m_renderer(backend, program), m_support{.type = program.type, .backend = backend}
		{
		}

		virtual void applyOptions(DebugPassOptions&, const RendererSettings&) const {}
		virtual void applyFeatures(GPUDrivenRenderer&, const RendererSettings&) {}

	public:
		[[nodiscard]] const RendererSupport& support() const noexcept override { return m_support; }

		[[nodiscard]] bool initialize(void* window, rhi::Surface& surface, bool vSync, std::unique_ptr<ScreenOverlay> overlay = {}) override
		{
			if (m_support.initialized)
				return false;

			m_renderer.init(window, surface, vSync, std::move(overlay));
			m_surface = &surface;
			m_support = m_renderer.rendererSupport();
			return true;
		}

		[[nodiscard]] bool initializeHeadless(rhi::Extent2D size, rhi::TextureFormat format) override
		{
			if (m_support.initialized || !size.width || !size.height || format == rhi::TextureFormat::undefined)
				return false;
			m_renderer.initHeadless(size, format);
			m_support = m_renderer.rendererSupport();
			return true;
		}

		void shutdown() override
		{
			if (m_support.initialized)
			{
#if !defined(__ANDROID__)
				m_scenePicking.drainForShutdown();
#endif
				if (m_surface) m_renderer.shutdown(*m_surface);
				else m_renderer.shutdownHeadless();
				m_surface = nullptr;
				m_support = {.type = m_support.type, .backend = m_support.backend};
				m_settings.reset();
				m_lastFallback = {};
			}
		}

		void resize(rhi::Extent2D size) override
		{
			if (m_support.initialized)
			{
#if !defined(__ANDROID__)
				m_scenePicking.invalidateForViewChange();
#endif
				m_renderer.resize(size);
				m_support = m_renderer.rendererSupport();
			}
		}

		void record(const RenderInput& input, RenderOutput& output) override
		{
			output = {};
			if (!m_support.initialized || !input.params) return;
			if (input.settings)
			{
				if (const char* error = validateSettings(*input.settings, m_support))
				{
					output.diagnostic = error;
					return;
				}
				applyFeatures(m_renderer, *input.settings);
				m_settings = *input.settings;
			}

			const auto& gi = m_renderer.getDDGIConfig();
			if ((gi.rtgiEnabled && (!m_support.rtgi || (gi.rtgiReflectionsEnabled && !m_support.reflections))) || (gi.rtaoEnabled && !m_support.rayTracedAO)
			    || (gi.hybridRTDirectLightingEnabled && !m_support.directLighting)
			    || (gi.flaxGIHardwareRayTracing && !m_renderer.usesHybridGraph()))
			{
				output.usedRasterFallback = true;
				output.diagnostic = "Requested ray effects unavailable on this renderer";
			}
			else if ((gi.rtgiEnabled || gi.hybridRTDirectLightingEnabled || gi.rtaoEnabled)
			         && !m_renderer.getASManager().isValid())
			{
				output.usedRasterFallback = true;
				output.diagnostic = "Ray effects are waiting for scene acceleration structures";
			}
			else if (m_support.type == RendererType::hmobile && !m_renderer.usesHybridGraph())
			{
				output.usedRasterFallback = true;
				output.diagnostic = m_support.diagnostic;
			}

			if (output.usedRasterFallback && m_lastFallback != output.diagnostic)
				LOGW("[Renderer] %s", output.diagnostic);
			m_lastFallback = output.diagnostic;

			if (!m_settings)
			{
				output.recorded = m_renderer.render(*input.params);
				return;
			}
			auto options = input.params->debugOptions;
			const auto& common = m_settings->common;
			if (common.renderScale) options.renderScale = *common.renderScale;
			if (common.taa) options.enableTAA = *common.taa;
			if (common.bloom) options.enableBloom = *common.bloom;
			applyOptions(options, *m_settings);
			output.recorded = m_renderer.render(*input.params, &options);
		}

	private:
		friend struct RendererCreateResult;
		GPUDrivenRenderer m_renderer;
		RendererSupport m_support;
		std::optional<RendererSettings> m_settings;
		std::string_view m_lastFallback{};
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
		legacy::SessionDebugResources m_debugResources{m_renderer};
		legacy::LegacyTelemetry m_telemetry{m_renderer};
		legacy::LegacySceneValidation m_sceneValidation{m_renderer};
#endif

		rhi::Surface* m_surface{nullptr}; // Borrowed until shutdown, null for headless.
	};
} // namespace demo
