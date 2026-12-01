#include "UnifiedPathTracePass.h"

#include "../GPUDrivenRenderer.h"

namespace demo
{
	UnifiedPathTracePass::UnifiedPathTracePass(GPUDrivenRenderer* renderer) : m_renderer(renderer) {}

	PassNode::HandleSlice<PassResourceDependency> UnifiedPathTracePass::getDependencies() const
	{
		// The reference tracer reads the G-buffer only as a fallback guide; it traces its own primary
		// rays. It must run after the acceleration structure exists and before the combine pass reads
		// the accumulator, which the executor derives from the declared write below.
		static const std::array<PassResourceDependency, 1> dependencies = {
			PassResourceDependency::texture(kPassSceneDepthHandle, ResourceAccess::read,
			                                rhi::ShaderStage::compute, rhi::ResourceState::ShaderRead),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	void UnifiedPathTracePass::execute(const PassContext& context) const
	{
		if (m_renderer == nullptr)
		{
			return;
		}
		m_renderer->recordIntroReference(context);
	}
} // namespace demo
