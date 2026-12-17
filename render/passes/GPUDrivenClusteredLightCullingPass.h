#pragma once

#include "../Pass.h"

namespace demo
{
	class GPUDrivenClusteredLightCullingPass : public ComputePassNode
	{
	public:
		struct Bindings
		{
			PipelineHandle pipeline{};
			rhi::ArgumentTableHandle coarseCullingArgumentTable{};
			rhi::BufferHandle clusterStatsBuffer{};
			rhi::BufferHandle clusterStatsReadbackBuffer{};
		};

		GPUDrivenClusteredLightCullingPass() = default;
		explicit GPUDrivenClusteredLightCullingPass(Bindings bindings);
		void setBindings(Bindings bindings) { m_bindings = bindings; }

		[[nodiscard]] const char* getName() const override { return "GPUDrivenClusteredLightCulling"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		Bindings m_bindings{};
	};
} // namespace demo
