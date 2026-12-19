#pragma once
#include "RendererSession.h"

namespace demo
{
	// Retained for explicit regression runs until the A512 platform gates pass.
	class LegacyRendererAdapter final : public RendererSession
	{
	public:
		[[nodiscard]] static bool isBackendAvailable(rhi::BackendType backend)
		{
			return rhi::isBackendAvailable(backend);
		}
		explicit LegacyRendererAdapter(rhi::BackendType backend = rhi::defaultBackend())
			: RendererSession(backend, {}) {}
	};
}
