#pragma once

#include "../Pass.h"

namespace demo
{
	class GPUDrivenSkyPass : public RenderPassNode
	{
	public:
		struct Bindings
		{
			PipelineHandle skyPipeline{};
		};

		GPUDrivenSkyPass() = default;
		explicit GPUDrivenSkyPass(Bindings bindings);
		~GPUDrivenSkyPass() override = default;

		void setBindings(Bindings bindings) { m_bindings = bindings; }

		[[nodiscard]] const char* getName() const override { return "GPUDrivenSkyPass"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		Bindings m_bindings{};
	};
} // namespace demo
