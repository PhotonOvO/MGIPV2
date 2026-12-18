#include "UnifiedPathTracePass.h"

#include <array>
#include <utility>

namespace demo
{
	UnifiedPathTracePass::UnifiedPathTracePass(Bindings bindings)
		: m_bindings(std::move(bindings))
	{
	}

	PassNode::HandleSlice<PassResourceDependency> UnifiedPathTracePass::getDependencies() const
	{
		// The reference tracer reads the G-buffer only as a fallback guide; it traces its own primary
		// rays. Declaring the G-buffer + velocity reads also keeps the optional PT Debug Quad atlas
		// layout-valid on Vulkan/D3D12/Metal whenever the PT Debug View window is open.
		static const std::array<PassResourceDependency, 4> dependencies = {
			PassResourceDependency::texture(kPassSceneDepthHandle, ResourceAccess::read,
			                                rhi::StageFlags::compute, rhi::HazardFlags::textureWrites, rhi::ResourceState::ShaderRead).required(),
			PassResourceDependency::texture(kPassGBuffer0Handle, ResourceAccess::read,
			                                rhi::StageFlags::compute, rhi::HazardFlags::textureWrites, rhi::ResourceState::ShaderRead).required(),
			PassResourceDependency::texture(kPassGBuffer1Handle, ResourceAccess::read,
			                                rhi::StageFlags::compute, rhi::HazardFlags::textureWrites, rhi::ResourceState::ShaderRead).required(),
			PassResourceDependency::texture(kPassVelocityHandle, ResourceAccess::read,
			                                rhi::StageFlags::compute, rhi::HazardFlags::textureWrites, rhi::ResourceState::ShaderRead).required(),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	void UnifiedPathTracePass::execute(const PassContext& context) const
	{
		if (m_bindings.recordReference)
		{
			m_bindings.recordReference(context);
		}
		if (m_bindings.recordDebugQuad)
		{
			m_bindings.recordDebugQuad(context);
		}
	}
} // namespace demo
