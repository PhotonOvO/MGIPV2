#include "GPUDrivenAOPass.h"

#include "../ArgumentTables.h"
#include "../PassBindings.h"
#include "../RenderTypes.h"
#include "../rt/RTPipeline.h"
#include "../rt/RTSubstituteCounters.h"
#include "../../common/logger.h"
#include "../../shaders/shader_io.h"

#include <algorithm>
#include <array>
#include <span>

namespace demo
{
	GPUDrivenAOPass::GPUDrivenAOPass(Bindings bindings)
		: m_bindings(bindings)
	{
	}

	PassNode::HandleSlice<PassResourceDependency> GPUDrivenAOPass::getDependencies() const
	{
		static const std::array<PassResourceDependency, 2> dependencies = {
			PassResourceDependency::texture(kPassSceneDepthHandle, ResourceAccess::read, rhi::ShaderStage::compute,
			                                rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassGBuffer1Handle, ResourceAccess::read, rhi::ShaderStage::compute,
			                                rhi::ResourceState::ShaderRead),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	void GPUDrivenAOPass::execute(const PassContext& context) const
	{
		if (context.commandBuffer == nullptr || context.params == nullptr
			|| context.passBindings == nullptr)
		{
			return;
		}
		// A314: binding environment comes from the frame, not from renderer getters.
		const PassBindings& bindings = *context.passBindings;
		// [1] enableAO=false is a legitimate off-switch; silent return.
		if (!context.params->debugOptions.enableAO)
			return;
		// RTAO replaces the raster AO; the schedule says so, not the renderer (T022).
		if (context.rtSchedule != nullptr && context.rtSchedule->suppresses(RTSubstitute::GroundTruthAO))
		{
			if (m_bindings.substituteCounters != nullptr)
			{
				++m_bindings.substituteCounters->suppressed[static_cast<uint32_t>(RTSubstituteWork::groundTruthAO)];
			}
			return;
		}
		if (m_bindings.substituteCounters != nullptr)
		{
			++m_bindings.substituteCounters->executed[static_cast<uint32_t>(RTSubstituteWork::groundTruthAO)];
		}

		const PipelineHandle aoTracePipeline = m_bindings.tracePipeline;
		const PipelineHandle aoDenoisePipeline = m_bindings.denoisePipeline;
		if (aoTracePipeline.isNull() || aoDenoisePipeline.isNull())
		{
			static bool s_loggedPipeline = false;
			if (!s_loggedPipeline)
			{
				LOGW("GPUDrivenAOPass skipped: AO pipeline handle not ready (trace=%d denoise=%d)",
				     aoTracePipeline.isNull() ? 0 : 1, aoDenoisePipeline.isNull() ? 0 : 1);
				s_loggedPipeline = true;
			}
			return;
		}

		// [3] Argument table check (one-shot warning).
		const uint32_t frameIndex = context.frameIndex;
		const rhi::ArgumentTableHandle aoTable = m_bindings.traceArgumentTable;
		const rhi::ArgumentTableHandle aoDenoiseTable = m_bindings.denoiseArgumentTable;
		if (aoTable.isNull() || aoDenoiseTable.isNull())
		{
			static bool s_loggedArgTable = false;
			if (!s_loggedArgTable)
			{
				LOGW("GPUDrivenAOPass skipped: argument table null (frameIndex=%u trace=%d denoise=%d)",
				     frameIndex, aoTable.isNull() ? 0 : 1, aoDenoiseTable.isNull() ? 0 : 1);
				s_loggedArgTable = true;
			}
			return;
		}

		// [4] Image handle check (one-shot warning).
		const rhi::TextureHandle aoRawImage = m_bindings.rawImage;
		const rhi::TextureHandle aoDenoisedImage = getAODenoisedImageHandle();
		if (aoRawImage.isNull() || aoDenoisedImage.isNull())
		{
			static bool s_loggedImage = false;
			if (!s_loggedImage)
			{
				LOGW("GPUDrivenAOPass skipped: AO image null (raw=%d denoised=%d)",
				     aoRawImage.isNull() ? 0 : 1, aoDenoisedImage.isNull() ? 0 : 1);
				s_loggedImage = true;
			}
			return;
		}

		const rhi::Extent2D halfExtent = m_bindings.halfExtent;
		const rhi::Extent2D sceneExtent = bindings.sceneExtent;
		const shaderio::GPUDrivenAOPushConstants push{
			.params0 = glm::vec4(halfExtent.width, halfExtent.height, context.params->debugOptions.aoRadius,
			                     context.params->debugOptions.aoIntensity),
			.params1 = glm::vec4(1.0f / static_cast<float>(std::max(1u, sceneExtent.width)),
			                     1.0f / static_cast<float>(std::max(1u, sceneExtent.height)),
			                     64.0f,
			                     0.35f),
		};

		const uint32_t groupsX = (halfExtent.width + 7u) / 8u;
		const uint32_t groupsY = (halfExtent.height + 7u) / 8u;

		rhi::ComputeEncoder* trace = context.commandBuffer->beginComputePass();
		trace->setPipeline(aoTracePipeline);
		trace->setArgumentTable(0, aoTable);
		trace->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{&push, 1}));
		trace->dispatch(rhi::DispatchDesc{groupsX, groupsY, 1u});
		context.commandBuffer->endEncoding();

		// Same-pass barrier: AO trace dispatch writes the raw AO texture consumed by
		// the denoise dispatch below; no pass boundary exists for PassExecutor to model.
		context.commandBuffer->barrier(rhi::StageFlags::compute,
		                               rhi::StageFlags::compute | rhi::StageFlags::fragmentShader,
		                               rhi::HazardFlags::textureWrites);

		rhi::ComputeEncoder* denoise = context.commandBuffer->beginComputePass();
		denoise->setPipeline(aoDenoisePipeline);
		denoise->setArgumentTable(0, aoDenoiseTable);
		denoise->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{&push, 1}));
		denoise->dispatch(rhi::DispatchDesc{groupsX, groupsY, 1u});
		context.commandBuffer->endEncoding();
		// Local output barrier: AO denoise writes a renderer-private texture sampled by
		// later lighting; it has no PassResourceDependency handle in the graph yet.
		context.commandBuffer->barrier(rhi::StageFlags::compute,
		                               rhi::StageFlags::compute | rhi::StageFlags::fragmentShader,
		                               rhi::HazardFlags::textureWrites);

		// The denoise wrote through a storage descriptor, which leaves the image in General. The
		// lighting texture array binds it as a combinedImageSampler and requires
		// SHADER_READ_ONLY_OPTIMAL; stage barriers do not change layout, so declare it here.
		const rhi::TextureHandle denoised = getAODenoisedImageHandle();
		if (!denoised.isNull())
		{
			const rhi::TextureBarrier toRead{
				.texture = denoised,
				.before = rhi::ResourceState::General,
				.after = rhi::ResourceState::ShaderRead,
			};
			context.commandBuffer->resourceBarrier(std::span{&toRead, 1}, {});
		}
	}
} // namespace demo
