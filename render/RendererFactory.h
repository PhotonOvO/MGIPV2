#pragma once

#include "IRenderer.h"
#include "LegacyRendererAdapter.h"
#include "../rhi/RHIFactory.h"

#include <cstdint>
#include <exception>
#include <memory>
#include <string>

namespace demo
{
	enum class RendererType : std::uint8_t
	{
		legacyGpuDriven,
	};

	struct RendererCreateResult
	{
	private:
		friend class RendererFactory;

		// Immutable borrows are bound before ownership transfers. The result
		// stays in place so no moved-from result can retain dangling views.
		RendererCreateResult(std::unique_ptr<LegacyRendererAdapter> instance, std::string message)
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
			, outputCapture(instance ? &instance->m_outputCapture : nullptr)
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
		IOutputCapture* const outputCapture;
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
			RendererType type, rhi::BackendType backend = rhi::defaultBackend())
		{
			if (type != RendererType::legacyGpuDriven)
				return {nullptr, "Unknown renderer type " + std::to_string(static_cast<unsigned>(type)) +
					" for backend " + rhi::toString(backend)};

			if (!LegacyRendererAdapter::isBackendAvailable(backend))
				return {nullptr, std::string("legacyGpuDriven backend ") + rhi::toString(backend) +
					" (" + std::to_string(static_cast<unsigned>(backend)) + ") is unavailable in this build"};

			try
			{
				return {std::make_unique<LegacyRendererAdapter>(backend), {}};
			}
			catch (const std::exception& error)
			{
				return {nullptr, std::string("Failed to construct legacyGpuDriven on ") +
					rhi::toString(backend) + ": " + error.what()};
			}
			catch (...)
			{
				return {nullptr, std::string("Unknown error constructing legacyGpuDriven on ") +
					rhi::toString(backend)};
			}
		}
	};
} // namespace demo
