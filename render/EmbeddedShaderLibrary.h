#pragma once

#include "../rhi/RHIDevice.h"
#include "ShaderInterop.h"

#include <cstddef>
#include <cstdint>
#include <stdexcept>

#if defined(DEMO_HAS_EMBEDDED_METAL_SHADERS)
#include "_autogen/MetalShaderCatalog.h"
#endif
#if defined(DEMO_HAS_SPLIT_SAMPLER_SHADERS)
#include "_autogen/SplitSamplerShaderCatalog.h"
#endif

namespace demo
{

// Backends whose combined image sampler budget is below the bindless table capacity
// bind an array of sampled images plus one shared sampler, and must run the shader
// modules compiled with DEMO_SPLIT_SAMPLER.
inline bool requiresSplitSamplerShaderVariant(const rhi::Device& device)
{
	return device.queryCapabilities().maxPerStageCombinedImageSamplers
		< static_cast<std::uint32_t>(shaderio::LMaterialTextureCapacity);
}

inline rhi::ShaderLibraryHandle loadEmbeddedSpirvLibrary(
	rhi::Device& device,
	const uint32_t* words,
	size_t byteSize,
	const char* debugName)
{
#if defined(DEMO_HAS_EMBEDDED_METAL_SHADERS)
	if(device.getBackendInfo().type == rhi::BackendType::metal)
	{
		const EmbeddedMetalLibrary metalLibrary = findEmbeddedMetalLibrary(words);
		if(metalLibrary.data == nullptr || metalLibrary.size == 0)
			throw std::runtime_error("No embedded Metal library matches the shader module");
		return device.createShaderLibrary(rhi::ShaderLibraryDesc{
			.format = rhi::ShaderIRFormat::metalLibrary,
			.data = std::span<const std::byte>{metalLibrary.data, metalLibrary.size},
			.debugName = debugName,
		});
	}
#endif
#if defined(DEMO_HAS_SPLIT_SAMPLER_SHADERS)
	// A module compiled against the combined image sampler table has a split-sampler
	// twin for devices that cannot bind that many samplers. Modules that never sample
	// the table have no twin and keep their only build.
	if(requiresSplitSamplerShaderVariant(device))
	{
		const EmbeddedSpirvVariant split = findSplitSamplerSpirvVariant(words);
		if(split.words != nullptr && split.byteSize != 0)
		{
			words = split.words;
			byteSize = split.byteSize;
		}
	}
#endif
	return device.createShaderLibrary(rhi::ShaderLibraryDesc{
		.format = rhi::ShaderIRFormat::spirv,
		.data = std::as_bytes(std::span{words, byteSize / sizeof(uint32_t)}),
		.debugName = debugName,
	});
}

template <size_t WordCount>
inline rhi::ShaderLibraryHandle loadEmbeddedSpirvLibrary(
	rhi::Device& device,
	const uint32_t (&words)[WordCount],
	const char* debugName)
{
	return loadEmbeddedSpirvLibrary(
		device, words, WordCount * sizeof(uint32_t), debugName);
}

} // namespace demo
