#include "GPUDrivenSSRPass.h"

#include "../ArgumentTables.h"
#include "../PassBindings.h"
#include "../RenderTypes.h"
#include "../rt/RTPipeline.h"
#include "../rt/RTSubstituteCounters.h"
#include "../../shaders/shader_io.h"

#include <algorithm>
#include <array>
#include <span>
#include <utility>

namespace demo
{
	GPUDrivenSSRPass::GPUDrivenSSRPass(Bindings bindings)
		: m_bindings(std::move(bindings))
	{
	}

	PassNode::HandleSlice<PassResourceDependency> GPUDrivenSSRPass::getDependencies() const
	{
		// The four sampled inputs are bound as sampled-image descriptors (SHADER_READ_ONLY layout)
		// in acquireSSRTempArgumentTable; the dependency state must say ShaderRead explicitly,
		// otherwise PassExecutor defaults unspecified read states to General and the descriptor
		// layout no longer matches the actual image layout at dispatch time.  The depth pyramid
		// (Hi-Z march input) is storage-written and stays in GENERAL, so its state is left
		// unspecified on purpose -- the default General matches its readWrite descriptor intent.
		static const std::array<PassResourceDependency, 7> dependencies = {
			PassResourceDependency::texture(kPassSceneColorHistoryReadHandle, ResourceAccess::read,
			                                rhi::ShaderStage::compute, rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassGBuffer0Handle, ResourceAccess::read, rhi::ShaderStage::compute,
			                                rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassSceneDepthHandle, ResourceAccess::read, rhi::ShaderStage::compute,
			                                rhi::ResourceState::ShaderRead),
			PassResourceDependency::texture(kPassGBuffer1Handle, ResourceAccess::read, rhi::ShaderStage::compute,
			                                rhi::ResourceState::ShaderRead),
			// hiz-depth-pyramid is a storage image written by compute, so Vulkan requires it to
			// stay in GENERAL for both the write and the sampled read.
			PassResourceDependency::texture(kPassDepthPyramidHandle, ResourceAccess::read, rhi::ShaderStage::compute,
			                                rhi::ResourceState::General),
			// Both SSR outputs are storage-written by this pass (trace then denoise). Declaring them
			// is what lets the graph insert General -> ShaderRead before the lighting pass samples
			// them through its texture array.
			PassResourceDependency::texture(kPassSSRRawHandle, ResourceAccess::write, rhi::ShaderStage::compute,
			                                rhi::ResourceState::General),
			PassResourceDependency::texture(kPassSSRDenoisedHandle, ResourceAccess::write,
			                                rhi::ShaderStage::compute, rhi::ResourceState::General),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	void GPUDrivenSSRPass::execute(const PassContext& context) const
	{
		if (context.commandBuffer == nullptr || context.params == nullptr
			|| context.transientAllocator == nullptr || !context.cameraAllocValid)
		{
			return;
		}

		const rhi::BufferHandle cameraBuffer = context.transientAllocator->getBufferHandle();
		const uint32_t cameraOffset = context.cameraAlloc.offset;
		// Ray-traced reflection replaces SSR specular; the schedule says so, not the renderer (T022).
		if (context.rtSchedule != nullptr
			&& context.rtSchedule->suppresses(RTSubstitute::ScreenSpaceReflection))
		{
			if (m_bindings.effect.substituteCounters != nullptr)
			{
				++m_bindings.effect.substituteCounters->suppressed[
					static_cast<uint32_t>(RTSubstituteWork::screenSpaceReflection)];
			}
			return;
		}
		const PipelineHandle ssrPipeline = m_bindings.effect.tracePipeline;
		if (!context.params->debugOptions.enableSSR
			|| ssrPipeline.isNull()
			|| m_bindings.effect.rawImage.isNull() || cameraBuffer.isNull())
		{
			return;
		}
		if (m_bindings.effect.substituteCounters != nullptr)
		{
			++m_bindings.effect.substituteCounters->executed[
				static_cast<uint32_t>(RTSubstituteWork::screenSpaceReflection)];
		}

		// Build this frame's SSR descriptor set (gbuffer/depth/history + ssrRaw + camera) as a
		// temporary bind group; it is recycled automatically at frame end.
		const rhi::ArgumentTableHandle ssrTable = !m_bindings.effect.traceArgumentTable.isNull()
			                                          ? m_bindings.effect.traceArgumentTable
			                                          : (m_bindings.acquireTraceArgumentTable
				                                             ? m_bindings.acquireTraceArgumentTable(
					                                               cameraBuffer, cameraOffset)
				                                             : rhi::ArgumentTableHandle{});
		if (ssrTable.isNull() || ssrPipeline.isNull())
		{
			return;
		}

		const rhi::Extent2D halfExtent = m_bindings.effect.halfExtent;
		const shaderio::GPUDrivenSSRPushConstants push{
			.params0 = glm::vec4(halfExtent.width,
			                     halfExtent.height,
			                     static_cast<float>(std::max(1, context.params->debugOptions.ssrMaxSteps)),
			                     context.params->debugOptions.ssrThickness),
			.params1 = glm::vec4(0.05f, 80.0f, 1.0f, static_cast<float>(context.frameIndex % 64u)),
		};

		const uint32_t groupsX = (halfExtent.width + 7u) / 8u;
		const uint32_t groupsY = (halfExtent.height + 7u) / 8u;

		rhi::ComputeEncoder* enc = context.commandBuffer->beginComputePass();
		enc->setPipeline(ssrPipeline);
		enc->setArgumentTable(0, ssrTable);
		enc->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{&push, 1}));
		enc->dispatch(rhi::DispatchDesc{groupsX, groupsY, 1u});
		context.commandBuffer->endEncoding();

		// Same-pass barrier: the SSR trace dispatch writes the raw SSR texture consumed by
		// the denoise dispatch below (and by lighting when denoise is unavailable); no pass
		// boundary exists for PassExecutor to model.
		context.commandBuffer->barrier(rhi::StageFlags::compute,
		                               rhi::StageFlags::compute | rhi::StageFlags::fragmentShader,
		                               rhi::HazardFlags::textureWrites);

		const PipelineHandle ssrDenoisePipeline = m_bindings.effect.denoisePipeline;
		const rhi::ArgumentTableHandle ssrDenoiseTable = m_bindings.effect.denoiseArgumentTable;
		const rhi::TextureHandle denoised = getSSRDenoisedImageHandle();
		if (ssrDenoisePipeline.isNull() || ssrDenoiseTable.isNull() || denoised.isNull())
		{
			return;
		}

		rhi::ComputeEncoder* denoise = context.commandBuffer->beginComputePass();
		denoise->setPipeline(ssrDenoisePipeline);
		denoise->setArgumentTable(0, ssrDenoiseTable);
		denoise->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{&push, 1}));
		denoise->dispatch(rhi::DispatchDesc{groupsX, groupsY, 1u});
		context.commandBuffer->endEncoding();
		// Local output barrier: SSR denoise writes a renderer-private texture sampled by
		// later lighting.
		context.commandBuffer->barrier(rhi::StageFlags::compute,
		                               rhi::StageFlags::compute | rhi::StageFlags::fragmentShader,
		                               rhi::HazardFlags::textureWrites);

		// The denoise wrote through a storage descriptor, which leaves the image in General. The
		// lighting texture array binds it as a combinedImageSampler, and that descriptor requires
		// SHADER_READ_ONLY_OPTIMAL. Stage barriers do not change layout, so the transition has to be
		// declared here; without it validation rejects the lighting draw.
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
