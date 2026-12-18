#pragma once

#include "IRenderer.h"
#include "GPUDrivenRenderer.h"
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
				m_renderer.shutdown(*m_surface);
				m_surface = nullptr;
			}
		}

		void resize(rhi::Extent2D size) override
		{
			if (m_surface != nullptr)
				m_renderer.resize(size);
		}

		void record(const RenderInput& input, RenderOutput& output) override
		{
			output = {};
			if (m_surface != nullptr && input.params != nullptr)
				output.recorded = m_renderer.render(*input.params);
		}

	private:
		GPUDrivenRenderer m_renderer;
		rhi::Surface* m_surface{nullptr}; // Borrowed through shutdown().
	};
} // namespace demo
