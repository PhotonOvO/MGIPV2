#pragma once

#include "../Pass.h"
#include "../DrawStreamWriter.h"
#include <vector>
#include "../PassBindings.h"

#include <cstdint>
#include <functional>
#include <utility>

namespace demo
{
	struct MeshRecord;

	class GPUDrivenGBufferPass : public RenderPassNode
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
		[[nodiscard]] bool shouldRecord(const PassContext& context) const override;
		void execute(const PassContext& context) const override;

	private:
		// CPU scratch is reused between phases. Mesh records are borrowed only during replay.
		mutable DrawStreamWriter m_directStream;
		mutable std::vector<const MeshRecord*> m_directMeshes;
		Bindings m_bindings{};
	};
} // namespace demo
