#include "UnifiedPathTracePass.h"

#include "../GPUDrivenRenderer.h"

namespace demo
{
	UnifiedPathTracePass::UnifiedPathTracePass(GPUDrivenRenderer* renderer) : m_renderer(renderer) {}

	PassNode::HandleSlice<PassResourceDependency> UnifiedPathTracePass::getDependencies() const
	{
		// The reference tracer reads the G-buffer only as a fallback guide; it traces its own primary
		// rays. Declaring the G-buffer + velocity reads also keeps the optional PT Debug Quad atlas
		// layout-valid on Vulkan/D3D12/Metal whenever the PT Debug View window is open.
		static const std::array<PassResourceDependency, 4> dependencies = {
			PassResourceDependency::texture(kPassSceneDepthHandle, ResourceAccess::read,
			                                rhi::ShaderStage::compute, rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassGBuffer0Handle, ResourceAccess::read,
			                                rhi::ShaderStage::compute, rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassGBuffer1Handle, ResourceAccess::read,
			                                rhi::ShaderStage::compute, rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassVelocityHandle, ResourceAccess::read,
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
		m_renderer->recordPTDebugQuad(context);
	}
} // namespace demo
