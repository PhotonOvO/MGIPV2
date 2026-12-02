#include "GPUDrivenSSRPass.h"
#include "../rt/RTPipeline.h"

#include "../ArgumentTables.h"
#include "../GPUDrivenRenderer.h"
#include "../../shaders/shader_io.h"

#include <algorithm>
#include <array>

namespace demo
{
	GPUDrivenSSRPass::GPUDrivenSSRPass(GPUDrivenRenderer* renderer)
		: m_renderer(renderer)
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
		if (m_renderer == nullptr || context.commandBuffer == nullptr || context.params == nullptr || context.
			transientAllocator == nullptr
			|| !context.cameraAllocValid)
		{
			return;
		}

		const rhi::BufferHandle cameraBuffer = context.transientAllocator->getBufferHandle();
		const uint32_t cameraOffset = context.cameraAlloc.offset;
		// Ray-traced reflection replaces SSR specular; the schedule says so, not the renderer (T022).
		if (context.rtSchedule != nullptr
			&& context.rtSchedule->suppresses(RTSubstitute::ScreenSpaceReflection))
		{
			m_renderer->noteSubstituteSuppressed(demo::RTSubstituteWork::screenSpaceReflection);
			return;
		}
		if (!context.params->debugOptions.enableSSR
			|| m_renderer->getSSRTracePipelineHandle().isNull()
			|| m_renderer->getSSRRawImageHandle().isNull() || cameraBuffer.isNull())
		{
			return;
		}
		m_renderer->noteSubstituteExecuted(demo::RTSubstituteWork::screenSpaceReflection);

		const PipelineHandle ssrPipeline = m_renderer->getSSRTracePipelineHandle();
		// Build this frame's SSR descriptor set (gbuffer/depth/history + ssrRaw + camera) as a
		// temporary bind group; it is recycled automatically at frame end.
		const rhi::ArgumentTableHandle ssrTable = m_renderer->acquireSSRTempArgumentTable(cameraBuffer, cameraOffset);
		if (ssrTable.isNull() || ssrPipeline.isNull())
		{
			return;
		}

		const rhi::Extent2D halfExtent = m_renderer->getPhase7HalfExtent();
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

		const PipelineHandle ssrDenoisePipeline = m_renderer->getSSRDenoisePipelineHandle();
		const rhi::ArgumentTableHandle ssrDenoiseTable = m_renderer->getSSRDenoiseArgumentTable(context.frameIndex);
		if (ssrDenoisePipeline.isNull() || ssrDenoiseTable.isNull()
			|| m_renderer->getSSRDenoisedImageHandle().isNull())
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
		const rhi::TextureHandle denoised = m_renderer->getSSRDenoisedImageHandle();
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
