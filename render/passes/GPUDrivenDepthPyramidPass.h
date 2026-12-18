#pragma once

#include "../Pass.h"

namespace demo
{
	namespace rhi
	{
		class Device;
	}

	class HiZDepthPyramid;

	class GPUDrivenDepthPyramidPass : public ComputePassNode
	{
	private:
		const VisibilityFrameData* m_visibility{};
	public:
		void setFrameInputs(const VisibilityFrameData* visibility) noexcept
		{
			m_visibility = visibility;
		}

	public:
		// A301: the pass generates the pyramid and publishes it into the culling bind group
		// itself. Non-owning RHI device and pyramid handles are injected explicitly; the
		// culling table comes from the frame's visibility inputs and sceneDepthImage from
		// params->frameTargets.
		struct Bindings
		{
			rhi::Device* device{nullptr};
			HiZDepthPyramid* pyramid{nullptr};
		};

		GPUDrivenDepthPyramidPass() = default;
		explicit GPUDrivenDepthPyramidPass(Bindings bindings);
		void setBindings(Bindings bindings) { m_bindings = bindings; }

		[[nodiscard]] const char* getName() const override { return "GPUDrivenDepthPyramid"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		[[nodiscard]] bool shouldRecord(const PassContext& context) const override;
		void execute(const PassContext& context) const override;

	private:
		Bindings m_bindings{};
	};
} // namespace demo
