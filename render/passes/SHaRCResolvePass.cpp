#include "SHaRCResolvePass.h"

#include "../GPUDrivenRenderer.h"
#include "../rt/intro/SHaRCRenderer.h"

#include <array>

namespace demo
{
	SHaRCResolvePass::SHaRCResolvePass(GPUDrivenRenderer* renderer)
		: m_renderer(renderer)
	{
	}

	PassNode::HandleSlice<PassResourceDependency> SHaRCResolvePass::getDependencies() const
	{
		// The resolve touches cache buffers only; its ordering relative to the update (producer)
		// and the trace kernels (consumers) comes from pass registration order, and the stage
		// barriers are recorded explicitly by SHaRCRenderer around each dispatch.
		return {};
	}

	void SHaRCResolvePass::execute(const PassContext& context) const
	{
		if (m_renderer == nullptr || context.commandBuffer == nullptr
		    || !m_renderer->isSHaRCActive())
		{
			return;
		}
		SHaRCRenderer& sharc = m_renderer->getSHaRCRenderer();
		if (!sharc.isReady())
		{
			return;
		}
		sharc.recordResolve(m_renderer->getRenderDevice(), context, m_renderer->sharcPairViewRequested());
	}
} // namespace demo
