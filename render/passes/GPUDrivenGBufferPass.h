#pragma once

#include "../Pass.h"
#include "../PassBindings.h"

#include <cstdint>
#include <functional>
#include <utility>

namespace demo
{
	struct MeshRecord;

	class GPUDrivenGBufferPass : public RenderPassNode
	{
	public:
		struct Bindings
		{
			GBufferPassView view{};
			std::function<const MeshRecord*(uint32_t drawIndex)> tryGetTransactionMeshForDraw{};
			std::function<void(uint32_t frameIndex, uint32_t objectCount)> publishRawCullingBootstrap{};
			std::function<void(bool usedRawCullingStream, uint32_t objectCount)> recordRawVisibilitySource{};
		};

		GPUDrivenGBufferPass() = default;
		explicit GPUDrivenGBufferPass(Bindings bindings);
		void setBindings(Bindings bindings) { m_bindings = std::move(bindings); }
		void setView(GBufferPassView view) { m_bindings.view = view; }

		[[nodiscard]] const char* getName() const override { return "GPUDrivenGBufferPass"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		Bindings m_bindings{};
	};
} // namespace demo
