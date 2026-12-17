#include "SHaRCResolvePass.h"

#include "../rt/intro/SHaRCRenderer.h"

namespace demo
{
	SHaRCResolvePass::SHaRCResolvePass(Bindings bindings)
		: m_bindings(bindings)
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
		if (context.commandBuffer == nullptr
		    || !m_bindings.active
		    || m_bindings.sharcRenderer == nullptr
		    || m_bindings.renderDevice == nullptr)
		{
			return;
		}
		if (!m_bindings.sharcRenderer->isReady())
		{
			return;
		}
		m_bindings.sharcRenderer->recordResolve(*m_bindings.renderDevice, context, m_bindings.pairViewRequested);
	}
} // namespace demo
