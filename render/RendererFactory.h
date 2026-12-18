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
		std::unique_ptr<IRenderer> renderer;
		std::string diagnostic;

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
