#pragma once

#include "../Pass.h"
#include "../PassBindings.h"

#include <cstdint>
#include <functional>
#include <utility>

namespace demo
{
	struct MeshRecord;

	class GPUDrivenDepthPrepass : public ComputePassNode
	{
	public:
		struct Bindings
		{
			DepthPrepassView view{};
			std::function<const MeshRecord*(uint32_t drawIndex)> tryGetTransactionMeshForDraw{};
			std::function<void(bool usedPreviousFrameIndirect,
			                   bool usedSortedBootstrap,
			                   uint32_t previousObjectCount,
			                   uint32_t opaqueMaxDrawCount,
			                   uint32_t alphaMaxDrawCount)>
				recordVisibilitySource{};
		};

		GPUDrivenDepthPrepass() = default;
		explicit GPUDrivenDepthPrepass(Bindings bindings);
		void setBindings(Bindings bindings) { m_bindings = std::move(bindings); }
		void setView(DepthPrepassView view) { m_bindings.view = view; }

		[[nodiscard]] const char* getName() const override { return "GPUDrivenDepthPrepass"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		Bindings m_bindings{};
	};
} // namespace demo
