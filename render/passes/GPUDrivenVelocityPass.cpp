#include "GPUDrivenVelocityPass.h"

#include "../ArgumentTables.h"
#include "../PassBindings.h"
#include "../RenderTypes.h"
#include "../../common/logger.h"
#include "../../rhi/RHIDevice.h"
#include "../../shaders/shader_io.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <span>

namespace demo
{
	GPUDrivenVelocityPass::GPUDrivenVelocityPass(Bindings bindings)
		: m_bindings(bindings)
	{
	}

	PassNode::HandleSlice<PassResourceDependency> GPUDrivenVelocityPass::getDependencies() const
	{
		// Velocity binds the lighting opaque input table, which references all 3 GBuffer color attachments.
		static const std::array<PassResourceDependency, 5> dependencies = {
			PassResourceDependency::texture(kPassSceneDepthHandle, ResourceAccess::read, rhi::StageFlags::fragmentShader, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).required(),
			PassResourceDependency::texture(kPassGBuffer0Handle, ResourceAccess::read, rhi::StageFlags::fragmentShader, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).required(),
			PassResourceDependency::texture(kPassGBuffer1Handle, ResourceAccess::read, rhi::StageFlags::fragmentShader, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).required(),
			PassResourceDependency::texture(kPassGBuffer2Handle, ResourceAccess::read, rhi::StageFlags::fragmentShader, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ShaderRead).required(),
			PassResourceDependency::texture(kPassVelocityHandle, ResourceAccess::write, rhi::StageFlags::rasterColorOut, rhi::HazardFlags::textureWrites,
			                                rhi::ResourceState::ColorAttachment).required(),
		};
		return {dependencies.data(), static_cast<uint32_t>(dependencies.size())};
	}

	void GPUDrivenVelocityPass::maybeReadbackVelocity(const PassContext& context, rhi::TextureHandle velTex, rhi::Extent2D ext) const
	{
		const uint32_t target = context.params->debugOptions.velocityReadbackFrame;
		if(target == 0u || m_velDone || velTex.isNull() || ext.width == 0u || m_bindings.device == nullptr)
			return;
		if (context.passBindings == nullptr)
			return;
		const uint64_t counter = context.passBindings->temporalFrameCounter;
		rhi::Device& device = *m_bindings.device;
		const uint64_t texels = uint64_t(ext.width) * ext.height;
		if(m_velPendingFrame == 0u)
		{
			if(counter != target) return;
			if(m_velBuf.isNull())
				m_velBuf = device.createBuffer(rhi::BufferDesc{.size = texels * 4u,
					.usage = rhi::BufferUsageFlags::transferDst,
					.memoryUsage = rhi::MemoryUsage::gpuToCpu, .debugName = "VelocityReadback"});
			if(m_velBuf.isNull()) return;
			context.commandBuffer->barrier(rhi::StageFlags::fragmentShader, rhi::StageFlags::transfer,
				rhi::HazardFlags::textureWrites);
			rhi::ComputeEncoder* copy = context.commandBuffer->beginComputePass();
			rhi::BufferTextureCopyDesc d{};
			d.buffer = m_velBuf; d.texture = velTex; d.width = ext.width; d.height = ext.height;
			copy->copyTextureToBuffer(d);
			context.commandBuffer->endEncoding();
			m_velPendingFrame = counter;
			return;
		}
		if(counter < m_velPendingFrame + 2u) return;
		device.waitIdle();
		const auto* data = static_cast<const uint16_t*>(device.mapBuffer(m_velBuf));
		if(data == nullptr){ m_velDone = true; return; }
		const auto decodeHalf = [](uint16_t h) -> float {
			const uint32_t sign=(h>>15)&1u, exp=(h>>10)&0x1fu, mant=h&0x3ffu;
			float v;
			if(exp==0u) v=std::ldexp(float(mant),-24);
			else if(exp==31u) v=mant? NAN:INFINITY;
			else v=std::ldexp(float(mant+1024u),int(exp)-25);
			return sign? -v:v;
		};
		double sumAbs=0.0; float maxAbs=0.0f; uint64_t nonZero=0;
		for(uint64_t i=0;i<texels;++i)
		{
			const float vx=decodeHalf(data[i*2u]), vy=decodeHalf(data[i*2u+1u]);
			const float m=std::max(std::fabs(vx),std::fabs(vy));
			sumAbs+=m; if(m>maxAbs)maxAbs=m; if(m>1e-5f)++nonZero;
		}
		LOGI("[VELOCITY] frame %llu (%ux%u): meanAbs=%.6f maxAbs=%.6f nonZeroPct=%.3f (UV units; pixels=x%.0f)",
			static_cast<unsigned long long>(m_velPendingFrame), ext.width, ext.height,
			sumAbs/double(texels), maxAbs, 100.0*double(nonZero)/double(texels), double(ext.width));
		device.unmapBuffer(m_velBuf);
		m_velDone = true;
	}

	bool GPUDrivenVelocityPass::shouldRecord(const PassContext& context) const
	{
		if (!context.commandBuffer || !context.params || !context.params->frameTargets
			|| !context.cameraAllocValid || !context.passBindings) return false;
		const auto& target = context.params->frameTargets->temporal;
		return !target.velocityImage.isNull() && !target.velocityView.isNull()
			&& context.passBindings->sceneExtent.width && context.passBindings->sceneExtent.height;
	}

	void GPUDrivenVelocityPass::execute(const PassContext& context) const
	{
		static bool s_diag = false;
		if(!s_diag && context.params != nullptr && context.params->debugOptions.velocityReadbackFrame != 0u)
		{
			s_diag = true;
			const GPUDrivenFrameTargets* sv = context.params->frameTargets;
			LOGI("[VEL-DIAG] execute: pipeline=%d cmd=%d params=%d cameraAllocValid=%d frameTargets=%d velImageNull=%d velViewNull=%d",
				!m_bindings.velocityPipeline.isNull(), context.commandBuffer != nullptr,
				context.params != nullptr, context.cameraAllocValid, sv != nullptr,
				sv ? sv->temporal.velocityImage.isNull() : true, sv ? sv->temporal.velocityView.isNull() : true);
		}
		if (context.commandBuffer == nullptr || context.params == nullptr
			|| !context.cameraAllocValid || context.passBindings == nullptr)
		{
			return;
		}
		// A314: binding environment comes from the frame, not from renderer getters.
		const PassBindings& bindings = *context.passBindings;

		const GPUDrivenFrameTargets* frameTargets = context.params->frameTargets;
		if (frameTargets == nullptr || frameTargets->temporal.velocityImage.isNull() || frameTargets->temporal.velocityView.isNull())
		{
			return;
		}

		const rhi::Extent2D extent = bindings.sceneExtent;
		if (extent.width == 0u || extent.height == 0u)
		{
			return;
		}

		context.commandBuffer->beginEvent("GPUDrivenVelocity");
		const rhi::RenderTargetDesc colorTarget{
			.texture = {},
			.view = frameTargets->temporal.velocityView,
			.state = rhi::ResourceState::ColorAttachment,
			.loadOp = rhi::LoadOp::clear,
			.storeOp = rhi::StoreOp::store,
			.clearColor = {0.0f, 0.0f, 0.0f, 0.0f},
		};
		rhi::RenderEncoder* enc = context.commandBuffer->beginRenderPass(rhi::RenderPassDesc{
			.renderArea = {{0, 0}, extent},
			.colorTargets = std::span{&colorTarget, 1},
			.depthTarget = nullptr,
		});
		enc->setViewport(rhi::Viewport{
			0.0f, 0.0f, static_cast<float>(extent.width), static_cast<float>(extent.height), 0.0f, 1.0f
		});
		enc->setScissor(rhi::Rect2D{{0, 0}, extent});

		const PipelineHandle pipelineHandle = m_bindings.velocityPipeline;
		// The velocity target is written here and never sampled, so it comes from the table
		// whose attachment-era slots are read-only substitutes.
		const rhi::ArgumentTableHandle inputTable = bindings.lightingOpaqueInputArgumentTable;
		const rhi::ArgumentTableHandle sceneTable = bindings.lightingSceneArgumentTable;
		if (!pipelineHandle.isNull() && !inputTable.isNull() && !sceneTable.isNull())
		{
			enc->setPipeline(pipelineHandle);
			enc->setArgumentTable(rhi::ShaderStage::fragment, shaderio::LSetTextures, inputTable);
			// LSetScene carries 2 dynamic UBOs (camera + scene); offsets flush in this order.
			enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, {},
			                      context.cameraAlloc.offset, 0);
			enc->setDynamicBuffer(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, {}, 0, 0);
			enc->setArgumentTable(rhi::ShaderStage::allGraphics, kSceneDynamicBufferTableSlot, sceneTable);
			enc->draw(rhi::DrawDesc{.vertexCount = 3, .instanceCount = 1, .firstVertex = 0, .firstInstance = 0});
		}

		context.commandBuffer->endEncoding();
		context.produced();
		maybeReadbackVelocity(context, frameTargets->temporal.velocityImage, extent);
		context.commandBuffer->endEvent();
	}
} // namespace demo
