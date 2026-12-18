#pragma once

#include "../Pass.h"
#include "../PassBindings.h"

#include <functional>
#include <utility>

namespace demo
{
	class GPUDrivenForwardPass final : public RenderPassNode
	{
	private:
		const VisibilityFrameData* m_visibility{};
	public:
		void setFrameInputs(const VisibilityFrameData* visibility) noexcept
		{
			m_visibility = visibility;
		}

	public:
		struct Bindings
		{
			ForwardDrawView draw{};
			std::function<rhi::BufferHandle(uint32_t frameIndex, uint32_t requiredDrawCount)>
				ensurePersistentIndirectStream{};
			std::function<bool(rhi::CommandBuffer& commandBuffer,
			                   uint32_t frameIndex,
			                   rhi::BufferHandle targetIndirectBuffer,
			                   uint32_t categoryValue,
			                   uint32_t outputOffset,
			                   uint32_t outputCapacity)>
				dispatchVisibilityPatch{};
			std::function<void(bool patched, uint32_t transparentCapacity, uint32_t totalPersistentCapacity)>
				recordVisibilityPatch{};
		};

		GPUDrivenForwardPass() = default;
		explicit GPUDrivenForwardPass(Bindings bindings);
		void setBindings(Bindings bindings) { m_bindings = std::move(bindings); }
		void setDrawView(ForwardDrawView draw) { m_bindings.draw = draw; }

		[[nodiscard]] const char* getName() const override { return "GPUDrivenForwardPass"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		void execute(const PassContext& context) const override;

	private:
		Bindings m_bindings{};
	};
} // namespace demo
