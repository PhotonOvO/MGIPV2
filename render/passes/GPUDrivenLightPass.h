#pragma once

#include "../Pass.h"

namespace demo
{
	class GPUDrivenLightPass : public RenderPassNode
	{
	public:
		struct Bindings
		{
			PipelineHandle lightPipeline{};
		};

		GPUDrivenLightPass() = default;
		explicit GPUDrivenLightPass(Bindings bindings);
		void setBindings(Bindings bindings) { m_bindings = bindings; }

		[[nodiscard]] const char* getName() const override { return "GPUDrivenLightPass"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		[[nodiscard]] bool shouldRecord(const PassContext& context) const override;
		void execute(const PassContext& context) const override;

	private:
		Bindings m_bindings{};
	};
} // namespace demo
