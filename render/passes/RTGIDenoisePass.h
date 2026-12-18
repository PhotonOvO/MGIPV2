#pragma once

#include "../Pass.h"
#include "../PassBindings.h"

#include <cstdint>
#include <utility>

namespace demo
{
	// Batch-6 RTGI denoise (T4.1/T4.2/T4.3): temporal accumulation + a-trous spatial
	// filter write the full-res *Resolved targets the lighting pass samples. Runs
	// after RTGITracePass for both the diffuse and reflection raw targets. Also
	// snapshots the current depth into prev-depth for the next frame's reprojection.
	class RTGIDenoisePass final : public ComputePassNode
	{
	private:
		const FeatureSchedule* m_rtSchedule{};
	public:
		void setFrameInputs(const FeatureSchedule* rtSchedule) noexcept
		{
			m_rtSchedule = rtSchedule;
		}

	public:
		struct Bindings
		{
			RTGIDenoiseView view{};
		};

		RTGIDenoisePass() = default;
		explicit RTGIDenoisePass(Bindings bindings);
		void setBindings(Bindings bindings) { m_bindings = std::move(bindings); }
		void setView(RTGIDenoiseView view) { m_bindings.view = view; }

		[[nodiscard]] const char* getName() const override { return "RTGIDenoisePass"; }
		[[nodiscard]] HandleSlice<PassResourceDependency> getDependencies() const override;
		[[nodiscard]] bool shouldRecord(const PassContext& context) const override;
		void execute(const PassContext& context) const override;

	private:
		Bindings m_bindings{};

	};
} // namespace demo
