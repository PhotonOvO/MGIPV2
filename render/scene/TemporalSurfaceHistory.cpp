#include "TemporalSurfaceHistory.h"

#include "../ArgumentTables.h"
#include "../EmbeddedShaderLibrary.h"
#include "../ShaderInterop.h"

#ifdef USE_SLANG
#include "_autogen/surface_history_capture.slang.h"
#endif

#include <array>
#include <span>

namespace demo
{
	void TemporalSurfaceHistory::init(rhi::Device& device, uint32_t frameCount)
	{
		shutdown();
		m_device = &device;

		const std::array<rhi::ArgumentBinding, 4> bindings{
			{
				rhi::ArgumentBinding{
					.binding = 0,
					.type = rhi::ArgumentType::sampledTexture,
					.visibility = rhi::ShaderStage::compute,
					.arrayCount = 1,
				},
				rhi::ArgumentBinding{
					.binding = 1,
					.type = rhi::ArgumentType::sampledTexture,
					.visibility = rhi::ShaderStage::compute,
					.arrayCount = 1,
				},
				rhi::ArgumentBinding{
					.binding = 2,
					.type = rhi::ArgumentType::storageTexture,
					.visibility = rhi::ShaderStage::compute,
					.arrayCount = 1,
				},
				rhi::ArgumentBinding{
					.binding = 3,
					.type = rhi::ArgumentType::storageTexture,
					.visibility = rhi::ShaderStage::compute,
					.arrayCount = 1,
				},
			}
		};
		m_captureLayout = m_device->createArgumentLayout(rhi::ArgumentLayoutDesc{
			.bindings = bindings,
			.debugName = "surface-history-capture",
		});

		const uint32_t count = frameCount > 0u ? frameCount : 1u;
		m_captureTables.resize(count);
		for (uint32_t i = 0; i < count; ++i)
		{
			m_captureTables[i] = m_device->createArgumentTable(rhi::ArgumentTableCreateDesc{
				.layout = m_captureLayout,
				.lifetime = rhi::ArgumentTableLifetime::persistent,
				.debugName = "surface-history-capture-table",
			});
		}

#ifdef USE_SLANG
		m_captureShaderLibrary = loadEmbeddedSpirvLibrary(
			*m_device, surface_history_capture_slang, "surface-history-capture");
		const std::array<rhi::ArgumentLayoutHandle, 1> layouts{{m_captureLayout}};
		const std::array<rhi::RootBindingDesc, 1> roots{
			{
				rhi::RootBindingDesc{
					.slot = kPrimaryRootConstantsSlot,
					.kind = rhi::RootBindingKind::constants,
					.visibility = rhi::ShaderStage::compute,
					.size = sizeof(shaderio::GPUDrivenAOPushConstants),
					.alignment = alignof(shaderio::GPUDrivenAOPushConstants),
				},
			}
		};
		const rhi::PipelineBindingSchemaStorage schema{layouts, roots};
		m_capturePipeline = m_device->createComputePipeline(rhi::ComputePipelineDesc{
			.shaderStage = {
				.stage = rhi::ShaderStage::compute,
				.library = m_captureShaderLibrary,
				.entryPoint = "kernelCaptureSurfaceHistory",
			},
			.bindingSchema = schema.view(),
			.threadgroupSize = {8, 8, 1},
			.specializationVariant = 0x6305u,
		});
#endif
	}

	void TemporalSurfaceHistory::destroyTargets()
	{
		if (m_device == nullptr)
		{
			return;
		}
		if (!m_prevDepthView.isNull())
		{
			m_device->destroyTextureView(m_prevDepthView);
			m_prevDepthView = {};
		}
		if (!m_prevDepthImage.isNull())
		{
			m_device->destroyTexture(m_prevDepthImage);
			m_prevDepthImage = {};
		}
		if (!m_prevNormalView.isNull())
		{
			m_device->destroyTextureView(m_prevNormalView);
			m_prevNormalView = {};
		}
		if (!m_prevNormalImage.isNull())
		{
			m_device->destroyTexture(m_prevNormalImage);
			m_prevNormalImage = {};
		}
		m_extent = {};
		m_valid = false;
	}

	void TemporalSurfaceHistory::shutdown()
	{
		destroyTargets();
		if (m_device != nullptr)
		{
			if (!m_capturePipeline.isNull())
			{
				m_device->destroyPipeline(m_capturePipeline);
				m_capturePipeline = {};
			}
			if (!m_captureShaderLibrary.isNull())
			{
				m_device->destroyShaderLibrary(m_captureShaderLibrary);
				m_captureShaderLibrary = {};
			}
			for (rhi::ArgumentTableHandle& table : m_captureTables)
			{
				if (!table.isNull())
				{
					m_device->destroyArgumentTable(table);
					table = {};
				}
			}
			if (!m_captureLayout.isNull())
			{
				m_device->destroyArgumentLayout(m_captureLayout);
				m_captureLayout = {};
			}
		}
		m_captureTables.clear();
		m_device = nullptr;
	}

	void TemporalSurfaceHistory::resize(
		rhi::Extent2D extent,
		const std::function<void(std::function<void(rhi::CommandBuffer&)>)>& executeUpload)
	{
		if (m_device == nullptr || extent.width == 0u || extent.height == 0u)
		{
			return;
		}
		if (m_extent.width == extent.width && m_extent.height == extent.height
			&& !m_prevDepthImage.isNull() && !m_prevNormalImage.isNull())
		{
			return;
		}

		destroyTargets();
		m_extent = extent;

		constexpr rhi::TextureUsageFlags kHistoryUsage =
			rhi::TextureUsageFlags::sampled
			| rhi::TextureUsageFlags::storage
			| rhi::TextureUsageFlags::transferDst;

		m_prevDepthImage = m_device->createTexture(rhi::TextureDesc{
			.dimension = rhi::TextureDimension::e2D,
			.format = rhi::TextureFormat::r32Sfloat,
			.usage = kHistoryUsage,
			.extent = {extent.width, extent.height, 1u},
			.mipLevels = 1u,
			.arrayLayers = 1u,
			.debugName = "TemporalSurfaceHistory.PrevDepth",
		});
		m_prevDepthView = m_device->createTextureView(rhi::TextureViewCreateDesc{
			.image = m_prevDepthImage,
			.format = rhi::TextureFormat::r32Sfloat,
			.viewType = rhi::ImageViewType::e2D,
			.aspect = rhi::TextureAspect::color,
			.levelCount = 1u,
			.layerCount = 1u,
			.debugName = "TemporalSurfaceHistory.PrevDepthView",
		});

		m_prevNormalImage = m_device->createTexture(rhi::TextureDesc{
			.dimension = rhi::TextureDimension::e2D,
			.format = rhi::TextureFormat::rg16Sfloat,
			.usage = kHistoryUsage,
			.extent = {extent.width, extent.height, 1u},
			.mipLevels = 1u,
			.arrayLayers = 1u,
			.debugName = "TemporalSurfaceHistory.PrevNormal",
		});
		m_prevNormalView = m_device->createTextureView(rhi::TextureViewCreateDesc{
			.image = m_prevNormalImage,
			.format = rhi::TextureFormat::rg16Sfloat,
			.viewType = rhi::ImageViewType::e2D,
			.aspect = rhi::TextureAspect::color,
			.levelCount = 1u,
			.layerCount = 1u,
			.debugName = "TemporalSurfaceHistory.PrevNormalView",
		});

		if (executeUpload)
		{
			executeUpload([&](rhi::CommandBuffer& cmd)
			{
				const rhi::TextureSubresourceRange range{
					.aspect = rhi::TextureAspect::color,
					.baseMipLevel = 0u,
					.levelCount = 1u,
					.baseArrayLayer = 0u,
					.layerCount = 1u,
				};
				const std::array<rhi::TextureBarrier, 2> toGeneral{
					rhi::TextureBarrier{
						.texture = m_prevDepthImage,
						.before = rhi::ResourceState::Undefined,
						.after = rhi::ResourceState::General,
						.range = range,
					},
					rhi::TextureBarrier{
						.texture = m_prevNormalImage,
						.before = rhi::ResourceState::Undefined,
						.after = rhi::ResourceState::General,
						.range = range,
					},
				};
				cmd.resourceBarrier(toGeneral, {});
				const rhi::ClearColorValue zero{0.0f, 0.0f, 0.0f, 0.0f};
				cmd.clearColorTexture(m_prevDepthImage, range, zero);
				cmd.clearColorTexture(m_prevNormalImage, range, zero);
				const std::array<rhi::TextureBarrier, 2> waw{
					rhi::TextureBarrier{
						.texture = m_prevDepthImage,
						.before = rhi::ResourceState::General,
						.after = rhi::ResourceState::General,
						.range = range,
					},
					rhi::TextureBarrier{
						.texture = m_prevNormalImage,
						.before = rhi::ResourceState::General,
						.after = rhi::ResourceState::General,
						.range = range,
					},
				};
				cmd.resourceBarrier(waw, {});
			});
		}
		m_valid = false;
	}

	void TemporalSurfaceHistory::updateDescriptors(uint32_t frameIndex,
	                                               rhi::TextureViewHandle currDepthView,
	                                               rhi::TextureViewHandle currGBuffer1View)
	{
		if (m_device == nullptr || frameIndex >= m_captureTables.size()
			|| m_captureTables[frameIndex].isNull()
			|| currDepthView.isNull() || currGBuffer1View.isNull()
			|| m_prevDepthView.isNull() || m_prevNormalView.isNull())
		{
			return;
		}
		const std::array<rhi::ArgumentWrite, 4> writes{
			{
				rhi::ArgumentWrite{
					.binding = 0,
					.type = rhi::ArgumentType::sampledTexture,
					.textureView = currDepthView,
				},
				rhi::ArgumentWrite{
					.binding = 1,
					.type = rhi::ArgumentType::sampledTexture,
					.textureView = currGBuffer1View,
				},
				rhi::ArgumentWrite{
					.binding = 2,
					.type = rhi::ArgumentType::storageTexture,
					.textureView = m_prevDepthView,
				},
				rhi::ArgumentWrite{
					.binding = 3,
					.type = rhi::ArgumentType::storageTexture,
					.textureView = m_prevNormalView,
				},
			}
		};
		m_device->updateArgumentTable(m_captureTables[frameIndex], writes);
	}

	void TemporalSurfaceHistory::encodeCapture(rhi::CommandBuffer& cmd,
	                                           uint32_t frameIndex,
	                                           rhi::Extent2D extent)
	{
		if (!isReady() || frameIndex >= m_captureTables.size()
			|| m_captureTables[frameIndex].isNull()
			|| extent.width == 0u || extent.height == 0u)
		{
			return;
		}
		const shaderio::GPUDrivenAOPushConstants push{
			.params0 = glm::vec4(static_cast<float>(extent.width), static_cast<float>(extent.height), 0.0f, 0.0f),
			.params1 = glm::vec4(0.0f),
		};
		rhi::ComputeEncoder* enc = cmd.beginComputePass();
		enc->setPipeline(m_capturePipeline);
		enc->setArgumentTable(0, m_captureTables[frameIndex]);
		enc->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{&push, 1}));
		enc->dispatch(rhi::DispatchDesc{(extent.width + 7u) / 8u, (extent.height + 7u) / 8u, 1u});
		cmd.endEncoding();
		cmd.barrier(rhi::StageFlags::compute,
		            rhi::StageFlags::compute | rhi::StageFlags::fragmentShader,
		            rhi::HazardFlags::textureWrites);
		m_valid = true;
	}
} // namespace demo
