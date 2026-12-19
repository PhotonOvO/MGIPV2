#pragma once

#include "IRenderer.h"
#include "LegacyRendererAdapter.h"
#include "FrontierRenderer.h"
#include "MobileRenderer.h"
#include "HMobileRenderer.h"
#include "../rhi/RHIFactory.h"

#include <cstdint>
#include <exception>
#include <memory>
#include <string>

namespace demo
{
	struct RendererCreateResult
	{
	private:
		friend class RendererFactory;

		// Immutable borrows are bound before ownership transfers. The result
		// stays in place so no moved-from result can retain dangling views.
		RendererCreateResult(std::unique_ptr<RendererSession> instance, std::string message)
			: diagnostic(std::move(message))
			, surfaceFactory(instance ? &instance->m_surfaceFactory : nullptr)
			, rendererUi(instance ? &instance->m_rendererUi : nullptr)
#if !defined(__ANDROID__)
			, scenePicking(instance ? &instance->m_scenePicking : nullptr)
#endif
			, sceneUpload(instance ? &instance->m_sceneUpload : nullptr)
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
			, sceneTransactions(instance ? &instance->m_sceneTransactions : nullptr)
#endif
#if !defined(__ANDROID__)
			, displayControl(instance ? &instance->m_displayControl : nullptr)
			, giDebug(instance ? &instance->m_giDebug : nullptr)
			, referenceControl(instance ? &instance->m_referenceControl : nullptr)
			, shadowDebug(instance ? &instance->m_shadowDebug : nullptr)
			, debugResources(instance ? &instance->m_debugResources : nullptr)
			, telemetry(instance ? &instance->m_telemetry : nullptr)
			, sceneValidation(instance ? &instance->m_sceneValidation : nullptr)
#endif
			, renderer(std::move(instance))
		{}

	public:
		std::string diagnostic;
		ISurfaceFactory* const surfaceFactory;
		IRendererUi* const rendererUi;
#if !defined(__ANDROID__)
		IScenePicking* const scenePicking;
#endif
		ISceneUpload* const sceneUpload;
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		ISceneTransactions* const sceneTransactions;
#endif
#if !defined(__ANDROID__)
		IDisplayControl* const displayControl;
		IGiDebug* const giDebug;
		IReferenceControl* const referenceControl;
		IShadowDebug* const shadowDebug;
		DebugResourceRegistry* const debugResources;
		ITelemetry* const telemetry;
		ISceneValidation* const sceneValidation;
#endif
		const std::unique_ptr<IRenderer> renderer;

		[[nodiscard]] explicit operator bool() const noexcept { return renderer != nullptr; }
	};

	class RendererFactory final
	{
	public:
		[[nodiscard]] static RendererCreateResult create(
			RendererType type = RendererType::automatic)
		{
			return create(type, backendFor(type, rhi::defaultBackend()));
		}

		[[nodiscard]] static RendererCreateResult create(RendererType type, rhi::BackendType backend)
		{
			const auto expected = rendererFor(backend);
			if (type == RendererType::automatic) type = expected;
			if (expected == RendererType::automatic || (type != expected && type != RendererType::legacyGpuDriven))
				return {nullptr, std::string(rendererName(type)) + " cannot use backend " + rhi::toString(backend)};
			if (!rhi::isBackendAvailable(backend))
				return {nullptr, std::string(rendererName(type)) + " backend unavailable in this build: " + rhi::toString(backend)};
			try
			{
				switch (type)
				{
				case RendererType::frontier: return {std::make_unique<FrontierRenderer>(), {}};
				case RendererType::mobile: return {std::make_unique<MobileRenderer>(), {}};
				case RendererType::hmobile: return {std::make_unique<HMobileRenderer>(), {}};
				case RendererType::legacyGpuDriven: return {std::make_unique<LegacyRendererAdapter>(backend), {}};
				default: return {nullptr, "Invalid renderer type"};
				}
			}
			catch (const std::exception& error)
			{
				return {nullptr, std::string(rendererName(type)) + " construction failed: " + error.what()};
			}
			catch (...)
			{
				return {nullptr, std::string(rendererName(type)) + " construction failed"};
			}
		}
	};
} // namespace demo
