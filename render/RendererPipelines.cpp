#include "RendererPipelines.h"
#include "ArgumentTables.h"
#include "EmbeddedShaderLibrary.h"
#include "../common/Common.h"
#include "../common/ProfilerMarkers.h"
#include "../rhi/RHIPipeline.h"

#ifdef USE_SLANG
#include "_autogen/shader.comp.slang.h"
#include "_autogen/shader.debug.slang.h"
#include "_autogen/shader.depth_prepass.slang.h"
#include "_autogen/shader.forward.slang.h"
#include "_autogen/shader.gbuffer.slang.h"
#include "_autogen/shader.gpu_culling.slang.h"
#include "_autogen/shader.rast.slang.h"
#include "_autogen/shader.shadow.slang.h"
#include "_autogen/shader.shadow_culling.slang.h"
#else
#include "_autogen/shader.comp.glsl.h"
#include "_autogen/shader.frag.glsl.h"
#include "_autogen/shader.vert.glsl.h"
#endif

namespace demo
{
	static rhi::ShaderReflectionData buildRasterShaderReflection(uint32_t materialSlotCount)
	{
		rhi::ShaderReflectionData reflection{};
		reflection.name = "shader.rast";
		reflection.entryPoints = {
			rhi::ShaderEntryPoint{"vertexMain", rhi::ShaderStageFlagBits::vertex},
			rhi::ShaderEntryPoint{"fragmentMain", rhi::ShaderStageFlagBits::fragment},
		};
		reflection.resourceBindings = {
			rhi::ShaderResourceBinding{
				"textures", rhi::ShaderResourceType::sampler, rhi::DescriptorType::combinedImageSampler,
				rhi::ShaderStageFlagBits::fragment, static_cast<uint32_t>(shaderio::LSetTextures),
				static_cast<uint32_t>(shaderio::LBindTextures), materialSlotCount, 0
			},
			rhi::ShaderResourceBinding{
				"sceneInfo", rhi::ShaderResourceType::uniformBuffer, rhi::DescriptorType::uniformBufferDynamic,
				rhi::ShaderStageFlagBits::vertex | rhi::ShaderStageFlagBits::fragment,
				static_cast<uint32_t>(shaderio::LSetScene), static_cast<uint32_t>(shaderio::LBindSceneInfo), 1, 0
			},
		};
		reflection.pushConstantRanges = {
			rhi::PushConstantRange{rhi::ShaderStageFlagBits::fragment, 0, sizeof(shaderio::PushConstant)},
		};
		reflection.pushConstantSize = sizeof(shaderio::PushConstant);
		reflection.specializationConstants = {
			rhi::SpecializationConstant{
				0, 0, sizeof(uint32_t), rhi::SpecializationConstantType::boolean},
		};
		return reflection;
	}

	void buildSampleRasterPipelines(rhi::Device& device, const RasterPipelineInputs& inputs, PipelineResources& outPipelines)
	{
		VKDEMO_CPU_SCOPE("Renderer.Pipelines.SampleRaster");
#ifdef USE_SLANG
		const char* vertEntryName = "vertexMain";
		const char* fragEntryName = "fragmentMain";
		const uint32_t* vertSpirvCode = shader_rast_slang;
		const size_t vertSpirvSize = std::size(shader_rast_slang) * sizeof(uint32_t);
		const uint32_t* fragSpirvCode = shader_rast_slang;
		const size_t fragSpirvSize = std::size(shader_rast_slang) * sizeof(uint32_t);
#else
		const char* vertEntryName = "main";
		const char* fragEntryName = "main";
		const uint32_t* vertSpirvCode = shader_vert_glsl;
		const size_t vertSpirvSize = std::size(shader_vert_glsl) * sizeof(uint32_t);
		const uint32_t* fragSpirvCode = shader_frag_glsl;
		const size_t fragSpirvSize = std::size(shader_frag_glsl) * sizeof(uint32_t);
#endif

		const rhi::ShaderLibraryHandle vertLibrary = loadEmbeddedSpirvLibrary(
			device, vertSpirvCode, vertSpirvSize, "prebuilt-raster-vertex");
		const rhi::ShaderLibraryHandle fragLibrary =
			vertSpirvCode == fragSpirvCode && vertSpirvSize == fragSpirvSize
				? vertLibrary
				: loadEmbeddedSpirvLibrary(
					device, fragSpirvCode, fragSpirvSize, "prebuilt-raster-fragment");

		const auto materialLayout = inputs.material;
		const auto sceneLayout = inputs.scene;
        ASSERT(materialLayout.isValid() && sceneLayout.isValid(),
		       "Prebuilt graphics pipelines require argument tables");

		const rhi::ShaderReflectionData rasterReflection = buildRasterShaderReflection(inputs.materialSlotCount);
		const std::vector<rhi::RootBindingDesc> rootBindings =
			rhi::derivePipelineRootBindings(rasterReflection);
		const std::array<rhi::ArgumentLayoutHandle, 2> graphicsArgumentLayouts{
			{
				materialLayout,
				sceneLayout,
			}
		};
		outPipelines.rasterArgumentLayouts = graphicsArgumentLayouts;
		const rhi::PipelineBindingSchemaStorage graphicsBindingSchema{
			graphicsArgumentLayouts, rootBindings};

		const std::array<rhi::VertexBindingDesc, 1> vertexBindings{
			{
				rhi::VertexBindingDesc{
					.binding = 0,
					.stride = sizeof(shaderio::Vertex),
					.inputRate = rhi::VertexInputRate::perVertex,
				},
			}
		};
		const std::array<rhi::VertexAttributeDesc, 3> vertexAttributes{
			{
				rhi::VertexAttributeDesc{
					.location = shaderio::LVPosition,
					.binding = 0,
					.format = rhi::VertexFormat::r32g32b32Sfloat,
					.offset = static_cast<uint32_t>(offsetof(shaderio::Vertex, position)),
				},
				rhi::VertexAttributeDesc{
					.location = shaderio::LVColor,
					.binding = 0,
					.format = rhi::VertexFormat::r32g32b32Sfloat,
					.offset = static_cast<uint32_t>(offsetof(shaderio::Vertex, color)),
				},
				rhi::VertexAttributeDesc{
					.location = shaderio::LVTexCoord,
					.binding = 0,
					.format = rhi::VertexFormat::r32g32Sfloat,
					.offset = static_cast<uint32_t>(offsetof(shaderio::Vertex, texCoord)),
				},
			}
		};
		const rhi::VertexInputLayoutDesc vertexInput{
			.bindings = vertexBindings,
			.attributes = vertexAttributes,
		};

		const std::array<rhi::DynamicState, 2> dynamicStates{
			{
				rhi::DynamicState::viewport,
				rhi::DynamicState::scissor,
			}
		};
		const std::array<rhi::BlendAttachmentState, 1> blendStates{
			{
				rhi::BlendAttachmentState{
					.blendEnable = true,
					.srcColorBlendFactor = rhi::BlendFactor::srcAlpha,
					.dstColorBlendFactor = rhi::BlendFactor::oneMinusSrcAlpha,
					.colorBlendOp = rhi::BlendOp::add,
					.srcAlphaBlendFactor = rhi::BlendFactor::srcAlpha,
					.dstAlphaBlendFactor = rhi::BlendFactor::oneMinusSrcAlpha,
					.alphaBlendOp = rhi::BlendOp::add,
					.colorWriteMask = rhi::ColorComponentFlags::all,
				},
			}
		};

		std::array<rhi::ShaderEntry, 2> shaderStages{
			{
				rhi::ShaderEntry{
					.stage = rhi::ShaderStage::vertex,
					.library = vertLibrary,

					.entryPoint = vertEntryName,
				},
				rhi::ShaderEntry{
					.stage = rhi::ShaderStage::fragment,
					.library = fragLibrary,

					.entryPoint = fragEntryName,
					.specializationVariant = 1,
				},
			}
		};

		// Specialization constants for useTexture (constant_id = 0)
		// Textured variant: useTexture = true (uint32_t = 4 bytes; Specialization constant)
		uint32_t useTextureTrue = uint32_t{1};
		rhi::SpecializationConstant specConstantTrue(
			0, 0, sizeof(uint32_t), rhi::SpecializationConstantType::boolean);
		rhi::SpecializationData specDataTrue{std::as_bytes(std::span{&useTextureTrue, 1})};
		shaderStages[1].specializationData = specDataTrue;
		shaderStages[1].specializationConstants = std::span{&specConstantTrue, 1};

		const std::array<rhi::TextureFormat, 1> colorFormats{
			{
				(inputs.colorFormats[0]),
			}
		};

		rhi::GraphicsPipelineDesc graphicsDesc{
			.shaderStages = shaderStages,
			.vertexInput = vertexInput,
			.rasterState = rhi::RasterState{},
			.depthState = rhi::DepthState{true, true, rhi::CompareOp::greaterOrEqual},
			.blendStates = blendStates,
			.dynamicStates = dynamicStates,
			.renderingInfo =
			{
				.colorFormats = colorFormats,
				.depthFormat = (inputs.depth),
			},
			.bindingSchema = graphicsBindingSchema.view(),
		};
		graphicsDesc.rasterState.topology = rhi::PrimitiveTopology::triangleList;
		graphicsDesc.rasterState.cullMode = rhi::CullMode::none;
		graphicsDesc.rasterState.frontFace = rhi::FrontFace::counterClockwise;
		graphicsDesc.rasterState.sampleCount = rhi::SampleCount::count1;

		graphicsDesc.specializationVariant = 1;
		const PipelineHandle graphicsPipelineWithTexture = device.createGraphicsPipeline(graphicsDesc);
		outPipelines.prebuiltPipelines.graphicsTextured = graphicsPipelineWithTexture;

		graphicsDesc.specializationVariant = 0;
		shaderStages[1].specializationVariant = 0;
		// Non-textured variant: useTexture = false (uint32_t = 4 bytes; Specialization constant)
		uint32_t useTextureFalse = uint32_t{0};
		rhi::SpecializationConstant specConstantFalse(
			0, 0, sizeof(uint32_t), rhi::SpecializationConstantType::boolean);
		rhi::SpecializationData specDataFalse{std::as_bytes(std::span{&useTextureFalse, 1})};
		shaderStages[1].specializationData = specDataFalse;
		shaderStages[1].specializationConstants = std::span{&specConstantFalse, 1};
		const PipelineHandle graphicsPipelineWithoutTexture = device.createGraphicsPipeline(graphicsDesc);
		outPipelines.prebuiltPipelines.graphicsNonTextured = graphicsPipelineWithoutTexture;
	}

	void setRasterLayouts(const RasterPipelineInputs& inputs, PipelineResources& outPipelines)
	{
		outPipelines.gbufferArgumentLayouts = {inputs.material, inputs.geometryCamera, inputs.draw};
		outPipelines.mdiArgumentLayouts = {inputs.material, inputs.geometryCamera, inputs.mdiDraw};
		outPipelines.csmShadowMdiArgumentLayouts = outPipelines.mdiArgumentLayouts;
		outPipelines.debugArgumentLayouts = {inputs.material, inputs.geometryCamera};
		outPipelines.fullscreenArgumentLayouts = {inputs.material, inputs.camera};
	}

	static std::span<const rhi::RootBindingDesc> mdiRootBindings(rhi::BackendType backend)
	{
		static const std::array<rhi::RootBindingDesc, 1> d3d12MdiDrawIndexRootBinding{
			{
				rhi::RootBindingDesc{
					.slot = 0,
					.kind = rhi::RootBindingKind::constants,
					.visibility = rhi::ShaderStage::vertex,
					.size = sizeof(shaderio::MdiDrawIndexPushConstants),
					.alignment = alignof(shaderio::MdiDrawIndexPushConstants),
					.debugName = "d3d12-mdi-draw-index",
				},
			}
		};
		return
			backend == rhi::BackendType::d3d12
				? std::span<const rhi::RootBindingDesc>{d3d12MdiDrawIndexRootBinding}
				: std::span<const rhi::RootBindingDesc>{};
	}

	void buildDepthPipelines(rhi::Device& device, const RasterPipelineInputs& inputs, PipelineResources& outPipelines)
	{
		const auto mdiDrawIndexRootBindings = mdiRootBindings(inputs.backend);
		const uint32_t* depthPrepassSpirvCode = shader_depth_prepass_slang;
		const size_t depthPrepassSpirvSize = std::size(shader_depth_prepass_slang) * sizeof(uint32_t);
		const rhi::ShaderLibraryHandle depthPrepassLibrary = loadEmbeddedSpirvLibrary(
			device, depthPrepassSpirvCode, depthPrepassSpirvSize, "depth-prepass");

		const std::array<rhi::VertexBindingDesc, 1> depthBindings{
			{
				{.binding = 0, .stride = 48, .inputRate = rhi::VertexInputRate::perVertex}
			}
		};
		const std::array<rhi::VertexAttributeDesc, 4> depthAttributes{
			{
				{
					.location = shaderio::LVGltfPosition, .binding = 0,
					.format = rhi::VertexFormat::r32g32b32Sfloat, .offset = 0
				},
				{
					.location = shaderio::LVGltfNormal, .binding = 0, .format = rhi::VertexFormat::r32g32b32Sfloat,
					.offset = 12
				},
				{
					.location = shaderio::LVGltfTexCoord, .binding = 0, .format = rhi::VertexFormat::r32g32Sfloat,
					.offset = 24
				},
				{
					.location = shaderio::LVGltfTangent, .binding = 0,
					.format = rhi::VertexFormat::r32g32b32a32Sfloat, .offset = 32
				},
			}
		};
		const rhi::VertexInputLayoutDesc depthVertexInput{
			.bindings = depthBindings,
			.attributes = depthAttributes,
		};

		const std::array<rhi::DynamicState, 2> depthDynamicStates{
			{
				rhi::DynamicState::viewport,
				rhi::DynamicState::scissor,
			}
		};
		const std::array<rhi::ShaderEntry, 2> depthStages{
			{
				{
					.stage = rhi::ShaderStage::vertex, .library = depthPrepassLibrary,
					 .entryPoint = "vertexMain"
				},
				{
					.stage = rhi::ShaderStage::fragment, .library = depthPrepassLibrary,
					 .entryPoint = "fragmentMain"
				},
			}
		};
		const std::array<rhi::ShaderEntry, 2> depthMdiStages{
			{
				{
					.stage = rhi::ShaderStage::vertex, .library = depthPrepassLibrary,
					 .entryPoint = "vertexMdiMain"
				},
				{
					.stage = rhi::ShaderStage::fragment, .library = depthPrepassLibrary,
					 .entryPoint = "fragmentMdiMain"
				},
			}
		};

		const rhi::PipelineBindingSchemaStorage depthBindingSchema{outPipelines.gbufferArgumentLayouts};
		rhi::GraphicsPipelineDesc depthDesc{
			.shaderStages = depthStages,
			.vertexInput = depthVertexInput,
			.rasterState = rhi::RasterState{},
			.depthState = rhi::DepthState{true, true, rhi::CompareOp::greater},
			.blendStates = {},
			.dynamicStates = depthDynamicStates,
			.renderingInfo =
			{
				.colorFormats = {},
				.depthFormat = (inputs.depth),
			},
			.bindingSchema = depthBindingSchema.view(),
		};
		depthDesc.rasterState.topology = rhi::PrimitiveTopology::triangleList;
		depthDesc.rasterState.cullMode = rhi::CullMode::back;
		depthDesc.rasterState.frontFace = rhi::FrontFace::counterClockwise;
		depthDesc.rasterState.sampleCount = rhi::SampleCount::count1;

		rhi::SpecializationConstant specConstantAlphaTest(
			0, 0, sizeof(uint32_t), rhi::SpecializationConstantType::boolean);
		std::array<rhi::ShaderEntry, 2> depthShaderStages = depthStages;
		depthDesc.shaderStages = depthShaderStages;

		uint32_t alphaTestFalse = uint32_t{0};
		rhi::SpecializationData specDataFalse{std::as_bytes(std::span{&alphaTestFalse, 1})};
		depthShaderStages[1].specializationData = specDataFalse;
		depthShaderStages[1].specializationConstants = std::span{&specConstantAlphaTest, 1};

		depthDesc.specializationVariant = 10;
		outPipelines.depthPrepassOpaque = device.createGraphicsPipeline(depthDesc);

		uint32_t alphaTestTrue = uint32_t{1};
		rhi::SpecializationData specDataTrue{std::as_bytes(std::span{&alphaTestTrue, 1})};
		depthShaderStages[1].specializationData = specDataTrue;
		depthDesc.specializationVariant = 11;
		outPipelines.depthPrepassAlphaTest = device.createGraphicsPipeline(depthDesc);

		if (!outPipelines.mdiArgumentLayouts[0].isNull())
		{
			const rhi::PipelineBindingSchemaStorage depthMdiBindingSchema{
				outPipelines.mdiArgumentLayouts, mdiDrawIndexRootBindings};
			rhi::GraphicsPipelineDesc depthMdiDesc = depthDesc;
			std::array<rhi::ShaderEntry, 2> depthMdiShaderStages = depthMdiStages;
			depthMdiDesc.shaderStages = depthMdiShaderStages;
			depthMdiDesc.bindingSchema = depthMdiBindingSchema.view();
			depthMdiDesc.supportsGpuGeneratedCommands = true;

			depthMdiShaderStages[1].specializationData = specDataFalse;
			depthMdiShaderStages[1].specializationConstants = std::span{&specConstantAlphaTest, 1};
			depthMdiDesc.specializationVariant = 13;
			outPipelines.depthPrepassOpaqueMDI = device.createGraphicsPipeline(depthMdiDesc);

			depthMdiShaderStages[1].specializationData = specDataTrue;
			depthMdiDesc.specializationVariant = 14;
			outPipelines.depthPrepassAlphaTestMDI = device.createGraphicsPipeline(depthMdiDesc);
		}
	}

	void buildGBufferPipelines(rhi::Device& device, const RasterPipelineInputs& inputs, PipelineResources& outPipelines)
	{
		constexpr uint32_t kGBufferColorTargetCount = 3u;
		const auto mdiDrawIndexRootBindings = mdiRootBindings(inputs.backend);
		const uint32_t* gbufferSpirvCode = shader_gbuffer_slang;
		const size_t gbufferSpirvSize = std::size(shader_gbuffer_slang) * sizeof(uint32_t);
		const rhi::ShaderLibraryHandle gbufferLibrary = loadEmbeddedSpirvLibrary(
			device, gbufferSpirvCode, gbufferSpirvSize, "gbuffer");

		// GBuffer vertex input: Position(12) + Normal(12) + TexCoord(8) + Tangent(16) = 48 bytes
		const std::array<rhi::VertexBindingDesc, 1> gbufferBindings{
			{
				{.binding = 0, .stride = 48, .inputRate = rhi::VertexInputRate::perVertex}
			}
		};

		const std::array<rhi::VertexAttributeDesc, 4> gbufferAttributes{
			{
				{
					.location = shaderio::LVGltfPosition, .binding = 0,
					.format = rhi::VertexFormat::r32g32b32Sfloat, .offset = 0
				}, // Position
				{
					.location = shaderio::LVGltfNormal, .binding = 0, .format = rhi::VertexFormat::r32g32b32Sfloat,
					.offset = 12
				}, // Normal
				{
					.location = shaderio::LVGltfTexCoord, .binding = 0, .format = rhi::VertexFormat::r32g32Sfloat,
					.offset = 24
				}, // TexCoord
				{
					.location = shaderio::LVGltfTangent, .binding = 0,
					.format = rhi::VertexFormat::r32g32b32a32Sfloat, .offset = 32
				}, // Tangent
			}
		};

		const rhi::VertexInputLayoutDesc gbufferVertexInput{
			.bindings = gbufferBindings,
			.attributes = gbufferAttributes,
		};

		const std::array<rhi::DynamicState, 2> gbufferDynamicStates{
			{
				rhi::DynamicState::viewport,
				rhi::DynamicState::scissor,
			}
		};

		// No blending for GBuffer
		const std::array<rhi::BlendAttachmentState, kGBufferColorTargetCount> gbufferBlendStates{
			{
				rhi::BlendAttachmentState{.blendEnable = false, .colorWriteMask = rhi::ColorComponentFlags::all},
				rhi::BlendAttachmentState{.blendEnable = false, .colorWriteMask = rhi::ColorComponentFlags::all},
				rhi::BlendAttachmentState{.blendEnable = false, .colorWriteMask = rhi::ColorComponentFlags::all},
			}
		};

		// Packed GBuffer formats: 3 color attachments + depth
		const std::array<rhi::TextureFormat, kGBufferColorTargetCount> gbufferColorFormats{
			inputs.colorFormats[0],
			inputs.colorFormats[1],
			inputs.colorFormats[2],
		};

		// Specialization constant for alpha test (uint32_t = 4 bytes)
		rhi::SpecializationConstant specConstantAlphaTest(
			0, 0, sizeof(uint32_t), rhi::SpecializationConstantType::boolean);

		std::array<rhi::ShaderEntry, 2> gbufferShaderStages{
			{
				rhi::ShaderEntry{
					.stage = rhi::ShaderStage::vertex,
					.library = gbufferLibrary,

					.entryPoint = "vertexMain",
				},
				rhi::ShaderEntry{
					.stage = rhi::ShaderStage::fragment,
					.library = gbufferLibrary,

					.entryPoint = "fragmentMain",
				},
			}
		};
		std::array<rhi::ShaderEntry, 2> gbufferMdiShaderStages{
			{
				rhi::ShaderEntry{
					.stage = rhi::ShaderStage::vertex,
					.library = gbufferLibrary,

					.entryPoint = "vertexMdiMain",
				},
				rhi::ShaderEntry{
					.stage = rhi::ShaderStage::fragment,
					.library = gbufferLibrary,

					.entryPoint = "fragmentMdiMain",
				},
			}
		};

		const rhi::PipelineBindingSchemaStorage gbufferBindingSchema{outPipelines.gbufferArgumentLayouts};
		rhi::GraphicsPipelineDesc gbufferGraphicsDesc{
			.shaderStages = gbufferShaderStages,
			.vertexInput = gbufferVertexInput,
			.rasterState = rhi::RasterState{},
			// GBuffer rebuilds canonical current-visible depth after the previous-visible
			// bootstrap has served Hi-Z culling. Reverse-Z GREATER_OR_EQUAL preserves
			// equal-depth prepass matches while allowing nearer current-visible surfaces
			// to replace any farther draw written earlier in this pass.
			.depthState = rhi::DepthState{true, true, rhi::CompareOp::greaterOrEqual},
			.blendStates = gbufferBlendStates,
			.dynamicStates = gbufferDynamicStates,
			.renderingInfo =
			{
				.colorFormats = gbufferColorFormats,
				.depthFormat = (inputs.depth),
			},
			.bindingSchema = gbufferBindingSchema.view(),
		};
		gbufferGraphicsDesc.rasterState.topology = rhi::PrimitiveTopology::triangleList;
		gbufferGraphicsDesc.rasterState.cullMode = rhi::CullMode::back;
		gbufferGraphicsDesc.rasterState.frontFace = rhi::FrontFace::counterClockwise;
		gbufferGraphicsDesc.rasterState.sampleCount = rhi::SampleCount::count1;

		// Variant 0: Opaque (alphaTestEnabled = false)
		uint32_t alphaTestFalse = uint32_t{0};
		rhi::SpecializationData specDataFalse{std::as_bytes(std::span{&alphaTestFalse, 1})};
		gbufferShaderStages[1].specializationData = specDataFalse;
		gbufferShaderStages[1].specializationConstants = std::span{&specConstantAlphaTest, 1};

		gbufferGraphicsDesc.specializationVariant = 3; // GBuffer Opaque variant
		outPipelines.gbufferOpaque = device.createGraphicsPipeline(gbufferGraphicsDesc);

		// Variant 1: AlphaTest (alphaTestEnabled = true)
		uint32_t alphaTestTrue = uint32_t{1};
		rhi::SpecializationData specDataTrue{std::as_bytes(std::span{&alphaTestTrue, 1})};
		gbufferShaderStages[1].specializationData = specDataTrue;
		gbufferGraphicsDesc.specializationVariant = 4; // GBuffer AlphaTest variant
		outPipelines.gbufferAlphaTest = device.createGraphicsPipeline(gbufferGraphicsDesc);

		if (!outPipelines.mdiArgumentLayouts[0].isNull())
		{
			const rhi::PipelineBindingSchemaStorage gbufferMdiBindingSchema{
				outPipelines.mdiArgumentLayouts, mdiDrawIndexRootBindings};
			rhi::GraphicsPipelineDesc gbufferMdiGraphicsDesc = gbufferGraphicsDesc;
			gbufferMdiGraphicsDesc.shaderStages = gbufferMdiShaderStages;
			gbufferMdiGraphicsDesc.bindingSchema = gbufferMdiBindingSchema.view();
			gbufferMdiGraphicsDesc.supportsGpuGeneratedCommands = true;

			gbufferMdiShaderStages[1].specializationData = specDataFalse;
			gbufferMdiShaderStages[1].specializationConstants = std::span{&specConstantAlphaTest, 1};
			gbufferMdiGraphicsDesc.specializationVariant = 15;
			outPipelines.gbufferOpaqueMDI = device.createGraphicsPipeline(gbufferMdiGraphicsDesc);

			gbufferMdiShaderStages[1].specializationData = specDataTrue;
			gbufferMdiGraphicsDesc.specializationVariant = 16;
			outPipelines.gbufferAlphaTestMDI = device.createGraphicsPipeline(gbufferMdiGraphicsDesc);
		}
	}

	void buildShadowPipelines(rhi::Device& device, const RasterPipelineInputs& inputs, PipelineResources& outPipelines)
	{
		const auto mdiDrawIndexRootBindings = mdiRootBindings(inputs.backend);
		const uint32_t* shadowSpirvCode = shader_shadow_slang;
		const size_t shadowSpirvSize = std::size(shader_shadow_slang) * sizeof(uint32_t);
		const rhi::ShaderLibraryHandle shadowLibrary = loadEmbeddedSpirvLibrary(
			device, shadowSpirvCode, shadowSpirvSize, "shadow");

		const std::array<rhi::VertexBindingDesc, 1> shadowBindings{
			{
				{.binding = 0, .stride = 48, .inputRate = rhi::VertexInputRate::perVertex}
			}
		};
		const std::array<rhi::VertexAttributeDesc, 4> shadowAttributes{
			{
				{
					.location = shaderio::LVGltfPosition, .binding = 0,
					.format = rhi::VertexFormat::r32g32b32Sfloat, .offset = 0
				},
				{
					.location = shaderio::LVGltfNormal, .binding = 0, .format = rhi::VertexFormat::r32g32b32Sfloat,
					.offset = 12
				},
				{
					.location = shaderio::LVGltfTexCoord, .binding = 0, .format = rhi::VertexFormat::r32g32Sfloat,
					.offset = 24
				},
				{
					.location = shaderio::LVGltfTangent, .binding = 0,
					.format = rhi::VertexFormat::r32g32b32a32Sfloat, .offset = 32
				},
			}
		};
		const rhi::VertexInputLayoutDesc shadowVertexInput{
			.bindings = shadowBindings,
			.attributes = shadowAttributes,
		};
		const std::array<rhi::DynamicState, 2> shadowDynamicStates{
			{
				rhi::DynamicState::viewport,
				rhi::DynamicState::scissor,
			}
		};
		const std::array<rhi::ShaderEntry, 2> shadowStages{
			{
				{
					.stage = rhi::ShaderStage::vertex, .library = shadowLibrary,
					.entryPoint = "vertexMain"
				},
				{
					.stage = rhi::ShaderStage::fragment, .library = shadowLibrary,
					.entryPoint = "fragmentMain"
				},
			}
		};
		const rhi::PipelineBindingSchemaStorage shadowBindingSchema{outPipelines.gbufferArgumentLayouts};
		rhi::GraphicsPipelineDesc shadowDesc{
			.shaderStages = shadowStages,
			.vertexInput = shadowVertexInput,
			.rasterState = rhi::RasterState{},
			.depthState = rhi::DepthState{true, true, rhi::CompareOp::greaterOrEqual},
			.blendStates = {},
			.dynamicStates = shadowDynamicStates,
			.renderingInfo =
			{
				.colorFormats = {},
				.depthFormat = inputs.shadow,
			},
			.bindingSchema = shadowBindingSchema.view(),
		};
		shadowDesc.rasterState.topology = rhi::PrimitiveTopology::triangleList;
		shadowDesc.rasterState.cullMode = rhi::CullMode::none;
		shadowDesc.rasterState.frontFace = rhi::FrontFace::counterClockwise;
		shadowDesc.rasterState.sampleCount = rhi::SampleCount::count1;

		shadowDesc.specializationVariant = 6;
		outPipelines.shadow = device.createGraphicsPipeline(shadowDesc);

		std::array<rhi::ShaderEntry, 2> shadowMdiStages{
			{
				{
					.stage = rhi::ShaderStage::vertex, .library = shadowLibrary,
					.entryPoint = "vertexMdiMain"
				},
				{
					.stage = rhi::ShaderStage::fragment, .library = shadowLibrary,
					.entryPoint = "fragmentMdiMain"
				},
			}
		};
		const rhi::PipelineBindingSchemaStorage shadowMdiBindingSchema{
			outPipelines.csmShadowMdiArgumentLayouts, mdiDrawIndexRootBindings};
		rhi::GraphicsPipelineDesc shadowMdiDesc = shadowDesc;
		shadowMdiDesc.shaderStages = shadowMdiStages;
		shadowMdiDesc.bindingSchema = shadowMdiBindingSchema.view();
		shadowMdiDesc.supportsGpuGeneratedCommands = true;

		rhi::SpecializationConstant specConstantAlphaTest(
			0, 0, sizeof(uint32_t), rhi::SpecializationConstantType::boolean);
		uint32_t alphaTestFalse = uint32_t{0};
		rhi::SpecializationData specDataFalse{std::as_bytes(std::span{&alphaTestFalse, 1})};
		shadowMdiStages[1].specializationData = specDataFalse;
		shadowMdiStages[1].specializationConstants = std::span{&specConstantAlphaTest, 1};
		shadowMdiDesc.specializationVariant = 18;
		outPipelines.csmShadowOpaque = device.createGraphicsPipeline(shadowMdiDesc);

		uint32_t alphaTestTrue = uint32_t{1};
		rhi::SpecializationData specDataTrue{std::as_bytes(std::span{&alphaTestTrue, 1})};
		shadowMdiStages[1].specializationData = specDataTrue;
		shadowMdiDesc.specializationVariant = 7;
		outPipelines.csmShadow = device.createGraphicsPipeline(shadowMdiDesc);
	}

	void buildForwardPipelines(rhi::Device& device, const RasterPipelineInputs& inputs, PipelineResources& outPipelines)
	{
		const auto mdiDrawIndexRootBindings = mdiRootBindings(inputs.backend);
		const uint32_t* forwardSpirvCode = shader_forward_slang;
		const size_t forwardSpirvSize = std::size(shader_forward_slang) * sizeof(uint32_t);
		const rhi::ShaderLibraryHandle forwardLibrary = loadEmbeddedSpirvLibrary(
			device, forwardSpirvCode, forwardSpirvSize, "forward");

		// Same vertex input as GBuffer
		const std::array<rhi::VertexBindingDesc, 1> forwardBindings{
			{
				{.binding = 0, .stride = 48, .inputRate = rhi::VertexInputRate::perVertex}
			}
		};

		const std::array<rhi::VertexAttributeDesc, 4> forwardAttributes{
			{
				{
					.location = shaderio::LVGltfPosition, .binding = 0,
					.format = rhi::VertexFormat::r32g32b32Sfloat, .offset = 0
				},
				{
					.location = shaderio::LVGltfNormal, .binding = 0, .format = rhi::VertexFormat::r32g32b32Sfloat,
					.offset = 12
				},
				{
					.location = shaderio::LVGltfTexCoord, .binding = 0, .format = rhi::VertexFormat::r32g32Sfloat,
					.offset = 24
				},
				{
					.location = shaderio::LVGltfTangent, .binding = 0,
					.format = rhi::VertexFormat::r32g32b32a32Sfloat, .offset = 32
				},
			}
		};

		const rhi::VertexInputLayoutDesc forwardVertexInput{
			.bindings = forwardBindings,
			.attributes = forwardAttributes,
		};

		const std::array<rhi::DynamicState, 2> forwardDynamicStates{
			{
				rhi::DynamicState::viewport,
				rhi::DynamicState::scissor,
			}
		};

		// Preserve SceneColorHDR.a from Light/Skybox as the shadow-reactive signal.
		// Transparent materials keep their existing alpha-weighted RGB blend only.
		const rhi::BlendAttachmentState forwardBlend{
			.blendEnable = true,
			.srcColorBlendFactor = rhi::BlendFactor::srcAlpha,
			.dstColorBlendFactor = rhi::BlendFactor::oneMinusSrcAlpha,
			.colorBlendOp = rhi::BlendOp::add,
			.srcAlphaBlendFactor = rhi::BlendFactor::one,
			.dstAlphaBlendFactor = rhi::BlendFactor::oneMinusSrcAlpha,
			.alphaBlendOp = rhi::BlendOp::add,
			.colorWriteMask = rhi::ColorComponentFlags::r
			                | rhi::ColorComponentFlags::g
			                | rhi::ColorComponentFlags::b,
		};

		std::array<rhi::ShaderEntry, 2> forwardShaderStages{
			{
				rhi::ShaderEntry{
					.stage = rhi::ShaderStage::vertex,
					.library = forwardLibrary,

					.entryPoint = "vertexMain",
				},
				rhi::ShaderEntry{
					.stage = rhi::ShaderStage::fragment,
					.library = forwardLibrary,

					.entryPoint = "fragmentMain",
				},
			}
		};
		std::array<rhi::ShaderEntry, 2> forwardMdiShaderStages{
			{
				rhi::ShaderEntry{
					.stage = rhi::ShaderStage::vertex,
					.library = forwardLibrary,

					.entryPoint = "vertexMdiMain",
				},
				rhi::ShaderEntry{
					.stage = rhi::ShaderStage::fragment,
					.library = forwardLibrary,

					.entryPoint = "fragmentMdiMain",
				},
			}
		};

		// Render to swapchain format
		const rhi::TextureFormat swapchainFormat = inputs.output;
		const rhi::TextureFormat hdrSceneColorFormat =
			(inputs.hdr);
		const rhi::TextureFormat depthFormat = (
			inputs.depth);

		const rhi::PipelineBindingSchemaStorage forwardBindingSchema{outPipelines.gbufferArgumentLayouts};
		rhi::GraphicsPipelineDesc forwardGraphicsDesc{
			.shaderStages = forwardShaderStages,
			.vertexInput = forwardVertexInput,
			.rasterState = rhi::RasterState{},
			.depthState = rhi::DepthState{true, false, rhi::CompareOp::greaterOrEqual},
			// Test enabled, write disabled
			.blendStates = std::span{&forwardBlend, 1},
			.dynamicStates = forwardDynamicStates,
			.renderingInfo =
			{
				.colorFormats = std::span{&swapchainFormat, 1},
				.depthFormat = depthFormat,
			},
			.bindingSchema = forwardBindingSchema.view(),
		};
		forwardGraphicsDesc.rasterState.topology = rhi::PrimitiveTopology::triangleList;
		forwardGraphicsDesc.rasterState.cullMode = rhi::CullMode::back;
		forwardGraphicsDesc.rasterState.frontFace = rhi::FrontFace::counterClockwise;
		forwardGraphicsDesc.rasterState.sampleCount = rhi::SampleCount::count1;

		forwardGraphicsDesc.specializationVariant = 5; // Forward variant
		outPipelines.forward = device.createGraphicsPipeline(forwardGraphicsDesc);

		if (!outPipelines.mdiArgumentLayouts[0].isNull())
		{
			const rhi::PipelineBindingSchemaStorage forwardMdiBindingSchema{
				outPipelines.mdiArgumentLayouts, mdiDrawIndexRootBindings};
			rhi::GraphicsPipelineDesc forwardMdiGraphicsDesc = forwardGraphicsDesc;
			forwardMdiGraphicsDesc.shaderStages = forwardMdiShaderStages;
			forwardMdiGraphicsDesc.renderingInfo.colorFormats = std::span{&hdrSceneColorFormat, 1};
			forwardMdiGraphicsDesc.bindingSchema = forwardMdiBindingSchema.view();
			forwardMdiGraphicsDesc.supportsGpuGeneratedCommands = true;

			forwardMdiGraphicsDesc.specializationVariant = 17;
			outPipelines.forwardMDI = device.createGraphicsPipeline(forwardMdiGraphicsDesc);
		}
	}

	void buildDebugPipelines(rhi::Device& device, const RasterPipelineInputs& inputs, PipelineResources& outPipelines)
	{
		const uint32_t* debugSpirvCode = shader_debug_slang;
		const size_t debugSpirvSize = std::size(shader_debug_slang) * sizeof(uint32_t);
		const rhi::ShaderLibraryHandle debugLibrary = loadEmbeddedSpirvLibrary(
			device, debugSpirvCode, debugSpirvSize, "debug");

		const std::array<rhi::VertexBindingDesc, 1> debugBindings{
			{
				{
					.binding = 0, .stride = sizeof(shaderio::DebugLineVertex),
					.inputRate = rhi::VertexInputRate::perVertex
				}
			}
		};
		const std::array<rhi::VertexAttributeDesc, 2> debugAttributes{
			{
				{
					.location = shaderio::LVDebugPosition, .binding = 0,
					.format = rhi::VertexFormat::r32g32b32Sfloat,
					.offset = static_cast<uint32_t>(offsetof(shaderio::DebugLineVertex, position))
				},
				{
					.location = shaderio::LVDebugColor, .binding = 0,
					.format = rhi::VertexFormat::r32g32b32a32Sfloat,
					.offset = static_cast<uint32_t>(offsetof(shaderio::DebugLineVertex, color))
				},
			}
		};
		const rhi::VertexInputLayoutDesc debugVertexInput{
			.bindings = debugBindings,
			.attributes = debugAttributes,
		};
		const std::array<rhi::DynamicState, 2> debugDynamicStates{
			{
				rhi::DynamicState::viewport,
				rhi::DynamicState::scissor,
			}
		};
		const rhi::BlendAttachmentState debugBlend{
			.blendEnable = true,
			.srcColorBlendFactor = rhi::BlendFactor::srcAlpha,
			.dstColorBlendFactor = rhi::BlendFactor::oneMinusSrcAlpha,
			.colorBlendOp = rhi::BlendOp::add,
			.srcAlphaBlendFactor = rhi::BlendFactor::one,
			.dstAlphaBlendFactor = rhi::BlendFactor::oneMinusSrcAlpha,
			.alphaBlendOp = rhi::BlendOp::add,
			.colorWriteMask = rhi::ColorComponentFlags::all,
		};
		const std::array<rhi::ShaderEntry, 2> debugStages{
			{
				{
					.stage = rhi::ShaderStage::vertex, .library = debugLibrary,
					.entryPoint = "vertexMain"
				},
				{
					.stage = rhi::ShaderStage::fragment, .library = debugLibrary,
					.entryPoint = "fragmentMain"
				},
			}
		};
		const std::array<rhi::RootBindingDesc, 1> debugRootBindings{{
			rhi::RootBindingDesc{
				.slot = kPrimaryRootConstantsSlot,
				.kind = rhi::RootBindingKind::constants,
				.visibility = rhi::ShaderStage::vertex,
				.size = sizeof(shaderio::PushConstantGPUCullDebug),
				.alignment = alignof(shaderio::PushConstantGPUCullDebug),
			},
		}};
		const rhi::PipelineBindingSchemaStorage debugBindingSchema{
			outPipelines.debugArgumentLayouts, debugRootBindings};
		const rhi::PipelineBindingSchemaStorage debugCullBindingSchema{
			outPipelines.debugArgumentLayouts, debugRootBindings};
		const rhi::TextureFormat outputFormat = rhi::TextureFormat::bgra8Unorm;
		rhi::GraphicsPipelineDesc debugDesc{
			.shaderStages = debugStages,
			.vertexInput = debugVertexInput,
			.rasterState = rhi::RasterState{},
			.depthState = rhi::DepthState{false, false, rhi::CompareOp::always},
			.blendStates = std::span{&debugBlend, 1},
			.dynamicStates = debugDynamicStates,
			.renderingInfo =
			{
				.colorFormats = std::span{&outputFormat, 1},
				.depthFormat = rhi::TextureFormat::undefined,
			},
			.bindingSchema = debugBindingSchema.view(),
		};
		debugDesc.rasterState.topology = rhi::PrimitiveTopology::lineList;
		debugDesc.rasterState.cullMode = rhi::CullMode::none;
		debugDesc.rasterState.frontFace = rhi::FrontFace::counterClockwise;
		debugDesc.rasterState.sampleCount = rhi::SampleCount::count1;

		debugDesc.specializationVariant = 7;
		outPipelines.debug = device.createGraphicsPipeline(debugDesc);

		const std::array<rhi::ShaderEntry, 2> debugCullStages{
			{
				{
					.stage = rhi::ShaderStage::vertex, .library = debugLibrary,
					.entryPoint = "vertexCullMain"
				},
				{
					.stage = rhi::ShaderStage::fragment, .library = debugLibrary,
					.entryPoint = "fragmentMain"
				},
			}
		};
		rhi::GraphicsPipelineDesc debugCullDesc{
			.shaderStages = debugCullStages,
			.vertexInput = {},
			.rasterState = rhi::RasterState{},
			.depthState = rhi::DepthState{false, false, rhi::CompareOp::always},
			.blendStates = std::span{&debugBlend, 1},
			.dynamicStates = debugDynamicStates,
			.renderingInfo =
			{
				.colorFormats = std::span{&outputFormat, 1},
				.depthFormat = rhi::TextureFormat::undefined,
			},
			.bindingSchema = debugCullBindingSchema.view(),
		};
		debugCullDesc.rasterState.topology = rhi::PrimitiveTopology::lineList;
		debugCullDesc.rasterState.cullMode = rhi::CullMode::none;
		debugCullDesc.rasterState.frontFace = rhi::FrontFace::counterClockwise;
		debugCullDesc.rasterState.sampleCount = rhi::SampleCount::count1;

		debugCullDesc.specializationVariant = 8;
		if (inputs.backend != rhi::BackendType::d3d12)
		{
			outPipelines.gpuCullingDebug = device.createGraphicsPipeline(debugCullDesc);
		}
	}

	void buildSampleComputePipeline(rhi::Device& device, PipelineResources& outPipelines)
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.CreateComputePipelines");
#ifdef USE_SLANG
		const uint32_t* computeSpirvCode = shader_comp_slang;
		const size_t computeSpirvSize = std::size(shader_comp_slang) * sizeof(uint32_t);
		const char* computeEntryPoint = "computeMain";
#else
		const uint32_t* computeSpirvCode = shader_comp_glsl;
		const size_t computeSpirvSize = std::size(shader_comp_glsl) * sizeof(uint32_t);
		const char* computeEntryPoint = "main";
#endif
		const rhi::ShaderLibraryHandle computeLibrary = loadEmbeddedSpirvLibrary(
			device, computeSpirvCode, computeSpirvSize, "prebuilt-compute");

		const std::array<rhi::RootBindingDesc, 1> computeRootBindings{{
			rhi::RootBindingDesc{
				.slot = kPrimaryRootConstantsSlot,
				.kind = rhi::RootBindingKind::constants,
				.visibility = rhi::ShaderStage::compute,
				.size = sizeof(shaderio::PushConstantCompute),
				.alignment = alignof(shaderio::PushConstantCompute),
			},
		}};
		const rhi::PipelineBindingSchemaStorage computeBindingSchema{
			std::span<const rhi::ArgumentLayoutHandle>{}, computeRootBindings};
		const rhi::ComputePipelineDesc computeDesc{
			.shaderStage =
			{
				.stage = rhi::ShaderStage::compute,
				.library = computeLibrary,

				.entryPoint = computeEntryPoint,
				},
				.bindingSchema = computeBindingSchema.view(),
				.threadgroupSize = {256, 1, 1},
			};
		outPipelines.prebuiltPipelines.compute = device.createComputePipeline(computeDesc);
	}


	void buildVisibilityPipeline(rhi::Device& device, rhi::ArgumentLayoutHandle tableLayout, PipelineResources& outPipelines)
	{
#ifdef USE_SLANG
        ASSERT(tableLayout.isValid(), "GPU culling pipeline requires an argument layout");
        const std::array<rhi::ArgumentLayoutHandle, 1> argumentLayouts{{tableLayout}};
		const rhi::PipelineBindingSchemaStorage bindingSchema{argumentLayouts};

		const rhi::ComputePipelineDesc computeDesc{
			.shaderStage =
			{
				.stage = rhi::ShaderStage::compute,
				.library = loadEmbeddedSpirvLibrary(
					device, shader_gpu_culling_slang, "gpu-culling"),
				.entryPoint = "gpuCullingMain",
				},
				.bindingSchema = bindingSchema.view(),
				.threadgroupSize = {shaderio::LGPUCullingThreadCount, 1, 1},
				.specializationVariant = 13,
			};
		outPipelines.gpuCulling = device.createComputePipeline(computeDesc);
#endif
	}

	void buildShadowCullingPipeline(rhi::Device& device, rhi::ArgumentLayoutHandle tableLayout, PipelineResources& outPipelines)
	{
#ifdef USE_SLANG
        ASSERT(tableLayout.isValid(), "Shadow culling pipeline requires an argument layout");
        const std::array<rhi::ArgumentLayoutHandle, 1> argumentLayouts{{tableLayout}};
		const std::array<rhi::RootBindingDesc, 1> rootBindings{{
			rhi::RootBindingDesc{
				.slot = kPrimaryRootConstantsSlot,
				.kind = rhi::RootBindingKind::constants,
				.visibility = rhi::ShaderStage::compute,
				.size = sizeof(shaderio::ShadowCullPushConstants),
				.alignment = alignof(shaderio::ShadowCullPushConstants),
			},
		}};
		const rhi::PipelineBindingSchemaStorage bindingSchema{argumentLayouts, rootBindings};

		const rhi::ComputePipelineDesc computeDesc{
			.shaderStage =
			{
				.stage = rhi::ShaderStage::compute,
				.library = loadEmbeddedSpirvLibrary(
					device, shader_shadow_culling_slang, "shadow-culling"),
				.entryPoint = "shadowCullingMain",
				},
				.bindingSchema = bindingSchema.view(),
				.threadgroupSize = {shaderio::LGPUCullingThreadCount, 1, 1},
				.specializationVariant = 14,
			};
		outPipelines.shadowCulling = device.createComputePipeline(computeDesc);
#endif
	}
}
