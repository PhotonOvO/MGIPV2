#include "RenderDevice.h"

#include <cstdlib>
#include "../rhi/RHIFactory.h"
#include "ClipSpaceConvention.h"
#include "ImguiAxis.h"
#include "BatchUploadContext.h"
#include "EmbeddedShaderLibrary.h"
#include "CSMShadowResources.h"
#include "MipmapGenerator.h"
#include "../common/ProfilerMarkers.h"
#include "../third_party/LegitProfiler/ImGuiProfilerRenderer.h"
#include "../loader/Ktx2Loader.h"
#include "../scene/SceneAssetView.h"
#include "../scene/SceneUploadPlanner.h"
// PNG writer for --dump-frame. tinygltf already compiles STB_IMAGE_WRITE_IMPLEMENTATION into
// its translation unit, so only the declarations are included here; defining the implementation
// again would collide at link time (LNK2005 on stbi_write_*).
#include "stb_image_write.h"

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

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <limits>
#include <numeric>
#include <random>
#include <type_traits>
#include <unordered_map>

namespace demo
{
	namespace
	{
		[[nodiscard]] constexpr clipspace::BackendConvention toClipSpaceBackend(rhi::BackendType backend)
		{
			switch (backend)
			{
			case rhi::BackendType::d3d12:
				return clipspace::BackendConvention::d3d12;
			case rhi::BackendType::metal:
				return clipspace::BackendConvention::metal;
			case rhi::BackendType::vulkan:
			default:
				return clipspace::BackendConvention::vulkan;
			}
		}

		const auto s_vertices = std::to_array<shaderio::Vertex>({
			{{0.0F, -0.5F, 0.5F}, {1.0F, 0.0F, 0.0F}, {0.5F, 0.5F}},
			{{-0.5F, 0.5F, 0.5F}, {0.0F, 0.0F, 1.0F}, {0.5F, 0.5F}},
			{{0.5F, 0.5F, 0.5F}, {0.0F, 1.0F, 0.0F}, {0.5F, 0.5F}},
			{{0.1F, -0.4F, 0.75F}, {0.3F, 0.3F, 0.3F}, {0.5F, 1.0F}},
			{{-0.4F, 0.6F, 0.25F}, {1.0F, 1.0F, 1.0F}, {1.0F, 0.0F}},
			{{0.6F, 0.6F, 0.75F}, {0.7F, 0.7F, 0.7F}, {0.0F, 0.0F}},
		});

		const auto s_points = std::to_array<glm::vec2>(
			{{0.05F, 0.0F}, {-0.05F, 0.0F}, {0.0F, -0.05F}, {0.0F, 0.05F}});

		constexpr uint32_t kPerFrameTransientAllocatorSize = 4u << 20;
		constexpr uint32_t kLightPassTextureCount = kPackedGBufferTargetCount + 18u;
		constexpr uint32_t kLightPassDepthTextureIndex = kPackedGBufferTargetCount;
		constexpr uint32_t kLightPassSceneColorHdrIndex = kPackedGBufferTargetCount + 1u;
		constexpr uint32_t kLightPassBloomHalfIndex = kPackedGBufferTargetCount + 2u;
		constexpr uint32_t kLightPassBloomQuarterIndex = kPackedGBufferTargetCount + 3u;
		constexpr uint32_t kLightPassVelocityIndex = kPackedGBufferTargetCount + 4u;
		constexpr uint32_t kLightPassHistoryReadIndex = kPackedGBufferTargetCount + 5u;
		constexpr uint32_t kLightPassHistoryWriteIndex = kPackedGBufferTargetCount + 6u;
		constexpr uint32_t kLightPassIBLEnvironmentIndex = kPackedGBufferTargetCount + 7u;
		constexpr uint32_t kLightPassAOIndex = kPackedGBufferTargetCount + 8u;
		constexpr uint32_t kLightPassSSRIndex = kPackedGBufferTargetCount + 9u;
		constexpr uint32_t kLightPassBloomEighthIndex = kPackedGBufferTargetCount + 10u;
		constexpr uint32_t kLightPassBloomSixteenthIndex = kPackedGBufferTargetCount + 11u;
		constexpr uint32_t kLightPassBloomThirtySecondIndex = kPackedGBufferTargetCount + 12u;
		constexpr uint32_t kLightPassBloomUpsampleSixteenthIndex = kPackedGBufferTargetCount + 13u;
		constexpr uint32_t kLightPassBloomUpsampleEighthIndex = kPackedGBufferTargetCount + 14u;
		constexpr uint32_t kLightPassBloomUpsampleQuarterIndex = kPackedGBufferTargetCount + 15u;
		constexpr uint32_t kLightPassBloomOutputIndex = kPackedGBufferTargetCount + 16u;
		constexpr uint32_t kLightPassColorGradingLutIndex = kPackedGBufferTargetCount + 17u;
		constexpr uint32_t kLightCoarseCullingThreadCount = 64;
		constexpr uint32_t kTestPointLightCount = 128;
		constexpr const char* kDefaultIBLEnvironmentPath = "resources/environment/lilienstein_4k.ktx2";

		struct DebugUnitLineSegment
		{
			glm::vec3 a{0.0f};
			glm::vec3 b{0.0f};
		};

		[[nodiscard]] const std::vector<DebugUnitLineSegment>& getCachedDebugSphereSegments(uint32_t segments)
		{
			static std::unordered_map<uint32_t, std::vector<DebugUnitLineSegment>> cache;

			const auto it = cache.find(segments);
			if (it != cache.end())
			{
				return it->second;
			}

			auto& unitSegments = cache[segments];
			unitSegments.reserve(static_cast<size_t>(segments) * 3u);

			const float delta = 6.28318530718f / static_cast<float>(segments);
			for (uint32_t i = 0; i < segments; ++i)
			{
				const float angle0 = delta * static_cast<float>(i);
				const float angle1 = delta * static_cast<float>(i + 1);

				const float cos0 = std::cos(angle0);
				const float sin0 = std::sin(angle0);
				const float cos1 = std::cos(angle1);
				const float sin1 = std::sin(angle1);

				unitSegments.push_back(DebugUnitLineSegment{
					.a = glm::vec3(cos0, 0.0f, sin0),
					.b = glm::vec3(cos1, 0.0f, sin1),
				});
				unitSegments.push_back(DebugUnitLineSegment{
					.a = glm::vec3(0.0f, cos0, sin0),
					.b = glm::vec3(0.0f, cos1, sin1),
				});
				unitSegments.push_back(DebugUnitLineSegment{
					.a = glm::vec3(cos0, sin0, 0.0f),
					.b = glm::vec3(cos1, sin1, 0.0f),
				});
			}

			return unitSegments;
		}

		[[nodiscard]] bool needsCpuDebugLineBuild(const DebugPassOptions& debugOptions)
		{
			return debugOptions.showSceneBounds || debugOptions.showShadowFrustum || debugOptions.showViewFrustum
				|| debugOptions.showLightDirection || (debugOptions.enablePointLights && debugOptions.showPointLights)
				|| debugOptions.showCullDistance;
		}

		[[nodiscard]] bool hasStencilComponent(rhi::TextureFormat format)
		{
			switch (format)
			{
			case rhi::TextureFormat::d24UnormS8:
			case rhi::TextureFormat::d32SfloatS8:
				return true;
			default:
				return false;
			}
		}

		[[nodiscard]] rhi::TextureFormat findPortableDepthFormat(rhi::Device& device)
		{
			// Reversed-Z [0,1] (near=0.1, far=100) requires floating-point depth: D16_UNORM
			// quantizes world-space depth to 1.5–10 cm beyond 10 m, causing depth-prepass/GBuffer
			// Z-fighting, CSM shadow acne, RT ray self-intersection flickering, and pixel-format
			// mismatches with MetalFX (Depth32Float).
			for (rhi::TextureFormat fmt : {
					 rhi::TextureFormat::d32Sfloat,
					 rhi::TextureFormat::d32SfloatS8,
					 rhi::TextureFormat::d24UnormS8,
					 rhi::TextureFormat::d16Unorm,
				 })
			{
				if (device.isFormatSupported(fmt, rhi::FormatFeatureFlag::depthStencilAttachment)
					&& device.isFormatSupported(fmt, rhi::FormatFeatureFlag::sampledImage))
					return fmt;
			}
			ASSERT(false, "No supported sampled depth format found");
			return rhi::TextureFormat::d32Sfloat;
		}

		[[nodiscard]] rhi::TextureFormat findPortableGBufferEmissiveFormat(rhi::Device& device)
		{
			for (rhi::TextureFormat fmt : {
					 rhi::TextureFormat::r11g11b10Ufloat,
					 rhi::TextureFormat::rgba16Sfloat,
				 })
			{
				if (device.isFormatSupported(fmt, rhi::FormatFeatureFlag::colorAttachment)
					&& device.isFormatSupported(fmt, rhi::FormatFeatureFlag::sampledImage))
					return fmt;
			}
			ASSERT(false, "No supported emissive GBuffer format found");
			return rhi::TextureFormat::rgba16Sfloat;
		}

		[[nodiscard]] const char* formatDisplayName(rhi::TextureFormat format)
		{
			switch (format)
			{
			case rhi::TextureFormat::bgra8Unorm:   return "B8G8R8A8_UNORM";
			case rhi::TextureFormat::rgba8Unorm:   return "R8G8B8A8_UNORM";
			case rhi::TextureFormat::rgba8Srgb:    return "R8G8B8A8_SRGB";
			case rhi::TextureFormat::rgba16Sfloat: return "R16G16B16A16_SFLOAT";
			case rhi::TextureFormat::r11g11b10Ufloat: return "B10G11R11_UFLOAT";
			case rhi::TextureFormat::rg16Sfloat:   return "R16G16_SFLOAT";
			case rhi::TextureFormat::r16Sfloat:    return "R16_SFLOAT";
			case rhi::TextureFormat::d32Sfloat:    return "D32_SFLOAT";
			case rhi::TextureFormat::d24UnormS8:   return "D24_UNORM_S8_UINT";
			case rhi::TextureFormat::d32SfloatS8:  return "D32_SFLOAT_S8_UINT";
			case rhi::TextureFormat::d16Unorm:     return "D16_UNORM";
			case rhi::TextureFormat::undefined:    return "Undefined";
			default:                               return "Other";
			}
		}

		[[nodiscard]] uint32_t alignUp(uint32_t value, uint32_t alignment)
		{
			const uint32_t safeAlignment = alignment == 0 ? 1u : alignment;
			const uint32_t mask = safeAlignment - 1u;
			return (value + mask) & ~mask;
		}

		[[nodiscard]] bool tryAddU64(uint64_t left, uint64_t right, uint64_t& out) noexcept
		{
			if (right > std::numeric_limits<uint64_t>::max() - left)
			{
				return false;
			}
			out = left + right;
			return true;
		}

		[[nodiscard]] bool tryAlignUpU64(uint64_t value, uint64_t alignment, uint64_t& out) noexcept
		{
			const uint64_t safeAlignment = alignment == 0u ? 1u : alignment;
			if ((safeAlignment & (safeAlignment - 1u)) != 0u)
			{
				return false;
			}
			uint64_t rounded = 0;
			if (!tryAddU64(value, safeAlignment - 1u, rounded))
			{
				return false;
			}
			out = rounded & ~(safeAlignment - 1u);
			return true;
		}

		[[nodiscard]] uint32_t textureMipExtent(uint32_t extent, uint32_t mip) noexcept
		{
			return mip >= 32u ? 1u : std::max(extent >> mip, 1u);
		}

		[[nodiscard]] bool validateKtxTextureUpload(
			const Ktx2Loader::Ktx2Texture& texture,
			const rhi::TextureDesc& textureDesc,
			uint64_t sliceOffset,
			uint64_t stagingCapacity,
			std::string& outError)
		{
			const uint32_t mipLevels = textureDesc.mipLevels;
			const uint64_t sliceSize = static_cast<uint64_t>(texture.data.size());
			if (texture.mipOffsets.size() < mipLevels || texture.mipSizes.size() < mipLevels)
			{
				outError = "KTX mip tables do not cover every declared mip";
				return false;
			}
			for (uint32_t mip = 0u; mip < mipLevels; ++mip)
			{
				const uint64_t offset = texture.mipOffsets[mip];
				const uint64_t declaredBytes = texture.mipSizes[mip];
				if (declaredBytes == 0u || offset > sliceSize || declaredBytes > sliceSize - offset)
				{
					outError = "KTX mip range exceeds the decoded payload";
					return false;
				}
				const rhi::BufferTextureCopyDesc region{
					.bufferOffset = offset,
					.aspect = rhi::TextureAspect::color,
					.mipLevel = mip,
					.baseArrayLayer = 0u,
					.layerCount = 1u,
					.width = textureMipExtent(textureDesc.extent.width, mip),
					.height = textureMipExtent(textureDesc.extent.height, mip),
					.depth = 1u,
				};
				const TextureUploadValidationResult validation = validateTextureUploadRegion(
					textureDesc, region, sliceOffset, sliceSize, stagingCapacity);
				if (!validation.valid())
				{
					outError = std::string("KTX mip footprint validation failed: ") +
						textureUploadValidationErrorName(validation.error);
					return false;
				}
				if (validation.requiredBytes > declaredBytes)
				{
					outError = "KTX mip byte range is smaller than its exact format footprint";
					return false;
				}
			}
			return true;
		}

		[[nodiscard]] bool validateRawRgba8TextureUpload(
			const rhi::TextureDesc& textureDesc,
			uint64_t sourceBytes,
			uint64_t sliceOffset,
			uint64_t stagingCapacity,
			std::string& outError)
		{
			const rhi::BufferTextureCopyDesc region{
				.aspect = rhi::TextureAspect::color,
				.mipLevel = 0u,
				.baseArrayLayer = 0u,
				.layerCount = 1u,
				.width = textureDesc.extent.width,
				.height = textureDesc.extent.height,
				.depth = 1u,
			};
			const TextureUploadValidationResult validation = validateTextureUploadRegion(
				textureDesc, region, sliceOffset, sourceBytes, stagingCapacity);
			if (!validation.valid())
			{
				outError = std::string("raw RGBA8 footprint validation failed: ") +
					textureUploadValidationErrorName(validation.error);
				return false;
			}
			if (validation.requiredBytes != sourceBytes)
			{
				outError = "raw RGBA8 payload is not the exact decoded format footprint";
				return false;
			}
			return true;
		}

		[[nodiscard]] bool isUploadableGltfImage(const GltfImageData& imageData)
		{
			return (!imageData.pixels.empty() && imageData.width > 0 && imageData.height > 0)
				|| (imageData.isKtx2 && (!imageData.ktx2Data.empty() || !imageData.uri.empty()));
		}


		[[nodiscard]] bool tryLoadKtx2Texture(const GltfModel& model,
		                                      const GltfImageData& imageData,
		                                      Ktx2Loader& loader,
		                                      Ktx2Loader::Ktx2Texture& outTexture,
		                                      std::filesystem::path* outPath = nullptr)
		{
			if (imageData.isKtx2 && !imageData.ktx2Data.empty())
			{
				if (outPath != nullptr)
				{
					*outPath = imageData.uri.empty()
						           ? std::filesystem::path("<embedded KTX2>")
						           : std::filesystem::path(imageData.uri);
				}
				return loader.loadFromMemory(imageData.ktx2Data.data(), imageData.ktx2Data.size(), outTexture);
			}

			const std::filesystem::path sourceDirectory(model.sourceDirectory);
			const std::filesystem::path imagePath = imageData.isKtx2 && !imageData.uri.empty()
				                                        ? sourceDirectory / std::filesystem::path(imageData.uri)
				                                        : Ktx2Loader::buildSidecarPath(sourceDirectory, imageData.uri);
			if (outPath != nullptr)
			{
				*outPath = imagePath;
			}

			return !imagePath.empty() && std::filesystem::exists(imagePath) && loader.load(imagePath, outTexture);
		}

		[[nodiscard]] const GltfImageData* findRawImageFallback(const GltfModel& model, const GltfImageData& imageData)
		{
			if (!imageData.pixels.empty() && imageData.width > 0 && imageData.height > 0)
			{
				return &imageData;
			}

			if (imageData.fallbackImage >= 0 && static_cast<size_t>(imageData.fallbackImage) < model.images.size())
			{
				const GltfImageData& fallback = model.images[static_cast<size_t>(imageData.fallbackImage)];
				if (!fallback.pixels.empty() && fallback.width > 0 && fallback.height > 0)
				{
					return &fallback;
				}
			}

			return nullptr;
		}

		[[nodiscard]] uint64_t rawImageUploadBytes(const GltfModel& model, const GltfImageData& imageData)
		{
			const GltfImageData* rawImage = findRawImageFallback(model, imageData);
			return rawImage != nullptr ? static_cast<uint64_t>(rawImage->pixels.size()) : 0;
		}

		[[nodiscard]] uint64_t computeSelectedBatchUploadSize(const GltfModel& model,
		                                                      std::span<const uint32_t> textureIndices,
		                                                      std::span<const uint32_t> meshIndices)
		{
			uint64_t totalSize = 0;
			Ktx2Loader ktx2Loader;

			for (const uint32_t textureIndex : textureIndices)
			{
				if (textureIndex >= model.images.size() || !isUploadableGltfImage(model.images[textureIndex]))
				{
					continue;
				}

				const GltfImageData& imageData = model.images[textureIndex];
				Ktx2Loader::Ktx2Texture ktxTexture;
				const bool hasKtx2Sidecar = tryLoadKtx2Texture(model, imageData, ktx2Loader, ktxTexture);

				if (hasKtx2Sidecar)
				{
					totalSize += std::max(static_cast<uint64_t>(ktxTexture.data.size()),
					                      rawImageUploadBytes(model, imageData));
					totalSize += 16; // alignment padding for KTX allocations
				}
				else
				{
					totalSize += rawImageUploadBytes(model, imageData);
					totalSize += 4; // alignment padding for raw pixel allocations
				}
			}

			for (const uint32_t meshIndex : meshIndices)
			{
				if (meshIndex >= model.meshes.size())
				{
					continue;
				}

				const auto& meshData = model.meshes[meshIndex];
				if (meshData.positions.empty() || meshData.indices.empty())
				{
					continue;
				}

				const uint64_t vertexCount = static_cast<uint64_t>(meshData.positions.size() / 3);
				totalSize += vertexCount * 48ull;
				totalSize += static_cast<uint64_t>(meshData.indices.size()) * sizeof(uint32_t);
				totalSize += 8; // alignment padding for vertex (alignof(float)) + index (alignof(uint32_t)) allocations
			}

			return totalSize;
		}

		[[nodiscard]] uint64_t computeSelectedMeshUploadSize(const GltfModel& model,
		                                                     std::span<const uint32_t> meshIndices)
		{
			uint64_t totalSize = 0;

			for (const uint32_t meshIndex : meshIndices)
			{
				if (meshIndex >= model.meshes.size())
				{
					continue;
				}

				const auto& meshData = model.meshes[meshIndex];
				if (meshData.positions.empty() || meshData.indices.empty())
				{
					continue;
				}

				const uint64_t vertexCount = static_cast<uint64_t>(meshData.positions.size() / 3);
				totalSize += vertexCount * 48ull;
				totalSize += static_cast<uint64_t>(meshData.indices.size()) * sizeof(uint32_t);
				totalSize += 8;
			}

			return totalSize;
		}

		struct TextureUploadDiagnostics
		{
			uint32_t mipGenerationCount{0};
			uint32_t maxWidth{0};
			uint32_t maxHeight{0};
		};

		[[nodiscard]] TextureUploadDiagnostics gatherTextureUploadDiagnostics(const GltfModel& model,
		                                                                      std::span<const uint32_t> textureIndices)
		{
			TextureUploadDiagnostics diagnostics{};
			Ktx2Loader ktx2Loader;

			for (const uint32_t textureIndex : textureIndices)
			{
				if (textureIndex >= model.images.size() || !isUploadableGltfImage(model.images[textureIndex]))
				{
					continue;
				}

				const GltfImageData& imageData = model.images[textureIndex];
				diagnostics.maxWidth = std::max(diagnostics.maxWidth, static_cast<uint32_t>(imageData.width));
				diagnostics.maxHeight = std::max(diagnostics.maxHeight, static_cast<uint32_t>(imageData.height));

				Ktx2Loader::Ktx2Texture ktxTexture;
				const bool hasKtx2Sidecar = tryLoadKtx2Texture(model, imageData, ktx2Loader, ktxTexture);

				if (!hasKtx2Sidecar)
				{
					const uint32_t width = static_cast<uint32_t>(imageData.width);
					const uint32_t height = static_cast<uint32_t>(imageData.height);
					if (MipmapGenerator::calculateMipLevelCount(width, height) > 1u)
					{
						++diagnostics.mipGenerationCount;
					}
				}
			}

			return diagnostics;
		}

		[[nodiscard]] glm::vec4 normalizePlane(glm::vec4 plane)
		{
			const float length = glm::length(glm::vec3(plane));
			return length > 0.0f ? plane / length : plane;
		}

		[[nodiscard]] std::array<glm::vec4, shaderio::LGPUCullingFrustumPlaneCount> extractFrustumPlanes(
			const glm::mat4& viewProjection)
		{
			const glm::mat4 transposed = glm::transpose(viewProjection);
			return {
				normalizePlane(transposed[3] + transposed[0]),
				normalizePlane(transposed[3] - transposed[0]),
				normalizePlane(transposed[3] + transposed[1]),
				normalizePlane(transposed[3] - transposed[1]),
				normalizePlane(transposed[3] + transposed[2]),
				normalizePlane(transposed[3] - transposed[2]),
			};
		}

		[[nodiscard]] shaderio::DrawUniforms buildShadowDrawUniforms(const MeshRecord& mesh)
		{
			shaderio::DrawUniforms drawData{};
			drawData.modelMatrix = mesh.transform;
			drawData.prevModelMatrix = mesh.transform;
			drawData.baseColorFactor = mesh.baseColorFactor;
			drawData.baseColorTextureIndex = mesh.baseColorTextureIndex;
			drawData.normalTextureIndex = mesh.normalTextureIndex;
			drawData.metallicRoughnessTextureIndex = mesh.metallicRoughnessTextureIndex;
			drawData.occlusionTextureIndex = mesh.occlusionTextureIndex;
			drawData.emissiveTextureIndex = mesh.emissiveTextureIndex;
			drawData.metallicFactor = mesh.metallicFactor;
			drawData.roughnessFactor = mesh.roughnessFactor;
			drawData.normalScale = mesh.normalScale;
			drawData.occlusionStrength = mesh.occlusionStrength;
			drawData.emissiveFactor = mesh.emissiveFactor;
			drawData.materialWorkflow = mesh.materialWorkflow;
			drawData.alphaMode = mesh.alphaMode;
			drawData.alphaCutoff = mesh.alphaCutoff;
			return drawData;
		}

		[[nodiscard]] shaderio::DrawUniforms buildShadowDrawUniforms(const MeshRecord& mesh,
		                                                             const SceneUploadResult::SceneDrawRecord&
		                                                             drawRecord)
		{
			shaderio::DrawUniforms drawData = buildShadowDrawUniforms(mesh);
			drawData.modelMatrix = drawRecord.worldTransform;
			drawData.prevModelMatrix = drawRecord.worldTransform;
			drawData.alphaMode = static_cast<int32_t>(drawRecord.alphaMode);
			drawData.alphaCutoff = drawRecord.alphaCutoff;
			return drawData;
		}

		void partitionShadowPackedMeshes(std::vector<ShadowPackedMesh>& meshes)
		{
			std::stable_partition(
				meshes.begin(), meshes.end(),
				[](const ShadowPackedMesh& mesh)
				{
					return mesh.drawData.alphaMode != shaderio::LAlphaMask;
				});
		}

		[[nodiscard]] glm::vec4 computeBoundsSphere(const MeshRecord& mesh, const glm::mat4& transform)
		{
			const std::array<glm::vec3, 8> corners{
				{
					{mesh.localBoundsMin.x, mesh.localBoundsMin.y, mesh.localBoundsMin.z},
					{mesh.localBoundsMax.x, mesh.localBoundsMin.y, mesh.localBoundsMin.z},
					{mesh.localBoundsMin.x, mesh.localBoundsMax.y, mesh.localBoundsMin.z},
					{mesh.localBoundsMax.x, mesh.localBoundsMax.y, mesh.localBoundsMin.z},
					{mesh.localBoundsMin.x, mesh.localBoundsMin.y, mesh.localBoundsMax.z},
					{mesh.localBoundsMax.x, mesh.localBoundsMin.y, mesh.localBoundsMax.z},
					{mesh.localBoundsMin.x, mesh.localBoundsMax.y, mesh.localBoundsMax.z},
					{mesh.localBoundsMax.x, mesh.localBoundsMax.y, mesh.localBoundsMax.z},
				}
			};

			glm::vec3 boundsMin(std::numeric_limits<float>::max());
			glm::vec3 boundsMax(std::numeric_limits<float>::lowest());
			for (const glm::vec3& corner : corners)
			{
				const glm::vec3 worldCorner = glm::vec3(transform * glm::vec4(corner, 1.0f));
				boundsMin = glm::min(boundsMin, worldCorner);
				boundsMax = glm::max(boundsMax, worldCorner);
			}

			const glm::vec3 center = 0.5f * (boundsMin + boundsMax);
			return glm::vec4(center, glm::length(boundsMax - center));
		}

		struct OverlayCircle
		{
			ImVec2 center{};
			float radius{0.0f};
		};

		[[nodiscard]] bool projectWorldToViewportCircle(const shaderio::CameraUniforms& camera,
		                                                const glm::vec4& viewportRect,
		                                                const glm::vec3& worldCenter,
		                                                float worldRadius,
		                                                OverlayCircle& outCircle)
		{
			if (viewportRect.z <= 1.0f || viewportRect.w <= 1.0f)
			{
				return false;
			}

			const glm::mat4 inverseView = glm::inverse(camera.view);
			const glm::vec3 right = glm::normalize(glm::vec3(inverseView[0]));

			const auto projectPoint = [&](const glm::vec3& point, ImVec2& screenPoint) -> bool
			{
				const glm::vec4 clip = camera.viewProjection * glm::vec4(point, 1.0f);
				if (std::abs(clip.w) <= 1e-5f)
				{
					return false;
				}

				const glm::vec3 ndc = glm::vec3(clip) / clip.w;
				screenPoint.x = viewportRect.x + (ndc.x * 0.5f + 0.5f) * viewportRect.z;
				screenPoint.y = viewportRect.y + (ndc.y * 0.5f + 0.5f) * viewportRect.w;
				return true;
			};

			ImVec2 centerPoint{};
			ImVec2 radiusPoint{};
			if (!projectPoint(worldCenter, centerPoint) || !
				projectPoint(worldCenter + right * worldRadius, radiusPoint))
			{
				return false;
			}

			outCircle.center = centerPoint;
			outCircle.radius = std::max(1.0f, std::sqrt(
				                            (radiusPoint.x - centerPoint.x) * (radiusPoint.x - centerPoint.x)
				                            + (radiusPoint.y - centerPoint.y) * (radiusPoint.y - centerPoint.y)));
			return true;
		}
	} // namespace

	rhi::ArgumentBinding makeArgumentBinding(uint32_t logicalIndex,
	                                         rhi::BindlessResourceType resourceType,
	                                         uint32_t descriptorCount,
	                                         rhi::ResourceVisibility visibility,
	                                         bool bindless = false);

	static bool isValidExtent(rhi::Extent2D extent)
	{
		return extent.width > 0 && extent.height > 0;
	}


	[[nodiscard]] rhi::ResourceVisibility toResourceVisibility(rhi::ShaderStage stages)
	{
		return static_cast<rhi::ResourceVisibility>(static_cast<uint32_t>(stages));
	}

	[[nodiscard]] rhi::TextureAspect sceneDepthTextureAspect(rhi::TextureFormat format)
	{
		switch (format)
		{
		case rhi::TextureFormat::d24UnormS8:
		case rhi::TextureFormat::d32SfloatS8:
			return rhi::TextureAspect::depthStencil;
		case rhi::TextureFormat::d16Unorm:
		case rhi::TextureFormat::d32Sfloat:
		default:
			return rhi::TextureAspect::depth;
		}
	}

	static bool extentChanged(rhi::Extent2D a, rhi::Extent2D b)
	{
		return a.width != b.width || a.height != b.height;
	}

	static void writeHostVisibleBuffer(rhi::Device& device, rhi::BufferHandle handle, const void* data,
	                                   uint64_t size);
	static void writeHostVisibleBufferRange(rhi::Device& device, rhi::BufferHandle handle,
	                                        uint64_t offset,
	                                        const void* data,
	                                        uint64_t size);
	static void destroyUploadBufferRecord(rhi::Device* device, UploadBufferRecord& buffer)
	{
		ASSERT(buffer.isNull() || !buffer.buffer.isNull(),
		       "UploadBufferRecord must be RHI-owned (native VMA records no longer exist)");
		if (!buffer.buffer.isNull() && device != nullptr)
		{
			device->destroyBuffer(buffer.buffer);
		}
		buffer = {};
	}

	static void destroyUploadBufferRecord(rhi::Device* device, const UploadBufferRecord& buffer)
	{
		if (buffer.isNull())
		{
			return;
		}
		ASSERT(!buffer.buffer.isNull(),
		       "UploadBufferRecord must be RHI-owned (native VMA records no longer exist)");
		if (device != nullptr)
		{
			device->destroyBuffer(buffer.buffer);
		}
	}

	static rhi::BufferHandle createBufferAndUploadData(rhi::Device& rhiDevice,
	                                                   std::vector<rhi::BufferHandle>& stagingBuffers,
	                                                   rhi::CommandBuffer& cmd,
	                                                   std::span<const std::byte> data,
	                                                   const char* debugName)
	{
		const rhi::BufferHandle buffer = rhiDevice.createBuffer(rhi::BufferDesc{
			.size        = static_cast<uint64_t>(data.size_bytes()),
			.usage       = rhi::BufferUsageFlags::storage
			             | rhi::BufferUsageFlags::transferDst,
			.memoryUsage = rhi::MemoryUsage::gpuOnly,
			.allowGpuAddress = false,
			.debugName   = debugName,
		});
		BatchUploadContext upload;
		upload.init(rhiDevice, static_cast<uint64_t>(data.size_bytes()));
		const BatchUploadContext::Slice slice = upload.allocate(static_cast<uint64_t>(data.size_bytes()), 16);
		std::memcpy(slice.cpuPtr, data.data(), data.size_bytes());
		upload.recordBufferUpload(slice, buffer, 0, static_cast<uint64_t>(data.size_bytes()));
		upload.executeUploads(cmd);
		rhi::BufferHandle staging = upload.releaseStagingBuffer();
		if (!staging.isNull())
		{
			stagingBuffers.push_back(staging);
		}
		return buffer;
	}

	static void freeRhiStagingBuffers(rhi::Device* device, std::vector<rhi::BufferHandle>& stagingBuffers)
	{
		if (device != nullptr)
		{
			for (rhi::BufferHandle buffer : stagingBuffers)
			{
				if (!buffer.isNull())
				{
					device->destroyBuffer(buffer);
				}
			}
		}
		stagingBuffers.clear();
	}

	static rhi::ShaderReflectionData buildRasterShaderReflection()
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
				static_cast<uint32_t>(shaderio::LBindTextures), RenderDevice::kDemoMaterialSlotCount, 0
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

	static rhi::ShaderReflectionData buildComputeShaderReflection()
	{
		rhi::ShaderReflectionData reflection{};
		reflection.name = "shader.comp";
		reflection.entryPoints = {
			rhi::ShaderEntryPoint{"computeMain", rhi::ShaderStageFlagBits::compute},
		};
		reflection.pushConstantRanges = {
			rhi::PushConstantRange{rhi::ShaderStageFlagBits::compute, 0, sizeof(shaderio::PushConstantCompute)},
		};
		reflection.pushConstantSize = sizeof(shaderio::PushConstantCompute);
		return reflection;
	}

	std::optional<uint32_t> RenderDevice::mapSetSlotToLegacyShaderSet(ArgumentSlot slot)
	{
		switch (slot)
		{
		case ArgumentSlot::material:
			return static_cast<uint32_t>(shaderio::LSetTextures);
		case ArgumentSlot::drawDynamic:
			return static_cast<uint32_t>(shaderio::LSetScene);
		default:
			return std::nullopt;
		}
	}

	void RenderDevice::init(void* window, rhi::Surface& surface, bool vSync)
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.Init");
		m_swapchainDependent.vSync = vSync;
		m_materials = MaterialResources{};
		if (m_backend == rhi::BackendType::d3d12)
		{
			// Frame-local tables and overlapping scene-transaction generations share
			// D3D12's 2048-entry shader-visible sampler heap. The table must still cover the
			// range the shader declares, because CreateGraphicsPipelineState rejects a root
			// signature whose descriptor range is shorter than the shader's array
			// (id 690 / E_INVALIDARG). Use the same capacity the shaders compile against.
			m_materials.maxTextures = shaderio::LMaterialTextureCapacity;
		}
		else if (m_backend == rhi::BackendType::metal)
		{
			// Metal shader functions expose at most 128 read-only texture arguments.
			// A single shared sampler keeps this table below the independent sampler limit.
			m_materials.maxTextures = shaderio::LMetalMaterialTextureCapacity;
		}

		// Backend-neutral device creation (RDEV-06): the Vulkan loader bootstrap, WSI /
		// debug extension lists, feature chains and the VMA allocator all live inside
		// the Vulkan backend now.
		rhi::DeviceCreateInfo deviceCreateInfo{};
#if defined(_DEBUG) && !defined(__ANDROID__)
		deviceCreateInfo.enableValidationLayers = true;
#else
		deviceCreateInfo.enableValidationLayers = false;
#endif
		m_device.device = rhi::createDevice(m_backend);
		m_device.device->init(deviceCreateInfo);
		const rhi::CapabilityReport capabilityReport = m_device.device->queryCapabilities();
		ASSERT(m_device.device->supports(rhi::CapabilityTier::Core),
		       "RenderDevice::init requires RHI Core capability tier");
		ASSERT(capabilityReport.coreGraphics && capabilityReport.coreCompute && capabilityReport.coreBindless,
		       "RenderDevice::init requires graphics+compute+bindless capability floor");

		m_device.device->initSurface(surface, rhi::WindowHandle{window});

		m_device.staticBufferUploadPolicy =
			upload::buildStaticBufferUploadPolicy(m_device.device->getPhysicalMemoryProperties());
		if (m_device.staticBufferUploadPolicy.allowDirectHostVisibleDeviceLocalUpload)
		{
			LOGI("Static buffer upload: staging fallback with ReBAR direct-write for buffers up to %.1f MiB",
			     static_cast<double>(m_device.staticBufferUploadPolicy.directUploadThreshold) / (1024.0 * 1024.0));
		}
		else
		{
			LOGI("Static buffer upload: host staging to device-local buffers");
		}


		m_meshPool.init(m_device.device.get(), m_device.staticBufferUploadPolicy);

		m_swapchainDependent.swapchain = m_device.device->createSwapchain(surface, m_swapchainDependent.vSync);
		m_swapchainDependent.swapchain->rebuild();
		// WR-08: swapchain format comes from the backend after rebuild (authoritative negotiation result).
		m_swapchainDependent.swapchainImageFormat = m_swapchainDependent.swapchain->getFormat();
		const rhi::Extent2D swapchainExtent = m_swapchainDependent.swapchain->getExtent();
		m_swapchainDependent.windowSize = swapchainExtent;

		m_swapchainDependent.currentImageIndex = 0;
		m_swapchainDependent.imageStates.assign(
			m_swapchainDependent.swapchain->getMaxFramesInFlight(),
			rhi::ResourceState::Undefined);
		// Create material bind group BEFORE createFrameSubmission() because it's needed for pipeline layout
		createMaterialArgumentTable();
		createFrameSubmission(m_swapchainDependent.swapchain->getRequestedImageCount());
		initImGui(window);

		// Scene sampler: linear mag/min, nearest mip, repeat, maxLod 0 (matches the prior
		// zero-initialized create info). Created through the RHI; held as a handle, and
		// debug-named by the backend via SamplerDesc::debugName.
		m_device.sceneLinearSamplerHandle = m_device.device->createSampler(rhi::SamplerDesc{
			.magFilter = rhi::Filter::linear,
			.minFilter = rhi::Filter::linear,
			.mipmapMode = rhi::MipmapMode::nearest,
			.addressModeU = rhi::AddressMode::repeat,
			.addressModeV = rhi::AddressMode::repeat,
			.addressModeW = rhi::AddressMode::repeat,
			.maxLod = 0.0f,
			.debugName = "SceneLinearSampler",
		});

		m_perFrame.uploadManager.execute([&](rhi::CommandBuffer& rhiCmd)
		{
			const rhi::TextureFormat depthFormat = findPortableDepthFormat(*m_device.device);
			const rhi::TextureFormat emissiveFormat = findPortableGBufferEmissiveFormat(*m_device.device);
			const rhi::TextureFormat gbufferNormalFormat =
#if defined(__ANDROID__)
				rhi::TextureFormat::rgba8Unorm;
#else
				rhi::TextureFormat::rgba16Sfloat;
#endif
			SceneResources::CreateInfo sceneResourcesInit{
				.size = m_swapchainDependent.windowSize,
				.color = {
					rhi::TextureFormat::rgba8Unorm, // GBuffer0: BaseColor.rgb + roughness
					gbufferNormalFormat, // GBuffer1: oct normal.xy (16-bit on desktop) + metallic + AO
					emissiveFormat, // GBuffer2: emissive.rgb (alpha is unused)
				},
				.depth = depthFormat,
				.linearSampler = m_device.sceneLinearSamplerHandle,
				.imguiRenderer = &m_imguiRenderer,
				.renderScale = m_sceneRenderScale,
			};
			LOGI("RenderDevice::init: scene resources begin");
			m_swapchainDependent.sceneResources.init(*m_device.device, rhiCmd, sceneResourcesInit);
			LOGI("RenderDevice::init: scene resources completed");
			LOGI("RenderDevice::init: IBL resources begin");
			createIBLResources(rhiCmd);
			LOGI("RenderDevice::init: IBL resources completed");
			LOGI("RenderDevice::init: GPU culling resources begin");
			createGPUCullingResources();
			LOGI("RenderDevice::init: GPU culling resources completed");
			LOGI("RenderDevice::init: shadow culling resources begin");
			createShadowCullingResources();
			LOGI("RenderDevice::init: shadow culling resources completed");
			LOGI("RenderDevice::init: light resources begin");
			createLightResources();
			LOGI("RenderDevice::init: light resources completed");

			// Initialize CSM shadow cascade resources
			CSMShadowResources::CreateInfo csmInfo{
				.cascadeCount = 4,
				.cascadeResolution = 1024,
				.shadowFormat = rhi::TextureFormat::d32Sfloat,
				.projectionConvention =
					clipspace::getProjectionConvention(toClipSpaceBackend(m_backend)),
			};
			LOGI("RenderDevice::init: CSM resources begin");
			m_csmShadowResources.init(*m_device.device, rhiCmd, csmInfo);
			LOGI("RenderDevice::init: CSM resources completed");

			// Create the per-cascade depth render-target views through the RHI texture-view
			// registry (a single 2D layer of the cascade array image each). CSMShadowResources
			// no longer owns these; the CSM pass binds them by handle.
			for (uint32_t cascadeIndex = 0; cascadeIndex < m_csmShadowResources.getCascadeCount(); ++cascadeIndex)
			{
				m_csmCascadeViewHandles[cascadeIndex] = createTextureView(rhi::TextureViewCreateDesc{
					.image = m_csmShadowResources.getCascadeImage(),
					.format = m_csmShadowResources.getShadowFormat(),
					.viewType = rhi::ImageViewType::e2D,
					.aspect = rhi::TextureAspect::depth,
					.baseArrayLayer = cascadeIndex,
					.layerCount = 1,
					.debugName = "CSM_CascadeLayerView",
				});
			}
			// Full-array sampling view (all cascades), used by the lighting GBuffer descriptor set.
			m_csmCascadeArrayViewHandle = createTextureView(rhi::TextureViewCreateDesc{
				.image = m_csmShadowResources.getCascadeImage(),
				.format = m_csmShadowResources.getShadowFormat(),
				.viewType = rhi::ImageViewType::e2DArray,
				.aspect = rhi::TextureAspect::depth,
				.baseArrayLayer = 0,
				.layerCount = m_csmShadowResources.getCascadeCount(),
				.debugName = "CSM_CascadeArrayView",
			});

		});

		createGraphicsArgumentTables();
		prebuildRequiredPipelineVariants();

		m_perFrame.uploadManager.execute([&](rhi::CommandBuffer& rhiCmd)
		{
			m_device.vertexBuffer = createBufferAndUploadData(*m_device.device,
			                                                  m_device.rhiStagingBuffers, rhiCmd,
			                                                  std::as_bytes(std::span{s_vertices}),
			                                                  "vertexBuffer");

			m_device.pointsBuffer = createBufferAndUploadData(*m_device.device,
			                                                  m_device.rhiStagingBuffers, rhiCmd,
			                                                  std::as_bytes(std::span{s_points}),
			                                                  "pointsBuffer");

			constexpr std::array<uint8_t, 4> defaultWhitePixel{255, 255, 255, 255};
			constexpr std::array<uint8_t, 4> defaultNormalPixel{128, 128, 255, 255};
			const UploadedImageHandles whiteFallbackImage = uploadRawRgba8Image(
				rhiCmd, defaultWhitePixel, 1, 1, "DefaultWhiteMaterialTexture");
			const TextureHandle whiteFallbackTexture = m_materials.texturePool.emplace(MaterialResources::TextureRecord{
				.hot =
				{
					.runtimeKind = MaterialResources::TextureRuntimeKind::materialSampled,
					.sampledViewHandle = whiteFallbackImage.view,
				},
				.cold =
				{
					.ownedTexture = whiteFallbackImage.texture,
					.ownedTextureView = whiteFallbackImage.view,
					.sourceExtent = {whiteFallbackImage.width, whiteFallbackImage.height},
				},
			});

			const UploadedImageHandles normalFallbackImage = uploadRawRgba8Image(
				rhiCmd, defaultNormalPixel, 1, 1, "DefaultNormalMaterialTexture");
			const TextureHandle normalFallbackTexture = m_materials.texturePool.emplace(MaterialResources::TextureRecord{
				.hot =
				{
					.runtimeKind = MaterialResources::TextureRuntimeKind::materialSampled,
					.sampledViewHandle = normalFallbackImage.view,
				},
				.cold =
				{
					.ownedTexture = normalFallbackImage.texture,
					.ownedTextureView = normalFallbackImage.view,
					.sourceExtent = {normalFallbackImage.width, normalFallbackImage.height},
				},
			});

			m_materials.sampleMaterials[0] = m_materials.materialPool.emplace(MaterialResources::MaterialRecord{
				.sampledTexture = whiteFallbackTexture,
				.descriptorIndex = 0,
				.debugName = "default-white-material",
			});
			m_materials.sampleMaterials[1] = m_materials.materialPool.emplace(MaterialResources::MaterialRecord{
				.sampledTexture = normalFallbackTexture,
				.descriptorIndex = 1,
				.debugName = "default-normal-material",
			});
			m_materials.viewportTextureHandle = m_materials.texturePool.emplace(MaterialResources::TextureRecord{
				.hot =
				{
					.runtimeKind = MaterialResources::TextureRuntimeKind::outputTexture,
					.viewportAttachmentIndex = 0,
				},
			});

		});
		freeRhiStagingBuffers(m_device.device.get(), m_device.rhiStagingBuffers);

		updateGraphicsArgumentTables();
	}

	std::unique_ptr<rhi::Surface> RenderDevice::createSurface() const
	{
		return rhi::createSurface(m_backend);
	}

	void RenderDevice::shutdown(rhi::Surface& surface)
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.Shutdown");
		m_device.device->waitIdle();

		if (m_swapchainDependent.swapchain)
		{
			m_swapchainDependent.swapchain->deinit();
			m_swapchainDependent.swapchain.reset();
		}
		if (m_device.device)
		{
			m_device.device->destroySampler(m_device.sceneLinearSamplerHandle);
			m_device.device->destroySampler(m_device.gbufferLinearSamplerHandle);
			m_device.device->destroySampler(m_materials.materialSamplerHandle);
			m_device.sceneLinearSamplerHandle = {};
			m_device.gbufferLinearSamplerHandle = {};
			m_materials.materialSamplerHandle = {};
		}

		// Destroy bind groups FIRST (they use descriptor pools)
		destroyArgumentTablesAndLayouts();

		// Destroy Vulkan objects that are not managed by smart pointers
		m_device.gpuCullingArgumentTables.clear();
		m_device.shadowCullingArgumentTables.clear();
		destroyPassGpuProfileResources();
		m_lightResources.deinit();
		destroyIBLResources();
		destroyPipelines();
		// Per-frame argument tables already destroyed by destroyArgumentTablesAndLayouts() above
		// Just cleanup the transient allocators
		for (auto& frameUserData : m_perFrame.frameUserData)
		{
			if (!frameUserData.lightingBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.lightingBuffer);
			if (!frameUserData.lightCullingBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.lightCullingBuffer);
			if (!frameUserData.gpuCullingObjectBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.gpuCullingObjectBuffer);
			if (!frameUserData.gpuCullingIndirectBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.gpuCullingIndirectBuffer);
			if (!frameUserData.gpuCullingDrawCountBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.gpuCullingDrawCountBuffer);
			if (!frameUserData.gpuCullingStatsBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.gpuCullingStatsBuffer);
			if (!frameUserData.gpuCullingUniformBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.gpuCullingUniformBuffer);
			if (!frameUserData.gpuCullingResultBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.gpuCullingResultBuffer);
			if (!frameUserData.gpuCullingStatsStaging.isNull()) m_device.device->destroyBuffer(frameUserData.gpuCullingStatsStaging);
			if (!frameUserData.gpuCullingDrawCountStaging.isNull()) m_device.device->destroyBuffer(frameUserData.gpuCullingDrawCountStaging);
			if (!frameUserData.gpuCullingResultStaging.isNull()) m_device.device->destroyBuffer(frameUserData.gpuCullingResultStaging);
			if (!frameUserData.shadowCullingObjectBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.shadowCullingObjectBuffer);
			if (!frameUserData.shadowCullingIndirectBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.shadowCullingIndirectBuffer);
			if (!frameUserData.shadowCullingDrawDataBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.shadowCullingDrawDataBuffer);
			if (!frameUserData.mdiDrawDataBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.mdiDrawDataBuffer);
			if (!frameUserData.gbufferMdiDrawDataBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.gbufferMdiDrawDataBuffer);
			if (!frameUserData.depthMdiDrawDataBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.depthMdiDrawDataBuffer);
			if (!frameUserData.gpuDrivenPersistentIndirectStreamBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.gpuDrivenPersistentIndirectStreamBuffer);
			frameUserData.transientAllocator.destroy();
		}
		m_perFrame.frameUserData.clear();

		if (!m_device.vertexBuffer.isNull())
			m_device.device->destroyBuffer(m_device.vertexBuffer);
		if (!m_device.pointsBuffer.isNull())
			m_device.device->destroyBuffer(m_device.pointsBuffer);
		std::vector<TextureHandle> texturesToDestroy;
		m_materials.texturePool.forEachActive(
			[&](TextureHandle handle, const MaterialResources::TextureRecord&)
			{
				texturesToDestroy.push_back(handle);
			});
		for (const TextureHandle handle : texturesToDestroy)
		{
			const MaterialResources::TextureColdData* textureCold = tryGetTextureCold(handle);
			if (textureCold != nullptr)
			{
				if (!textureCold->ownedTextureView.isNull())
				{
					m_device.device->destroyTextureView(textureCold->ownedTextureView);
				}
				if (!textureCold->ownedTexture.isNull())
				{
					m_device.device->destroyTexture(textureCold->ownedTexture);
				}
			}
			m_materials.texturePool.destroy(handle);
		}

		std::vector<MaterialHandle> materialsToDestroy;
		m_materials.materialPool.forEachActive(
			[&](MaterialHandle handle, const MaterialResources::MaterialRecord&)
			{
				materialsToDestroy.push_back(handle);
			});
		for (const MaterialHandle handle : materialsToDestroy)
		{
			m_materials.materialPool.destroy(handle);
		}

		m_csmShadowResources.deinit();
		m_swapchainDependent.sceneResources.deinit();

		// SceneResources releases registered texture IDs before renderer shutdown.
		m_imguiRenderer.shutdown();

		m_meshPool.deinit();
		freeRhiStagingBuffers(m_device.device.get(), m_device.rhiStagingBuffers);
		if (m_device.device)
		{
			// RHI destroy calls above enqueue owned native resources for delayed physical
			// destruction; VulkanDevice::deinit drains them before destroying its allocator.
			m_device.device->waitIdle();
		}
		m_perFrame.uploadManager.shutdown();
		m_perFrame.frameScheduler.shutdown();
		m_perFrame.activeCommandBuffer = nullptr;
		surface.deinit();
		if (m_device.device)
		{
			m_device.device->deinit();
			m_device.device.reset();
		}
	}

	void RenderDevice::resize(rhi::Extent2D size)
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.Resize");
		rebuildSwapchainDependentResources(size);
	}

	void RenderDevice::setVSync(bool enabled)
	{
		m_swapchainDependent.vSync = enabled;
		if (m_swapchainDependent.swapchain == nullptr)
		{
			return;
		}

		m_swapchainDependent.swapchain->setVSync(enabled);
	}

	void RenderDevice::setFullscreen(bool enabled, void* platformHandle)
	{
		if (m_swapchainDependent.swapchain == nullptr)
		{
			return;
		}

		m_swapchainDependent.swapchain->setFullscreen(enabled, platformHandle);
		m_swapchainDependent.swapchain->requestRebuild();
	}

	const char* RenderDevice::getSwapchainPresentModeName() const
	{
		if (m_swapchainDependent.swapchain == nullptr)
		{
			return "Unavailable";
		}

		return m_swapchainDependent.swapchain->getPresentModeName();
	}

	TextureHandle RenderDevice::getViewportTextureHandle() const
	{
		return m_materials.viewportTextureHandle;
	}

	ImTextureID RenderDevice::getViewportTextureID(TextureHandle handle) const
	{
		const MaterialResources::TextureHotData* textureHot = tryGetTextureHot(handle);
		if (textureHot == nullptr)
		{
			LOGW("RenderDevice::getViewportTextureID rejected stale/invalid texture handle (index=%u generation=%u)",
			     handle.index,
			     handle.generation);
			return ImTextureID{};
		}

		if (textureHot->runtimeKind == MaterialResources::TextureRuntimeKind::viewportAttachment)
		{
			return m_swapchainDependent.sceneResources.getImTextureID(textureHot->viewportAttachmentIndex);
		}

		if (textureHot->runtimeKind == MaterialResources::TextureRuntimeKind::outputTexture)
		{
			return m_swapchainDependent.sceneResources.getOutputTextureImID();
		}

		return ImTextureID{};
	}

	ImGuiRhiRenderer::TextureID RenderDevice::registerDebugTexture(rhi::TextureViewHandle view)
	{
		return m_imguiRenderer.registerTexture(view, rhi::ArgumentAccessIntent::readWrite);
	}

	void RenderDevice::unregisterDebugTexture(ImGuiRhiRenderer::TextureID textureId)
	{
		m_imguiRenderer.unregisterTexture(textureId);
	}

	MaterialHandle RenderDevice::getMaterialHandle(uint32_t slot) const
	{
		if (slot < kDemoMaterialSlotCount)
		{
			return m_materials.sampleMaterials[slot];
		}
		return kNullMaterialHandle;
	}

	PipelineHandle RenderDevice::getLightPipelineHandle() const
	{
		return m_lightPipeline;
	}

	PipelineHandle RenderDevice::getGPUDrivenLightHdrPipelineHandle() const
	{
		return m_gpuDrivenLightHdrPipeline.isNull() ? m_lightPipeline : m_gpuDrivenLightHdrPipeline;
	}

	PipelineHandle RenderDevice::getGPUDrivenSkyboxPipelineHandle() const
	{
		return m_gpuDrivenSkyboxPipeline;
	}

	PipelineHandle RenderDevice::getBloomPrefilterPipelineHandle() const
	{
		return m_bloomPrefilterPipeline;
	}

	PipelineHandle RenderDevice::getBloomDownsamplePipelineHandle() const
	{
		return m_bloomDownsamplePipeline;
	}

	PipelineHandle RenderDevice::getFinalColorPipelineHandle() const
	{
		return m_finalColorPipeline;
	}

	PipelineHandle RenderDevice::getVelocityPipelineHandle() const
	{
		return m_velocityPipeline;
	}

	PipelineHandle RenderDevice::getTAAResolvePipelineHandle() const
	{
		return m_taaResolvePipeline;
	}

	PipelineHandle RenderDevice::getDepthPrepassOpaquePipelineHandle() const
	{
		return m_depthPrepassOpaquePipeline;
	}

	PipelineHandle RenderDevice::getDepthPrepassAlphaTestPipelineHandle() const
	{
		return m_depthPrepassAlphaTestPipeline;
	}

	PipelineHandle RenderDevice::getDepthPrepassOpaqueMDIPipelineHandle() const
	{
		return m_depthPrepassOpaqueMDIPipeline;
	}

	PipelineHandle RenderDevice::getDepthPrepassAlphaTestMDIPipelineHandle() const
	{
		return m_depthPrepassAlphaTestMDIPipeline;
	}

	PipelineHandle RenderDevice::getGBufferOpaquePipelineHandle() const
	{
		return m_gbufferOpaquePipeline;
	}

	PipelineHandle RenderDevice::getGBufferAlphaTestPipelineHandle() const
	{
		return m_gbufferAlphaTestPipeline;
	}

	PipelineHandle RenderDevice::getGBufferOpaqueMDIPipelineHandle() const
	{
		return m_gbufferOpaqueMDIPipeline;
	}

	PipelineHandle RenderDevice::getGBufferAlphaTestMDIPipelineHandle() const
	{
		return m_gbufferAlphaTestMDIPipeline;
	}

	PipelineHandle RenderDevice::getForwardPipelineHandle() const
	{
		return m_forwardPipeline;
	}

	PipelineHandle RenderDevice::getForwardMDIPipelineHandle() const
	{
		return m_forwardMDIPipeline;
	}

	PipelineHandle RenderDevice::getShadowPipelineHandle() const
	{
		return m_shadowPipeline;
	}

	PipelineHandle RenderDevice::getDebugPipelineHandle() const
	{
		return m_debugPipeline;
	}

	PipelineHandle RenderDevice::getGPUCullingDebugPipelineHandle() const
	{
		return m_gpuCullingDebugPipeline;
	}

	PipelineHandle RenderDevice::getCSMShadowPipelineHandle() const
	{
		return m_csmShadowPipeline.isNull() ? m_shadowPipeline : m_csmShadowPipeline;
	}

	PipelineHandle RenderDevice::getCSMShadowOpaquePipelineHandle() const
	{
		return m_csmShadowOpaquePipeline.isNull() ? getCSMShadowPipelineHandle() : m_csmShadowOpaquePipeline;
	}

	PipelineHandle RenderDevice::getShadowCullingPipelineHandle() const
	{
		return m_shadowCullingPipeline;
	}

	PipelineHandle RenderDevice::getGPUCullingPipelineHandle() const
	{
		return m_gpuCullingPipeline;
	}

	void RenderDevice::updateGPUCullingDepthPyramidArgumentTable(uint32_t frameIndex,
	                                                             const rhi::TextureViewHandle* mipViews,
	                                                             uint32_t mipCount)
	{
		if (frameIndex >= m_device.gpuCullingArgumentTables.size()
			|| m_device.gpuCullingArgumentTables[frameIndex].isNull()
			|| mipViews == nullptr || mipCount == 0)
		{
			return;
		}

		std::array<rhi::ArgumentWrite, shaderio::LDepthPyramidMaxMips> writes{};
		for (uint32_t i = 0; i < static_cast<uint32_t>(writes.size()); ++i)
		{
			writes[i] = rhi::ArgumentWrite{
				.binding = 5,
				.arrayElement = i,
				.type = rhi::ArgumentType::sampledTexture,
				.textureView = mipViews[std::min(i, mipCount - 1u)],
				.accessIntent = rhi::ArgumentAccessIntent::readWrite,
			};
		}
		m_device.device->updateArgumentTable(m_device.gpuCullingArgumentTables[frameIndex], writes);
	}
	uint32_t RenderDevice::getShadowCullingMeshCapacity(uint32_t frameIndex) const
	{
		if (frameIndex >= m_perFrame.frameUserData.size())
		{
			return 0;
		}
		return m_perFrame.frameUserData[frameIndex].shadowCullingMeshCapacity;
	}

	rhi::TextureHandle RenderDevice::getCurrentSwapchainTextureHandle() const
	{
		if (m_swapchainDependent.swapchain == nullptr || !m_swapchainDependent.hasAcquiredImage)
		{
			return {};
		}
		return m_swapchainDependent.swapchain->currentTexture();
	}

	rhi::TextureViewHandle RenderDevice::getOrRegisterSwapchainViewHandle(uint32_t idx) const
	{
		return m_swapchainDependent.swapchain != nullptr
			? m_swapchainDependent.swapchain->textureView(idx)
			: rhi::TextureViewHandle{};
	}
	rhi::TextureViewHandle RenderDevice::getOutputTextureView() const
	{
		return m_swapchainDependent.sceneResources.getOutputTextureView();
	}

	rhi::TextureViewHandle RenderDevice::getShadowMapView() const
	{
		return m_csmCascadeArrayViewHandle;
	}

	shaderio::ShadowUniforms* RenderDevice::getShadowUniformsData()
	{
		return m_csmShadowResources.getShadowUniformsData();
	}

	RuntimeProfileSnapshot RenderDevice::getRuntimeProfileSnapshot() const
	{
		RuntimeProfileSnapshot snapshot{};
		static constexpr size_t kMaxReasonableProfilePassCount = 256;
		const size_t safePassCount = std::min({
			m_passGpuProfile.passNames.size(),
			m_passGpuProfile.latestCpuPassDurationsMs.size(),
			m_passGpuProfile.latestPassDurationsMs.size(),
			kMaxReasonableProfilePassCount,
		});

		snapshot.passNames.assign(m_passGpuProfile.passNames.begin(),
		                          m_passGpuProfile.passNames.begin() + static_cast<ptrdiff_t>(safePassCount));
		snapshot.cpuPassDurationsMs.assign(m_passGpuProfile.latestCpuPassDurationsMs.begin(),
		                                   m_passGpuProfile.latestCpuPassDurationsMs.begin() + static_cast<ptrdiff_t>(
			                                   safePassCount));
		snapshot.gpuPassDurationsMs.assign(m_passGpuProfile.latestPassDurationsMs.begin(),
		                                   m_passGpuProfile.latestPassDurationsMs.begin() + static_cast<ptrdiff_t>(
			                                   safePassCount));
		snapshot.gpuValid = m_passGpuProfile.latestValid;
		return snapshot;
	}

	void RenderDevice::beginUiFrame()
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.BeginUIFrame");
		m_imguiRenderer.newFrame();
	}

	bool RenderDevice::renderWithPassExecutor(
		const RenderParams& params,
		PassExecutor& passExecutor,
		const FrameSlotReadyCallback& onFrameSlotReady)
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.RenderWithPassExecutor");
		{
			demo::profiling::ScopedCpuRange rendererPreRecordRange("RendererPreRecord");

			{
				demo::profiling::ScopedCpuRange profileSetupRange("RendererPreRecord.ProfileSetup");
				if (m_passGpuProfile.passNames.size() != passExecutor.getPassCount())
				{
					createPassGpuProfileResources(passExecutor);
				}
				else
				{
					bool needsProfileRebuild = false;
					for (size_t passIndex = 0; passIndex < passExecutor.getPassCount(); ++passIndex)
					{
						const PassNode* pass = passExecutor.getPass(passIndex);
						const char* passName = pass != nullptr ? pass->getName() : "Unknown";
						if (m_passGpuProfile.passNames[passIndex] != passName)
						{
							needsProfileRebuild = true;
							break;
						}
					}
					if (needsProfileRebuild)
					{
						createPassGpuProfileResources(passExecutor);
					}
				}
			}

			{
				demo::profiling::ScopedCpuRange resizeCheckRange("RendererPreRecord.ResizeCheck");
				if (params.viewportSize.width > 0 && params.viewportSize.height > 0
					&& (params.viewportSize.width != m_swapchainDependent.viewportSize.width
						|| params.viewportSize.height != m_swapchainDependent.viewportSize.height))
				{
					resize(params.viewportSize);
				}
			}

			if (!prepareFrameResources())
				return false;

			const uint32_t preparedFrameIndex = m_perFrame.frameScheduler.currentFrameIndex();
			ASSERT(preparedFrameIndex < m_perFrame.frameUserData.size(),
			       "Prepared frame index must map to frame user data");
			if (onFrameSlotReady)
			{
				demo::profiling::ScopedCpuRange frameSlotReadyRange(
					"RendererPreRecord.FrameSlotReadyCallback");
				onFrameSlotReady(preparedFrameIndex);
				ASSERT(m_perFrame.frameScheduler.currentFrameIndex() == preparedFrameIndex,
				       "Frame-slot callback must not advance the frame ring");
			}

			{
				demo::profiling::ScopedCpuRange cacheStatsRange("RendererPreRecord.CacheGPUCullingStats");
				cacheGPUCullingStats(preparedFrameIndex,
				                     params.debugOptions.showGPUCullingOverlay);
			}
		}

		rhi::CommandBuffer* cmdBuffer = nullptr;
		{
			demo::profiling::ScopedCpuRange recordCommandBufferRange("RecordCommandBuffer");
			cmdBuffer = &beginCommandRecording();
			ASSERT(cmdBuffer != nullptr, "RenderDevice::renderWithPassExecutor requires a command buffer");
			drawFrame(*cmdBuffer, params, passExecutor);
		}
		ASSERT(cmdBuffer != nullptr, "RenderDevice::renderWithPassExecutor requires a command buffer");
		endFrame(*cmdBuffer);
		return true;
	}

	// Pass execution wrappers (used by PassNode implementations)
	void RenderDevice::executeImGuiPass(rhi::CommandBuffer& cmdBuffer, const RenderParams& params)
	{
		if (!params.renderUi)
		{
			if (params.recordUi)
			{
				params.recordUi();
			}
			return;
		}

		if (params.debugOptions.showViewportAxis && params.cameraUniforms != nullptr)
		{
			ui::DrawAxisInRect(params.viewportImageRect, params.cameraUniforms->view);
		}

		if (params.debugOptions.showGPUCullingOverlay || params.debugOptions.showPassGpuProfile)
		{
			drawGPUInfoOverlay(params);
		}

		if (params.recordUi)
		{
			params.recordUi();
		}

		rhi::TextureHandle targetHandle;
		rhi::TextureViewHandle targetView;
		if (m_swapchainDependent.swapchain && m_swapchainDependent.swapchain->frameGenerationActive())
		{
			// FG: draw ImGui into the screen-space overlay (never interpolated); the
			// present thread alpha-blends it onto each drawable after the copy.
			targetHandle = m_swapchainDependent.swapchain->frameGenerationUiOverlayTexture();
			targetView = m_swapchainDependent.swapchain->frameGenerationUiOverlayView();
			if (!targetHandle.isNull())
			{
				const rhi::TextureSubresourceRange range{rhi::TextureAspect::color, 0, 1, 0, 1};
				const rhi::TextureBarrier toClear{.texture = targetHandle, .before = rhi::ResourceState::General, .after = rhi::ResourceState::General, .range = range};
				cmdBuffer.resourceBarrier(std::span{&toClear, 1}, {});
				cmdBuffer.clearColorTexture(targetHandle, range, rhi::ClearColorValue{0.0f, 0.0f, 0.0f, 0.0f});
			}
		}
		else
		{
			targetHandle = getCurrentSwapchainTextureHandle();
			const uint32_t imageIndex = m_swapchainDependent.currentImageIndex;
			targetView = getOrRegisterSwapchainViewHandle(imageIndex);
		}
		if (targetHandle.isNull() || targetView.isNull())
		{
			return;
		}
		m_imguiRenderer.render(
			cmdBuffer,
			targetHandle,
			targetView,
			m_swapchainDependent.windowSize,
			m_perFrame.frameScheduler.currentFrameIndex());
	}
	void RenderDevice::createFrameSubmission(uint32_t numFrames)
	{
		m_perFrame.frameScheduler.init(*m_device.device, numFrames);
		m_perFrame.uploadManager.init(*m_device.device, numFrames);

		m_perFrame.frameUserData.resize(numFrames);
		m_frameSlotSubmissions.assign(numFrames, rhi::SubmissionToken{});
		for (auto& frameUserData : m_perFrame.frameUserData)
		{
			frameUserData.transientAllocator.init(*m_device.device, kPerFrameTransientAllocatorSize);
			frameUserData.lightingBuffer = m_device.device->createBuffer(rhi::BufferDesc{
				.size = sizeof(shaderio::LightingUniforms),
				.usage = rhi::BufferUsageFlags::uniform,
				.memoryUsage = rhi::MemoryUsage::cpuToGpu,
				.debugName = "lightingBuffer",
			});
			frameUserData.lightCullingBuffer = m_device.device->createBuffer(rhi::BufferDesc{
				.size = sizeof(shaderio::LightCullingUniforms),
				.usage = rhi::BufferUsageFlags::uniform,
				.memoryUsage = rhi::MemoryUsage::cpuToGpu,
				.debugName = "lightCullingBuffer",
			});
			frameUserData.gpuCullingUniformBuffer = m_device.device->createBuffer(rhi::BufferDesc{
				.size = sizeof(shaderio::GPUCullingUniforms),
				.usage = rhi::BufferUsageFlags::uniform,
				.memoryUsage = rhi::MemoryUsage::cpuToGpu,
				.debugName = "gpuCullingUniformBuffer",
			});

			// Wave 8: mirror the per-frame UBO buffers (and the stable transient allocator
			// buffer) as RHI BufferHandles for ArgumentWrite-based bind-group updates.
			// Now that the buffer members are rhi::BufferHandle directly, RHI handles are the
			// same object — assign directly.
			frameUserData.lightingBufferRHI = frameUserData.lightingBuffer;
			frameUserData.lightCullingBufferRHI = frameUserData.lightCullingBuffer;
			frameUserData.gpuCullingUniformBufferRHI = frameUserData.gpuCullingUniformBuffer;
			frameUserData.transientBufferRHI = frameUserData.transientAllocator.getBufferHandle();
		}

		m_perFrame.frameCounter = 1;
	}

	bool RenderDevice::prepareFrameResources()
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.PrepareFrameResources");
		demo::profiling::ScopedCpuRange prepareFrameRange("RendererPreRecord.PrepareFrameResources");

		{
			demo::profiling::ScopedCpuRange rebuildSwapchainRange(
				"PrepareFrameResources.RebuildSwapchainDependentResources");
			rebuildSwapchainDependentResources();
		}

		ASSERT(m_perFrame.frameScheduler.frameCount() != 0,
		       "Per-frame FrameScheduler must be initialized");

		{
			demo::profiling::ScopedCpuRange beginFrameRange(
				"PrepareFrameResources.BeginFrame");
			m_perFrame.activeCommandBuffer =
				&m_perFrame.frameScheduler.beginFrame();
		}

		const uint32_t currentFrameIndex = m_perFrame.frameScheduler.currentFrameIndex();
		ASSERT(currentFrameIndex < m_perFrame.frameUserData.size(), "Current frame index must map to frame user data");
		{
			demo::profiling::ScopedCpuRange syncMaterialRange("PrepareFrameResources.SyncMaterialArgumentTable");
			syncMaterialArgumentTable(currentFrameIndex);
		}

		{
			demo::profiling::ScopedCpuRange flushUploadsRange("PrepareFrameResources.FlushPendingUploads");
			flushPendingUploadCommands(false);
		}
		auto& frameUserData = m_perFrame.frameUserData[currentFrameIndex];
		{
			demo::profiling::ScopedCpuRange resolveProfileRange("PrepareFrameResources.ResolvePassGpuProfileResults");
			resolvePassGpuProfileResults(currentFrameIndex);
		}
		{
			demo::profiling::ScopedCpuRange resetTransientRange("PrepareFrameResources.ResetTransientAllocator");
			frameUserData.transientAllocator.reset();
			// This frame index's fence has been waited on, so last cycle's temporary bind
			// groups are idle and safe to recycle before new ones are created this frame.
			for (const rhi::ArgumentTableHandle handle : frameUserData.transientArgumentTables)
			{
				destroyArgumentTable(handle);
			}
			frameUserData.transientArgumentTables.clear();
		}
		m_swapchainDependent.hasAcquiredImage = false;

		return true;
	}

	bool RenderDevice::acquireSwapchainImageForPresent()
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.AcquireSwapchainImage");
		ASSERT(m_swapchainDependent.swapchain != nullptr,
		       "Swapchain must exist before late acquire");

		m_swapchainDependent.hasAcquiredImage = false;
		m_swapchainDependent.acquireWaitPoint = {};
		m_swapchainDependent.renderCompleteSignal = {};

		const rhi::AcquireResult acquireResult =
			m_swapchainDependent.swapchain->acquireNextImage();
		if (acquireResult.status == rhi::AcquireResult::Status::outOfDate
			|| acquireResult.status == rhi::AcquireResult::Status::notReady)
		{
			if (m_swapchainDependent.swapchain->needsRebuild())
				m_swapchainDependent.swapchain->requestRebuild();
			return false;
		}

		m_swapchainDependent.currentImageIndex = acquireResult.imageIndex;
		m_swapchainDependent.acquireWaitPoint = acquireResult.waitPoint;
		m_swapchainDependent.renderCompleteSignal = acquireResult.signalPoint;
		if (m_swapchainDependent.currentImageIndex
			>= m_swapchainDependent.imageStates.size())
		{
			m_swapchainDependent.imageStates.resize(
				m_swapchainDependent.currentImageIndex + 1u,
				rhi::ResourceState::Undefined);
		}

		m_swapchainDependent.hasAcquiredImage = true;
		return true;
	}
	void RenderDevice::createIBLResources(rhi::CommandBuffer& cmd)
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.CreateIBLResources");
		destroyIBLResources();

		m_device.iblEnvironmentPath = kDefaultIBLEnvironmentPath;
		m_device.iblUsingFallback = true;
		m_device.iblEnvironmentStatus = "Using flat ambient fallback";

		const std::filesystem::path environmentPath(kDefaultIBLEnvironmentPath);

		Ktx2Loader loader;
		Ktx2Loader::Ktx2Texture ktxTexture;
		LOGI("RenderDevice::createIBLResources: checking %s", environmentPath.string().c_str());
		if (!std::filesystem::exists(environmentPath))
		{
			m_device.iblEnvironmentStatus = "KTX2 environment not found: " + environmentPath.string();
			LOGW("%s", m_device.iblEnvironmentStatus.c_str());
			return;
		}
		if (!loader.load(environmentPath, ktxTexture))
		{
			m_device.iblEnvironmentStatus = "Failed to load KTX2 environment: " + loader.getLastError();
			LOGW("%s", m_device.iblEnvironmentStatus.c_str());
			return;
		}
		if (!m_device.device->isFormatSupported(ktxTexture.format, rhi::FormatFeatureFlag::sampledImage))
		{
			m_device.iblEnvironmentStatus = "Unsupported IBL KTX2 format: " + std::string(
				formatDisplayName(ktxTexture.format));
			LOGW("%s", m_device.iblEnvironmentStatus.c_str());
			return;
		}
		if (ktxTexture.width == 0 || ktxTexture.height == 0 || ktxTexture.data.empty())
		{
			m_device.iblEnvironmentStatus = "Invalid IBL KTX2 payload";
			LOGW("%s", m_device.iblEnvironmentStatus.c_str());
			return;
		}
		LOGI("RenderDevice::createIBLResources: loaded KTX2 payload");

		const uint32_t mipLevels = std::max(ktxTexture.mipLevels, 1u);

		// The equirect environment image itself is consumed by GPUDrivenRenderer's own IBL
		// split-sum pipeline (m_iblResources); RenderDevice only needs the KTX2 metadata below
		// for status reporting and the lighting mip-count uniform. No device-side image is kept.
		m_device.iblEnvironmentFormat = ktxTexture.format; // already rhi::TextureFormat post-02-02
		m_device.iblEnvironmentExtent = {ktxTexture.width, ktxTexture.height};
		m_device.iblEnvironmentMipCount = mipLevels;
		m_device.iblEnvironmentEstimatedBytes = static_cast<uint64_t>(ktxTexture.data.size());
		m_device.iblEnvironmentLoaded = true;
		m_device.iblUsingFallback = false;
		m_device.iblEnvironmentStatus = "Loaded equirect HDR KTX2";
		LOGI("Loaded IBL environment %s (%ux%u, %u mips, %s, %.2f MiB)",
		     environmentPath.string().c_str(),
		     ktxTexture.width,
		     ktxTexture.height,
		     mipLevels,
		     formatDisplayName(ktxTexture.format),
		     static_cast<double>(ktxTexture.data.size()) / (1024.0 * 1024.0));
	}

	void RenderDevice::destroyIBLResources()
	{
		m_device.iblEnvironmentFormat = rhi::TextureFormat::undefined;
		m_device.iblEnvironmentExtent = {};
		m_device.iblEnvironmentMipCount = 0;
		m_device.iblEnvironmentEstimatedBytes = 0;
		m_device.iblEnvironmentLoaded = false;
		m_device.iblUsingFallback = true;
	}

	void RenderDevice::updateLightingUniformBuffer(uint32_t frameIndex,
	                                               const shaderio::LightingUniforms& lightingUniforms)
	{
		if (frameIndex >= m_perFrame.frameUserData.size())
		{
			return;
		}

		PerFrameResources::FrameUserData& frameUserData = m_perFrame.frameUserData[frameIndex];
		writeHostVisibleBuffer(*m_device.device, frameUserData.lightingBuffer, &lightingUniforms,
		                       sizeof(lightingUniforms));
	}

	void RenderDevice::updateLightCullingUniformBuffer(uint32_t frameIndex,
	                                                   const shaderio::LightCullingUniforms& cullingUniforms)
	{
		if (frameIndex >= m_perFrame.frameUserData.size())
		{
			return;
		}

		PerFrameResources::FrameUserData& frameUserData = m_perFrame.frameUserData[frameIndex];
		writeHostVisibleBuffer(*m_device.device, frameUserData.lightCullingBuffer, &cullingUniforms,
		                       sizeof(cullingUniforms));
	}

	void RenderDevice::waitForAllFrameSlots()
	{
		if (m_perFrame.frameScheduler.frameCount() == 0)
		{
			return;
		}

		const uint32_t frameCount = m_perFrame.frameScheduler.frameCount();
		for (uint32_t i = 0; i < frameCount; ++i)
		{
			m_perFrame.frameScheduler.waitForFrame(i);
		}
	}

	void RenderDevice::requestOutputTextureDump(const char* path)
	{
		m_pendingFrameDumpPath = path != nullptr ? path : "";
	}

	void RenderDevice::requestOutputTextureHdrDump(const char* path)
	{
		m_pendingFrameHdrDumpPath = path != nullptr ? path : "";
	}

	bool RenderDevice::flushPendingOutputTextureHdrDump()
	{
		if (m_pendingFrameHdrDumpPath.empty())
		{
			return false;
		}

		// Linear source: the scene colour the final pass samples, *before* the display transform.
		const rhi::TextureHandle image = getSceneColorHdrImage();
		const rhi::TextureFormat format = getSceneColorHdrFormat();
		const rhi::Extent2D extent = getSceneExtent();
		if (image.isNull() || extent.width == 0u || extent.height == 0u)
		{
			LOGW("flushPendingOutputTextureHdrDump: scene colour image or extent unavailable");
			m_pendingFrameHdrDumpPath.clear();
			return false;
		}
		// Refuse anything but 16-bit float: writing half-decodable data from an 8-bit target would
		// silently produce a plausible-looking but wrong linear image.
		if (format != rhi::TextureFormat::rgba16Sfloat)
		{
			LOGW("flushPendingOutputTextureHdrDump: scene colour format is not rgba16Sfloat; "
			     "refusing to write a misleading linear dump");
			m_pendingFrameHdrDumpPath.clear();
			return false;
		}

		const uint32_t bytesPerPixel = 8u; // 4 channels x half
		const uint64_t rowPitch = static_cast<uint64_t>(extent.width) * bytesPerPixel;
		const uint64_t bufferBytes = rowPitch * extent.height;

		rhi::BufferHandle staging = m_device.device->createBuffer(rhi::BufferDesc{
			.size = bufferBytes,
			.usage = rhi::BufferUsageFlags::transferDst,
			.memoryUsage = rhi::MemoryUsage::gpuToCpu,
			.debugName = "dumpFrameHdrStaging",
		});
		if (staging.isNull())
		{
			LOGW("flushPendingOutputTextureHdrDump: staging buffer creation failed");
			m_pendingFrameHdrDumpPath.clear();
			return false;
		}

		const rhi::TextureSubresourceRange colorRange{
			.aspect = rhi::TextureAspect::color,
			.baseMipLevel = 0,
			.levelCount = 1,
			.baseArrayLayer = 0,
			.layerCount = 1,
		};
		m_perFrame.uploadManager.execute([&](rhi::CommandBuffer& cmd) {
			const std::array<rhi::TextureBarrier, 1> toTransferSrc{
				rhi::TextureBarrier{
					.texture = image,
					.before = rhi::ResourceState::ShaderRead,
					.after = rhi::ResourceState::TransferSrc,
					.range = colorRange,
				},
			};
			cmd.resourceBarrier(toTransferSrc, {});
			rhi::ComputeEncoder* copy = cmd.beginComputePass();
			copy->copyTextureToBuffer(rhi::BufferTextureCopyDesc{
				.buffer = staging,
				.bufferOffset = 0,
				.texture = image,
				.aspect = rhi::TextureAspect::color,
				.width = extent.width,
				.height = extent.height,
				.depth = 1u,
			});
			cmd.endEncoding();
			const std::array<rhi::TextureBarrier, 1> fromTransferSrc{
				rhi::TextureBarrier{
					.texture = image,
					.before = rhi::ResourceState::TransferSrc,
					.after = rhi::ResourceState::ShaderRead,
					.range = colorRange,
				},
			};
			cmd.resourceBarrier(fromTransferSrc, {});
		});

		// Wait on uploadManager's own graphics ring (which recorded the copy above),
		// not frameScheduler's ring, before mapping and destroying the staging buffer.
		m_perFrame.uploadManager.flush(true);

		const rhi::Result<rhi::MappedBufferRange> mapped =
			m_device.device->mapBufferRange(staging, rhi::BufferMapDesc{
				.offset = 0,
				.size = bufferBytes,
				.mode = rhi::BufferMapMode::read,
				.invalidateBeforeRead = true,
			});

		bool written = false;
		if (mapped.succeeded())
		{
			const auto decodeHalf = [](uint16_t h) -> float {
				const uint32_t sign = (h >> 15) & 0x1u;
				const uint32_t exp = (h >> 10) & 0x1fu;
				const uint32_t mant = h & 0x3ffu;
				float value;
				if (exp == 0u) value = std::ldexp(static_cast<float>(mant), -24);
				else if (exp == 31u) value = mant != 0u ? NAN : INFINITY;
				else value = std::ldexp(static_cast<float>(mant + 1024u), static_cast<int>(exp) - 25);
				return sign != 0u ? -value : value;
			};

			const auto* half = static_cast<const uint16_t*>(mapped.value.data);
			std::FILE* file = std::fopen(m_pendingFrameHdrDumpPath.c_str(), "wb");
			if (file != nullptr)
			{
				// PFM, little-endian, rows bottom-up as the format requires.
				std::fprintf(file, "PF\n%u %u\n-1.0\n", extent.width, extent.height);
				std::vector<float> row(static_cast<size_t>(extent.width) * 3u);
				for (uint32_t y = 0; y < extent.height; ++y)
				{
					const uint32_t srcY = extent.height - 1u - y;
					for (uint32_t x = 0; x < extent.width; ++x)
					{
						const uint64_t src = (static_cast<uint64_t>(srcY) * extent.width + x) * 4u;
						const float r = decodeHalf(half[src + 0u]);
						const float g = decodeHalf(half[src + 1u]);
						const float b = decodeHalf(half[src + 2u]);
						row[x * 3u + 0u] = std::isfinite(r) ? r : 0.0f;
						row[x * 3u + 1u] = std::isfinite(g) ? g : 0.0f;
						row[x * 3u + 2u] = std::isfinite(b) ? b : 0.0f;
					}
					written = std::fwrite(row.data(), sizeof(float), row.size(), file) == row.size();
					if (!written)
					{
						break;
					}
				}
				std::fclose(file);
			}
			m_device.device->unmapBuffer(staging);
		}
		else
		{
			LOGW("flushPendingOutputTextureHdrDump: staging map failed");
		}

		m_device.device->destroyBuffer(staging);
		if (!written)
		{
			LOGW("flushPendingOutputTextureHdrDump: write failed for %s",
			     m_pendingFrameHdrDumpPath.c_str());
		}
		m_pendingFrameHdrDumpPath.clear();
		return written;
	}

	bool RenderDevice::flushPendingOutputTextureDump()
	{
		if (m_pendingFrameDumpPath.empty())
		{
			return false;
		}

		// The swapchain image is colorAttachment|transferDst only, so it cannot be a copy source.
		// The final-color output texture carries transferSrc and holds exactly the presented pixels.
		const rhi::TextureHandle outputImage = getOutputTextureImage();
		const rhi::Extent2D extent = getSceneExtent();
		if (outputImage.isNull() || extent.width == 0u || extent.height == 0u)
		{
			LOGW("flushPendingOutputTextureDump: output texture or extent unavailable");
			m_pendingFrameDumpPath.clear();
			return false;
		}

		const uint32_t bytesPerPixel = 4u;
		const uint64_t rowPitch = static_cast<uint64_t>(extent.width) * bytesPerPixel;
		const uint64_t bufferBytes = rowPitch * extent.height;
		const bool sourceIsBgra = getOutputTextureFormat() == rhi::TextureFormat::bgra8Unorm;

		rhi::BufferHandle staging = m_device.device->createBuffer(rhi::BufferDesc{
			.size = bufferBytes,
			.usage = rhi::BufferUsageFlags::transferDst,
			.memoryUsage = rhi::MemoryUsage::gpuToCpu,
			.debugName = "dumpFrameStaging",
		});
		if (staging.isNull())
		{
			LOGW("flushPendingOutputTextureDump: staging buffer creation failed");
			m_pendingFrameDumpPath.clear();
			return false;
		}

		// Recorded on the upload manager's own graphics submission, which waits for its slot
		// before reusing it. That keeps this copy off the frame ring entirely, so it cannot
		// collide with the frame that is currently in flight.
		m_perFrame.uploadManager.execute([&](rhi::CommandBuffer& cmd) {
			const std::array<rhi::TextureBarrier, 1> toTransferSrc{
				rhi::TextureBarrier{
					.texture = outputImage,
					.before = rhi::ResourceState::ColorAttachment,
					.after = rhi::ResourceState::TransferSrc,
				},
			};
			cmd.resourceBarrier(toTransferSrc, {});
			rhi::ComputeEncoder* copy = cmd.beginComputePass();
			copy->copyTextureToBuffer(rhi::BufferTextureCopyDesc{
				.buffer = staging,
				.bufferOffset = 0,
				.texture = outputImage,
				.aspect = rhi::TextureAspect::color,
				.width = extent.width,
				.height = extent.height,
				.depth = 1u,
			});
			cmd.endEncoding();
		});

		// execute() submits on the upload manager's own token (outside frameScheduler's ring), so
		// waitForAllFrames() alone did not wait for the copy submission to finish — causing torn/
		// black top scanlines in PNG dumps when the CPU mapped staging ahead of the GPU blit.
		m_device.device->waitIdle();

		const rhi::Result<rhi::MappedBufferRange> mapped =
			m_device.device->mapBufferRange(staging, rhi::BufferMapDesc{
				.offset = 0,
				.size = bufferBytes,
				.mode = rhi::BufferMapMode::read,
				.invalidateBeforeRead = true,
			});

		bool written = false;
		if (mapped.succeeded())
		{
			const auto* source = static_cast<const uint8_t*>(mapped.value.data);
			std::vector<uint8_t> rgba(static_cast<size_t>(bufferBytes));
			for (uint64_t index = 0; index < bufferBytes; index += bytesPerPixel)
			{
				// BGRA -> RGBA so the PNG matches what a screenshot tool would show.
				rgba[index + 0u] = sourceIsBgra ? source[index + 2u] : source[index + 0u];
				rgba[index + 1u] = source[index + 1u];
				rgba[index + 2u] = sourceIsBgra ? source[index + 0u] : source[index + 2u];
				rgba[index + 3u] = source[index + 3u];
			}
			m_device.device->unmapBuffer(staging);
			written = stbi_write_png(m_pendingFrameDumpPath.c_str(),
			                         static_cast<int>(extent.width),
			                         static_cast<int>(extent.height),
			                         static_cast<int>(bytesPerPixel),
			                         rgba.data(),
			                         static_cast<int>(rowPitch)) != 0;
		}
		else
		{
			LOGW("flushPendingOutputTextureDump: staging map failed");
		}

		m_device.device->destroyBuffer(staging);
		if (written)
		{
			LOGI("flushPendingOutputTextureDump: wrote %s (%ux%u, %s)",
			     m_pendingFrameDumpPath.c_str(), extent.width, extent.height,
			     sourceIsBgra ? "BGRA->RGBA" : "RGBA");
		}
		else
		{
			LOGW("flushPendingOutputTextureDump: PNG write failed for %s", m_pendingFrameDumpPath.c_str());
		}
		m_pendingFrameDumpPath.clear();
		return written;
	}

	// Only the GPU-written counters need a per-frame reset. The indirect command range
	// does not: every command a counted draw can reach is rewritten by this frame's
	// culling dispatch (a tombstone when culled, the compacted command when visible) or by
	// the transparent visibility patch, and draws are gated by the reset counters. Metal's
	// ICB builder additionally zeroes every command beyond the GPU count while it copies
	// the arguments into the prepared command buffer, so the count-buffer indirection that
	// Metal lacks never exposes a stale command. Filling the whole bounded indirect range
	// each frame was a carry-over from before that path existed.
	static void recordGPUCullingCounterReset(rhi::CommandBuffer& cmdBuffer,
	                                         rhi::BufferHandle statsBuffer,
	                                         rhi::BufferHandle drawCountBuffer)
	{
		if (drawCountBuffer.isNull())
		{
			return;
		}

		// A recycled frame slot can still be read by a later submission's previous-frame
		// depth bootstrap even after this slot's own completion signal has fired. Keep
		// the reset on the GPU queue and order it after every old compute/indirect read.
		cmdBuffer.barrier(rhi::StageFlags::compute | rhi::StageFlags::commandInput,
		                  rhi::StageFlags::transfer,
		                  rhi::HazardFlags::readBeforeWrite);

		rhi::ComputeEncoder* clear = cmdBuffer.beginComputePass();
		clear->fillBuffer(drawCountBuffer, 0, sizeof(shaderio::GPUCullDrawCounts), 0u);
		if (!statsBuffer.isNull())
		{
			clear->fillBuffer(statsBuffer, 0, sizeof(shaderio::GPUCullStats), 0u);
		}
		cmdBuffer.endEncoding();

		// Culling atomically accumulates into the reset counters. commandInput is also
		// covered so zero-object frames can consume the cleared indirect counts without
		// relying on a culling dispatch to provide an incidental barrier.
		cmdBuffer.barrier(rhi::StageFlags::transfer,
		                  rhi::StageFlags::compute | rhi::StageFlags::commandInput,
		                  rhi::HazardFlags::bufferWrites
			                  | rhi::HazardFlags::storageBufferReadWrite
			                  | rhi::HazardFlags::drawArguments);
	}

	void RenderDevice::ensureGPUCullingBuffers(PerFrameResources::FrameUserData& frameUserData,
	                                           uint32_t requiredMeshCount)
	{
		const uint32_t requiredCapacity = std::max(requiredMeshCount, 1u);
		if (frameUserData.gpuCullingMeshCapacity >= requiredCapacity)
		{
			return;
		}

		if (!frameUserData.gpuCullingObjectBuffer.isNull() || !frameUserData.gpuCullingIndirectBuffer.isNull()
			|| !frameUserData.gpuCullingDrawCountBuffer.isNull()
			|| !frameUserData.gpuCullingStatsBuffer.isNull() || !frameUserData.gpuCullingResultBuffer.isNull()
			|| !frameUserData.gpuCullingStatsStaging.isNull() || !frameUserData.gpuCullingDrawCountStaging.isNull()
			|| !frameUserData.gpuCullingResultStaging.isNull())
		{
			// These per-frame buffers are consumed by submitted graphics work and some
			// passes read the previous frame's culling outputs. When scene switches force
			// a capacity jump, retire the whole frame ring before destroying buffers.
			waitForAllFrameSlots();
		}
		if (!frameUserData.gpuCullingObjectBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.gpuCullingObjectBuffer);
		if (!frameUserData.gpuCullingIndirectBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.gpuCullingIndirectBuffer);
		if (!frameUserData.gpuCullingDrawCountBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.gpuCullingDrawCountBuffer);
		if (!frameUserData.gpuCullingStatsBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.gpuCullingStatsBuffer);
		if (!frameUserData.gpuCullingResultBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.gpuCullingResultBuffer);
		if (!frameUserData.gpuCullingStatsStaging.isNull()) m_device.device->destroyBuffer(frameUserData.gpuCullingStatsStaging);
		if (!frameUserData.gpuCullingDrawCountStaging.isNull()) m_device.device->destroyBuffer(frameUserData.gpuCullingDrawCountStaging);
		if (!frameUserData.gpuCullingResultStaging.isNull()) m_device.device->destroyBuffer(frameUserData.gpuCullingResultStaging);

		frameUserData.gpuCullingObjectBuffer = m_device.device->createBuffer(rhi::BufferDesc{
			.size = sizeof(shaderio::GPUCullObject) * requiredCapacity,
			.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::shaderDeviceAddress,
			.memoryUsage = rhi::MemoryUsage::cpuToGpu,
			.allowGpuAddress = true,
			.debugName = "gpuCullingObjectBuffer",
		});
		frameUserData.gpuCullingIndirectBuffer = m_device.device->createBuffer(rhi::BufferDesc{
			.size = static_cast<uint64_t>(getGPUCullingIndirectCommandStride()) * requiredCapacity * 4u,
			.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::indirect
			       | rhi::BufferUsageFlags::transferDst
			       | rhi::BufferUsageFlags::shaderDeviceAddress,
			.memoryUsage = rhi::MemoryUsage::gpuOnly,
			.allowGpuAddress = true,
			.debugName = "gpuCullingIndirectBuffer",
		});
		frameUserData.gpuCullingDrawCountBuffer = m_device.device->createBuffer(rhi::BufferDesc{
			.size = sizeof(shaderio::GPUCullDrawCounts),
			.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::indirect
			       | rhi::BufferUsageFlags::transferDst | rhi::BufferUsageFlags::transferSrc
			       | rhi::BufferUsageFlags::shaderDeviceAddress,
			.memoryUsage = rhi::MemoryUsage::gpuOnly,
			.allowGpuAddress = true,
			.debugName = "gpuCullingDrawCountBuffer",
		});
		frameUserData.gpuCullingStatsBuffer = m_device.device->createBuffer(rhi::BufferDesc{
			.size = sizeof(shaderio::GPUCullStats),
			.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::transferDst
			       | rhi::BufferUsageFlags::transferSrc | rhi::BufferUsageFlags::shaderDeviceAddress,
			.memoryUsage = rhi::MemoryUsage::gpuOnly,
			.allowGpuAddress = true,
			.debugName = "gpuCullingStatsBuffer",
		});
		frameUserData.gpuCullingResultBuffer = m_device.device->createBuffer(rhi::BufferDesc{
			.size = sizeof(uint32_t) * requiredCapacity,
			.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::transferSrc
			       | rhi::BufferUsageFlags::shaderDeviceAddress,
			.memoryUsage = rhi::MemoryUsage::gpuOnly,
			.allowGpuAddress = true,
			.debugName = "gpuCullingResultBuffer",
		});
		// gpuToCpu staging: GPUDrivenCullingPass copies the device-local outputs here after culling.
		frameUserData.gpuCullingStatsStaging = m_device.device->createBuffer(rhi::BufferDesc{
			.size = sizeof(shaderio::GPUCullStats),
			.usage = rhi::BufferUsageFlags::transferDst,
			.memoryUsage = rhi::MemoryUsage::gpuToCpu,
			.debugName = "gpuCullingStatsStaging",
		});
		frameUserData.gpuCullingDrawCountStaging = m_device.device->createBuffer(rhi::BufferDesc{
			.size = sizeof(shaderio::GPUCullDrawCounts),
			.usage = rhi::BufferUsageFlags::transferDst,
			.memoryUsage = rhi::MemoryUsage::gpuToCpu,
			.debugName = "gpuCullingDrawCountStaging",
		});
		frameUserData.gpuCullingResultStaging = m_device.device->createBuffer(rhi::BufferDesc{
			.size = sizeof(uint32_t) * requiredCapacity,
			.usage = rhi::BufferUsageFlags::transferDst,
			.memoryUsage = rhi::MemoryUsage::gpuToCpu,
			.debugName = "gpuCullingResultStaging",
		});
		frameUserData.gpuCullingMeshCapacity = requiredCapacity;
		frameUserData.gpuCullingResults.resize(requiredCapacity, shaderio::LGPUCullResultVisible);
		frameUserData.gpuCullingScratchObjects.resize(requiredCapacity);

		frameUserData.gpuCullingIndirectBufferRHI = frameUserData.gpuCullingIndirectBuffer;
		frameUserData.gpuCullingDrawCountBufferRHI = frameUserData.gpuCullingDrawCountBuffer;
		frameUserData.gpuCullingObjectBufferRHI = frameUserData.gpuCullingObjectBuffer;
		frameUserData.gpuCullingStatsBufferRHI = frameUserData.gpuCullingStatsBuffer;
		frameUserData.gpuCullingResultBufferRHI = frameUserData.gpuCullingResultBuffer;
	}

	void RenderDevice::updateGPUCullingBuffers(uint32_t frameIndex, const RenderParams& params)
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.UpdateGPUCullingBuffers");
		if (frameIndex >= m_perFrame.frameUserData.size())
		{
			return;
		}

		PerFrameResources::FrameUserData& frameUserData = m_perFrame.frameUserData[frameIndex];
		const bool useExternalPersistentObjects =
			params.gpuDrivenSceneView != nullptr
			&& params.gpuDrivenSceneView->usePersistentCullingObjects
			&& params.gpuDrivenSceneView->gpuCullObjectBuffer.isValid()
			&& params.gpuDrivenSceneView->objectCount > 0;
		const uint32_t objectCount = useExternalPersistentObjects
			                             ? params.gpuDrivenSceneView->objectCount
			                             : (params.gltfModel != nullptr
				                                ? static_cast<uint32_t>(params.gltfModel->meshes.size())
				                                : 0u);

		ensureGPUCullingBuffers(frameUserData, objectCount);

		if (frameUserData.gpuCullingObjectBuffer.isNull()
			|| frameUserData.gpuCullingIndirectBuffer.isNull()
			|| frameUserData.gpuCullingDrawCountBuffer.isNull()
			|| frameUserData.gpuCullingStatsBuffer.isNull())
		{
			return;
		}

		frameUserData.useExternalGPUCullingObjectBuffer = useExternalPersistentObjects;
		// The external culling buffers are owned RHI handles published by
		// GPUSceneRegistry / GPUMeshletBuffer; mirror them directly each frame.
		frameUserData.externalGPUCullingObjectBufferRHI =
			useExternalPersistentObjects
				? params.gpuDrivenSceneView->gpuCullObjectBuffer
				: rhi::BufferHandle{};
		frameUserData.externalGPUCullingMeshletBufferRHI =
			useExternalPersistentObjects
				? params.gpuDrivenSceneView->gpuCullMeshletBuffer
				: rhi::BufferHandle{};
		frameUserData.externalGPUCullingSceneObjectBufferRHI =
			useExternalPersistentObjects
				? params.gpuDrivenSceneView->gpuCullSceneObjectBuffer
				: rhi::BufferHandle{};
		frameUserData.externalGPUCullingObjectBufferAddress =
			useExternalPersistentObjects ? params.gpuDrivenSceneView->gpuCullObjectBufferAddress : rhi::GpuPtr{};
		frameUserData.useExternalGPUCullingMeshletData =
			useExternalPersistentObjects
			&& frameUserData.externalGPUCullingMeshletBufferRHI.isValid()
			&& frameUserData.externalGPUCullingSceneObjectBufferRHI.isValid();
		frameUserData.gpuCullingSourceModel = useExternalPersistentObjects ? nullptr : params.gltfModel;
		frameUserData.gpuCullingObjectCount = objectCount;
		m_externalGPUCullingOverlayObjects =
			useExternalPersistentObjects ? params.gpuDrivenSceneView->overlayObjects : nullptr;
		m_externalGPUCullingOverlayObjectCount =
			useExternalPersistentObjects ? params.gpuDrivenSceneView->overlayObjectCount : 0;
		updateGPUCullingArgumentTable(frameIndex);

		frameUserData.gpuCullingScratchObjects.resize(objectCount);
		auto& objects = frameUserData.gpuCullingScratchObjects;
		std::fill(objects.begin(), objects.end(), shaderio::GPUCullObject{});
		if (!useExternalPersistentObjects && params.gltfModel != nullptr)
		{
			for (uint32_t meshIndex = 0; meshIndex < objectCount; ++meshIndex)
			{
				const MeshRecord* meshRecord = m_meshPool.tryGet(params.gltfModel->meshes[meshIndex]);
				if (meshRecord == nullptr)
				{
					continue;
				}

				// Use pre-computed alphaMode from mesh
				uint32_t flags = shaderio::LGPUCullFlagFrustumCulling | shaderio::LGPUCullFlagOcclusionCulling;
				if (meshRecord->alphaMode == shaderio::LAlphaBlend)
				{
					flags = shaderio::LGPUCullFlagFrustumCulling | shaderio::LGPUCullFlagTransparent;
				}
				else if (meshRecord->alphaMode == shaderio::LAlphaMask)
				{
					flags |= shaderio::LGPUCullFlagAlphaMask;
				}

				objects[meshIndex] = shaderio::GPUCullObject{
					.sphereCenterRadius = glm::vec4(meshRecord->worldBoundsCenter, meshRecord->worldBoundsRadius),
					.indexCount = meshRecord->indexCount,
					.firstIndex = meshRecord->firstIndex,
					.vertexOffset = meshRecord->vertexOffset,
					.flags = flags,
				};
			}
		}

		if (!useExternalPersistentObjects && !objects.empty())
		{
			writeHostVisibleBuffer(*m_device.device, frameUserData.gpuCullingObjectBuffer, objects.data(),
			                       sizeof(shaderio::GPUCullObject) * objects.size());
		}



		const shaderio::GPUCullingUniforms uniforms = buildGPUCullingUniforms(params, objectCount);
		writeHostVisibleBuffer(*m_device.device, frameUserData.gpuCullingUniformBuffer, &uniforms, sizeof(uniforms));
	}

	void RenderDevice::ensureShadowCullingBuffers(PerFrameResources::FrameUserData& frameUserData,
	                                              uint32_t requiredMeshCount)
	{
		const uint32_t requiredCapacity = std::max(requiredMeshCount, 1u);
		if (frameUserData.shadowCullingMeshCapacity >= requiredCapacity)
		{
			return;
		}

		if (!frameUserData.shadowCullingObjectBuffer.isNull()
			|| !frameUserData.shadowCullingIndirectBuffer.isNull()
			|| !frameUserData.shadowCullingDrawDataBuffer.isNull())
		{
			// Mirror the GPU culling rule: shadow culling buffers participate in
			// submitted work across the frame ring, so expand them only after all
			// frame slots have retired.
			waitForAllFrameSlots();
		}
		if (!frameUserData.shadowCullingObjectBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.shadowCullingObjectBuffer);
		if (!frameUserData.shadowCullingIndirectBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.shadowCullingIndirectBuffer);
		if (!frameUserData.shadowCullingDrawDataBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.shadowCullingDrawDataBuffer);

		frameUserData.shadowCullingObjectBuffer = m_device.device->createBuffer(rhi::BufferDesc{
			.size = sizeof(shaderio::ShadowCullObject) * requiredCapacity,
			.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::shaderDeviceAddress,
			.memoryUsage = rhi::MemoryUsage::cpuToGpu,
			.allowGpuAddress = true,
			.debugName = "shadowCullingObjectBuffer",
		});
		frameUserData.shadowCullingIndirectBuffer = m_device.device->createBuffer(rhi::BufferDesc{
			.size = static_cast<uint64_t>(getGPUCullingIndirectCommandStride()) * requiredCapacity,
			.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::indirect
			       | rhi::BufferUsageFlags::transferDst
			       | rhi::BufferUsageFlags::shaderDeviceAddress,
			.memoryUsage = rhi::MemoryUsage::gpuOnly,
			.allowGpuAddress = true,
			.debugName = "shadowCullingIndirectBuffer",
		});
		frameUserData.shadowCullingDrawDataBuffer = m_device.device->createBuffer(rhi::BufferDesc{
			.size = sizeof(shaderio::DrawUniforms) * requiredCapacity,
			.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::shaderDeviceAddress,
			.memoryUsage = rhi::MemoryUsage::cpuToGpu,
			.allowGpuAddress = true,
			.debugName = "shadowCullingDrawDataBuffer",
		});
		frameUserData.shadowCullingMeshCapacity = requiredCapacity;
		frameUserData.shadowCullingScratchObjects.resize(requiredCapacity);
		frameUserData.shadowCullingScratchDrawData.resize(requiredCapacity);
		frameUserData.shadowCullingObjectBufferRHI = frameUserData.shadowCullingObjectBuffer;
		frameUserData.shadowCullingIndirectBufferRHI = frameUserData.shadowCullingIndirectBuffer;
		frameUserData.shadowCullingDrawDataBufferRHI = frameUserData.shadowCullingDrawDataBuffer;
		const uint32_t frameIndex = static_cast<uint32_t>(&frameUserData - m_perFrame.frameUserData.data());
		updateShadowCullingArgumentTable(frameIndex);
		updateShadowCullingDrawDataArgumentTable(frameIndex);
	}

	void RenderDevice::updateShadowCullingArgumentTable(uint32_t frameIndex)
	{
		if (frameIndex >= m_perFrame.frameUserData.size() || frameIndex >= m_device.shadowCullingArgumentTables.size()
			|| m_device.shadowCullingArgumentTables[frameIndex].isNull())
		{
			return;
		}

		PerFrameResources::FrameUserData& frameUserData = m_perFrame.frameUserData[frameIndex];
		if (frameUserData.shadowCullingObjectBufferRHI.isNull() || frameUserData.shadowCullingIndirectBufferRHI.
			isNull())
		{
			return;
		}

		const std::array<rhi::ArgumentWrite, 2> writes{
			{
				rhi::ArgumentWrite{
					.binding = 0, .type = rhi::ArgumentType::storageBuffer,
					.buffer = frameUserData.shadowCullingObjectBufferRHI
				},
				rhi::ArgumentWrite{
					.binding = 1, .type = rhi::ArgumentType::storageBuffer,
					.buffer = frameUserData.shadowCullingIndirectBufferRHI,
					.accessIntent = rhi::ArgumentAccessIntent::readWrite
				},
			}
		};
		m_device.device->updateArgumentTable(m_device.shadowCullingArgumentTables[frameIndex], writes);
	}

	void RenderDevice::updateShadowCullingDrawDataArgumentTable(uint32_t frameIndex)
	{
		if (frameIndex >= m_perFrame.frameUserData.size())
		{
			return;
		}

		PerFrameResources::FrameUserData& frameUserData = m_perFrame.frameUserData[frameIndex];
		rhi::BufferHandle drawDataBuffer = frameUserData.shadowCullingDrawDataBufferRHI;
		if (drawDataBuffer.isNull())
		{
			drawDataBuffer = frameUserData.transientBufferRHI;
		}
		if (drawDataBuffer.isNull())
		{
			return;
		}

		const rhi::ArgumentWrite drawDataWrite{
			.binding = shaderio::LBindDrawModelMdi,
			.type = rhi::ArgumentType::storageBuffer,
			.buffer = drawDataBuffer,
			.offset = 0,
			.size = 0,
		};
		for (uint32_t cascadeIndex = 0; cascadeIndex < shaderio::LCascadeCount; ++cascadeIndex)
		{
			const rhi::ArgumentTableHandle drawArgumentTableHandle = getCSMShadowMDIDrawArgumentTable(
				frameIndex, cascadeIndex);
			if (drawArgumentTableHandle.isNull())
			{
				continue;
			}
			updateArgumentTable(drawArgumentTableHandle, &drawDataWrite, 1);
		}
	}

	void RenderDevice::ensureGBufferMdiDrawDataBuffer(PerFrameResources::FrameUserData& frameUserData,
	                                                  uint32_t requiredDrawCount)
	{
		const uint32_t requiredCapacity = std::max(requiredDrawCount, 1u);
		if (frameUserData.gbufferMdiDrawCapacity >= requiredCapacity)
		{
			return;
		}

		const uint32_t frameIndex = static_cast<uint32_t>(&frameUserData - m_perFrame.frameUserData.data());
		ASSERT(m_perFrame.frameScheduler.frameCount() != 0
		       && frameIndex == m_perFrame.frameScheduler.currentFrameIndex(),
		       "GBuffer MDI draw-data growth must target the retired current frame slot");

		if (!frameUserData.gbufferMdiDrawDataBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.gbufferMdiDrawDataBuffer);
		frameUserData.gbufferMdiDrawDataBuffer = m_device.device->createBuffer(rhi::BufferDesc{
			.size = sizeof(shaderio::DrawUniforms) * requiredCapacity,
			.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::shaderDeviceAddress,
			.memoryUsage = rhi::MemoryUsage::cpuToGpu,
			.allowGpuAddress = true,
			.debugName = "gbufferMdiDrawDataBuffer",
		});
		frameUserData.gbufferMdiDrawCapacity = requiredCapacity;
		frameUserData.gbufferMdiDrawDataBufferRHI = frameUserData.gbufferMdiDrawDataBuffer;

		updateGBufferMdiDrawDataArgumentTable(frameIndex);
	}

	void RenderDevice::ensureMdiDrawDataBuffer(PerFrameResources::FrameUserData& frameUserData,
	                                           uint32_t requiredDrawCount)
	{
		const uint32_t requiredCapacity = std::max(requiredDrawCount, 1u);
		if (frameUserData.mdiDrawCapacity >= requiredCapacity)
		{
			return;
		}

		const uint32_t frameIndex = static_cast<uint32_t>(&frameUserData - m_perFrame.frameUserData.data());
		ASSERT(m_perFrame.frameScheduler.frameCount() != 0
		       && frameIndex == m_perFrame.frameScheduler.currentFrameIndex(),
		       "MDI draw-data growth must target the retired current frame slot");

		if (!frameUserData.mdiDrawDataBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.mdiDrawDataBuffer);
		frameUserData.mdiDrawDataBuffer = m_device.device->createBuffer(rhi::BufferDesc{
			.size = sizeof(shaderio::DrawUniforms) * requiredCapacity,
			.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::shaderDeviceAddress,
			.memoryUsage = rhi::MemoryUsage::cpuToGpu,
			.allowGpuAddress = true,
			.debugName = "mdiDrawDataBuffer",
		});
		frameUserData.mdiDrawCapacity = requiredCapacity;
		frameUserData.mdiDrawDataBufferRHI = frameUserData.mdiDrawDataBuffer;

		updateMdiDrawDataArgumentTable(frameIndex);
	}

	void RenderDevice::ensureDepthMdiDrawDataBuffer(PerFrameResources::FrameUserData& frameUserData,
	                                                uint32_t requiredDrawCount)
	{
		const uint32_t requiredCapacity = std::max(requiredDrawCount, 1u);
		if (frameUserData.depthMdiDrawCapacity >= requiredCapacity)
		{
			return;
		}

		const uint32_t frameIndex = static_cast<uint32_t>(&frameUserData - m_perFrame.frameUserData.data());
		ASSERT(m_perFrame.frameScheduler.frameCount() != 0
		       && frameIndex == m_perFrame.frameScheduler.currentFrameIndex(),
		       "Depth MDI draw-data growth must target the retired current frame slot");

		if (!frameUserData.depthMdiDrawDataBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.depthMdiDrawDataBuffer);
		frameUserData.depthMdiDrawDataBuffer = m_device.device->createBuffer(rhi::BufferDesc{
			.size = sizeof(shaderio::DrawUniforms) * requiredCapacity,
			.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::shaderDeviceAddress,
			.memoryUsage = rhi::MemoryUsage::cpuToGpu,
			.allowGpuAddress = true,
			.debugName = "depthMdiDrawDataBuffer",
		});
		frameUserData.depthMdiDrawCapacity = requiredCapacity;
		frameUserData.depthMdiDrawDataBufferRHI = frameUserData.depthMdiDrawDataBuffer;

		updateDepthMdiDrawDataArgumentTable(frameIndex);
	}

	void RenderDevice::ensureGPUDrivenPersistentIndirectStreamBuffer(PerFrameResources::FrameUserData& frameUserData,
	                                                                 uint32_t requiredDrawCount)
	{
		const uint32_t requiredCapacity = std::max(requiredDrawCount, 1u);
		if (frameUserData.gpuDrivenPersistentIndirectStreamCapacity >= requiredCapacity)
		{
			return;
		}

		if (!frameUserData.gpuDrivenPersistentIndirectStreamBuffer.isNull())
		{
			waitForAllFrameSlots();
		}

		if (!frameUserData.gpuDrivenPersistentIndirectStreamBuffer.isNull()) m_device.device->destroyBuffer(frameUserData.gpuDrivenPersistentIndirectStreamBuffer);
		frameUserData.gpuDrivenPersistentIndirectStreamBuffer = m_device.device->createBuffer(rhi::BufferDesc{
			.size = static_cast<uint64_t>(getGPUCullingIndirectCommandStride()) * requiredCapacity,
			.usage = rhi::BufferUsageFlags::indirect | rhi::BufferUsageFlags::storage
			       | rhi::BufferUsageFlags::shaderDeviceAddress,
			.memoryUsage = rhi::MemoryUsage::gpuOnly,
			.allowGpuAddress = true,
			.debugName = "gpuDrivenPersistentIndirectStreamBuffer",
		});
		frameUserData.gpuDrivenPersistentIndirectStreamCapacity = requiredCapacity;
		frameUserData.gpuDrivenPersistentIndirectStreamBufferRHI = frameUserData.gpuDrivenPersistentIndirectStreamBuffer;
	}

	void RenderDevice::updateGBufferMdiDrawDataArgumentTable(uint32_t frameIndex)
	{
		if (frameIndex >= m_perFrame.frameUserData.size())
		{
			return;
		}

		PerFrameResources::FrameUserData& frameUserData = m_perFrame.frameUserData[frameIndex];
		if (frameUserData.gbufferMdiDrawDataBuffer.isNull())
		{
			return;
		}

		const rhi::ArgumentTableHandle drawArgumentTableHandle = getGBufferMDIDrawArgumentTable(frameIndex);
		if (drawArgumentTableHandle.isNull())
		{
			return;
		}

		const rhi::ArgumentWrite drawDataWrite{
			.binding = shaderio::LBindDrawModelMdi,
			.type = rhi::ArgumentType::storageBuffer,
			.buffer = frameUserData.gbufferMdiDrawDataBufferRHI,
			.offset = 0,
			.size = 0,
		};
		updateArgumentTable(drawArgumentTableHandle, &drawDataWrite, 1);
	}

	void RenderDevice::updateMdiDrawDataArgumentTable(uint32_t frameIndex)
	{
		if (frameIndex >= m_perFrame.frameUserData.size())
		{
			return;
		}

		PerFrameResources::FrameUserData& frameUserData = m_perFrame.frameUserData[frameIndex];
		if (frameUserData.mdiDrawDataBuffer.isNull())
		{
			return;
		}

		const rhi::ArgumentTableHandle drawArgumentTableHandle = getMDIDrawArgumentTable(frameIndex);
		if (drawArgumentTableHandle.isNull())
		{
			return;
		}

		const rhi::ArgumentWrite drawDataWrite{
			.binding = shaderio::LBindDrawModelMdi,
			.type = rhi::ArgumentType::storageBuffer,
			.buffer = frameUserData.mdiDrawDataBufferRHI,
			.offset = 0,
			.size = 0,
		};
		updateArgumentTable(drawArgumentTableHandle, &drawDataWrite, 1);
	}

	void RenderDevice::updateDepthMdiDrawDataArgumentTable(uint32_t frameIndex)
	{
		if (frameIndex >= m_perFrame.frameUserData.size())
		{
			return;
		}

		PerFrameResources::FrameUserData& frameUserData = m_perFrame.frameUserData[frameIndex];
		if (frameUserData.depthMdiDrawDataBuffer.isNull())
		{
			return;
		}

		const rhi::ArgumentTableHandle drawArgumentTableHandle = getDepthMDIDrawArgumentTable(frameIndex);
		if (drawArgumentTableHandle.isNull())
		{
			return;
		}

		const rhi::ArgumentWrite drawDataWrite{
			.binding = shaderio::LBindDrawModelMdi,
			.type = rhi::ArgumentType::storageBuffer,
			.buffer = frameUserData.depthMdiDrawDataBufferRHI,
			.offset = 0,
			.size = 0,
		};
		updateArgumentTable(drawArgumentTableHandle, &drawDataWrite, 1);
	}

	void RenderDevice::updateShadowCullingBuffers(uint32_t frameIndex, const RenderParams& params)
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.UpdateShadowCullingBuffers");
		struct ShadowCullingSource
		{
			const MeshHandle* meshHandles{nullptr};
			uint32_t meshHandleCount{0};
			const ShadowPackedMesh* shadowPackedMeshes{nullptr};
			uint32_t shadowPackedMeshCount{0};
		};

		if (frameIndex >= m_perFrame.frameUserData.size())
		{
			return;
		}

		PerFrameResources::FrameUserData& frameUserData = m_perFrame.frameUserData[frameIndex];
		ShadowCullingSource source{};
		if (params.gpuDrivenSceneView != nullptr)
		{
			if (params.gpuDrivenSceneView->meshHandles == nullptr || params.gpuDrivenSceneView->shadowPackedMeshes ==
				nullptr)
			{
				return;
			}

			source.meshHandles = params.gpuDrivenSceneView->meshHandles;
			source.meshHandleCount = params.gpuDrivenSceneView->meshHandleCount;
			source.shadowPackedMeshes = params.gpuDrivenSceneView->shadowPackedMeshes;
			source.shadowPackedMeshCount = params.gpuDrivenSceneView->shadowPackedMeshCount;
		}
		else if (params.gltfModel != nullptr)
		{
			source.meshHandles = params.gltfModel->meshes.data();
			source.meshHandleCount = static_cast<uint32_t>(params.gltfModel->meshes.size());
			source.shadowPackedMeshes = params.gltfModel->shadowPackedMeshes.data();
			source.shadowPackedMeshCount = static_cast<uint32_t>(params.gltfModel->shadowPackedMeshes.size());
		}

		const uint32_t objectCount = source.shadowPackedMeshCount;

		ensureShadowCullingBuffers(frameUserData, objectCount);

		if (frameUserData.shadowCullingObjectBuffer.isNull()
			|| frameUserData.shadowCullingDrawDataBuffer.isNull())
		{
			return;
		}

		if (objectCount == 0 || source.meshHandles == nullptr || source.shadowPackedMeshes == nullptr)
		{
			return;
		}

		frameUserData.shadowCullingScratchObjects.resize(objectCount);
		frameUserData.shadowCullingScratchDrawData.resize(objectCount);
		auto& objects = frameUserData.shadowCullingScratchObjects;
		auto& drawData = frameUserData.shadowCullingScratchDrawData;
		std::fill(objects.begin(), objects.end(), shaderio::ShadowCullObject{});
		std::fill(drawData.begin(), drawData.end(), shaderio::DrawUniforms{});

		for (uint32_t meshIndex = 0; meshIndex < objectCount; ++meshIndex)
		{
			const ShadowPackedMesh& packedMesh = source.shadowPackedMeshes[meshIndex];
			if (packedMesh.meshIndex >= source.meshHandleCount)
			{
				continue;
			}

			const MeshHandle meshHandle = source.meshHandles[packedMesh.meshIndex];
			const MeshRecord* meshRecord = nullptr;
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
			meshRecord = tryGetSceneTransactionMesh(meshHandle);
#endif
			if (meshRecord == nullptr) meshRecord = m_meshPool.tryGet(meshHandle);
			if (meshRecord == nullptr)
			{
				continue;
			}

			const glm::vec4 casterBounds = packedMesh.boundsSphere.w > 0.0f
				                               ? packedMesh.boundsSphere
				                               : glm::vec4(meshRecord->worldBoundsCenter,
				                                           meshRecord->worldBoundsRadius);
			objects[meshIndex] = shaderio::ShadowCullObject{
				.sphereCenterRadius = casterBounds,
				.indexCount = packedMesh.indexCount,
				.firstIndex = packedMesh.firstIndex,
				.vertexOffset = packedMesh.vertexOffset,
				.firstInstance = meshIndex,
			};
			drawData[meshIndex] = packedMesh.boundsSphere.w > 0.0f
				                      ? packedMesh.drawData
				                      : buildShadowDrawUniforms(*meshRecord);
		}

		if (objectCount > 0)
		{
			writeHostVisibleBuffer(*m_device.device, frameUserData.shadowCullingObjectBuffer, objects.data(),
			                       sizeof(shaderio::ShadowCullObject) * objectCount);
			writeHostVisibleBuffer(*m_device.device, frameUserData.shadowCullingDrawDataBuffer, drawData.data(),
			                       sizeof(shaderio::DrawUniforms) * objectCount);
		}
	}

	void RenderDevice::cacheGPUCullingStats(uint32_t frameIndex, bool readOverlayObjects)
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.CacheGPUCullingStats");
		if (frameIndex >= m_perFrame.frameUserData.size())
		{
			return;
		}

		// Read the most recently submitted slot, never the slot being recorded now. Its staging copy
		// was written by a submission that has been queued; it is only read once isComplete() reports
		// that submission finished. Non-blocking: a pending slot is a skipped read, not a wait.
		const uint32_t slotCount = m_perFrame.frameScheduler.frameCount();
		if (slotCount == 0 || frameIndex >= slotCount || frameIndex >= m_frameSlotSubmissions.size())
		{
			return;
		}
		const uint32_t readSlot = (frameIndex + slotCount - 1u) % slotCount;
		const rhi::SubmissionToken readToken = m_frameSlotSubmissions[readSlot];
		if (!readToken.isValid())
		{
			// Slot never submitted: no data yet. This is not a read failure.
			return;
		}
		if (!m_perFrame.frameScheduler.queue().isComplete(readToken))
		{
			++m_statsReadFailures;
			return;
		}

		PerFrameResources::FrameUserData& frameUserData = m_perFrame.frameUserData[readSlot];
		void* statsMapped = frameUserData.gpuCullingStatsStaging.isNull()
			? nullptr : m_device.device->mapBuffer(frameUserData.gpuCullingStatsStaging);
		if (statsMapped == nullptr)
		{
			++m_statsReadFailures;
			return;
		}

		// Stage-then-read: the staging copies are gpuToCpu and therefore HOST_COHERENT on Vulkan.
		shaderio::GPUCullStats statsSnapshot{};
		std::memcpy(&statsSnapshot, statsMapped, sizeof(statsSnapshot));

		shaderio::GPUCullDrawCounts drawCountSnapshot{};
		if (!frameUserData.gpuCullingDrawCountStaging.isNull())
		{
			void* drawCountMapped = m_device.device->mapBuffer(frameUserData.gpuCullingDrawCountStaging);
			if (drawCountMapped == nullptr)
			{
				++m_statsReadFailures;
				return;
			}
			std::memcpy(&drawCountSnapshot, drawCountMapped, sizeof(drawCountSnapshot));
		}

		m_lastGPUCullingStats = statsSnapshot;
		m_lastGPUCullingDrawCounts = drawCountSnapshot;
		m_statsValid = true;

		m_lastGPUCullingOverlayObjects.clear();
		if (!readOverlayObjects)
		{
			return;
		}
		if (frameUserData.gpuCullingResultStaging.isNull() || frameUserData.gpuCullingResults.empty())
		{
			return;
		}

		{
			void* resultMapped = m_device.device->mapBuffer(frameUserData.gpuCullingResultStaging);
			if (resultMapped == nullptr)
			{
				return;
			}
			std::memcpy(frameUserData.gpuCullingResults.data(),
			            resultMapped,
			            sizeof(uint32_t) * frameUserData.gpuCullingResults.size());
		}

		const size_t objectCount = std::min<size_t>(m_lastGPUCullingStats.totalCount,
		                                            frameUserData.gpuCullingResults.size());
		m_lastGPUCullingOverlayObjects.reserve(objectCount);
		if (objectCount == 0)
		{
			return;
		}

		const shaderio::GPUCullObject* objectData = nullptr;
		if (frameUserData.useExternalGPUCullingObjectBuffer)
		{
			objectData = m_externalGPUCullingOverlayObjects;
			if (objectData == nullptr)
			{
				return;
			}
		}
		else
		{
			if (frameUserData.gpuCullingObjectBuffer.isNull())
			{
				return;
			}

			void* objMapped = m_device.device->mapBuffer(frameUserData.gpuCullingObjectBuffer);
			if (objMapped == nullptr)
			{
				return;
			}
			// cpuToGpu memory is HOST_COHERENT — no vmaInvalidateAllocation needed.
			objectData = static_cast<const shaderio::GPUCullObject*>(objMapped);
		}

		const size_t safeObjectCount = frameUserData.useExternalGPUCullingObjectBuffer
			                               ? std::min<size_t>(objectCount, m_externalGPUCullingOverlayObjectCount)
			                               : objectCount;
		{
			for (size_t objectIndex = 0; objectIndex < safeObjectCount; ++objectIndex)
			{
				const shaderio::GPUCullObject& object = objectData[objectIndex];
				if (object.indexCount == 0u && object.sphereCenterRadius.w == 0.0f)
				{
					continue;
				}

				m_lastGPUCullingOverlayObjects.push_back(GPUCullOverlayObject{
					.center = glm::vec3(object.sphereCenterRadius),
					.radius = object.sphereCenterRadius.w,
					.flags = object.flags,
					.result = frameUserData.gpuCullingResults[objectIndex],
				});
			}
		}
	}

	void RenderDevice::drawGPUCullingOverlay(const RenderParams& params) const
	{
		ImGui::Text("Visible %u / %u", m_lastGPUCullingStats.visibleCount, m_lastGPUCullingStats.totalCount);
		ImGui::Text("Opaque %u / %u", m_lastGPUCullingStats.opaqueVisibleCount, m_lastGPUCullingStats.opaqueCount);
		ImGui::Text("Transparent %u / %u",
		            m_lastGPUCullingStats.transparentVisibleCount,
		            m_lastGPUCullingStats.transparentCount);
		ImGui::Text("Frustum Culled %u", m_lastGPUCullingStats.frustumCulledCount);
		ImGui::Text("Occlusion Culled %u", m_lastGPUCullingStats.occlusionCulledCount);
		ImGui::Text("Hi-Z Tested %u / %u",
		            m_lastGPUCullingStats.hizTestedCount,
		            m_lastGPUCullingStats.hizCandidateCount);
		ImGui::Text("Meshlet Cone Culled %u", m_lastGPUCullingStats.meshletConeCulledCount);

		ImGui::SeparatorText("Legend");
		const struct LegendEntry
		{
			const char* label;
			ImU32 color;
		} legends[] = {
			{"Visible Opaque", IM_COL32(92, 220, 120, 210)},
			{"Visible Transparent", IM_COL32(92, 210, 255, 210)},
			{"Frustum Culled", IM_COL32(255, 92, 92, 210)},
			{"Occlusion Culled", IM_COL32(255, 176, 92, 210)},
			{"Cone Culled", IM_COL32(184, 122, 255, 210)},
		};

		for (const LegendEntry& entry : legends)
		{
			ImGui::ColorButton(entry.label,
			                   ImGui::ColorConvertU32ToFloat4(entry.color),
			                   ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoDragDrop,
			                   ImVec2(12.0f, 12.0f));
			ImGui::SameLine();
			ImGui::TextUnformatted(entry.label);
		}
	}

	void RenderDevice::createPassGpuProfileResources(const PassExecutor& passExecutor)
	{
		destroyPassGpuProfileResources();

		if (m_device.device == nullptr)
		{
			return;
		}

		m_passGpuProfile.timestampPeriodNs = m_device.device->getTimestampPeriodNs();
		m_passGpuProfile.queryCount = static_cast<uint32_t>(passExecutor.getPassCount() * 2);
		m_passGpuProfile.passNames.clear();
		m_passGpuProfile.latestCpuPassDurationsMs.clear();
		m_passGpuProfile.latestPassDurationsMs.clear();
		m_passGpuProfile.latestValid = false;
		m_passGpuProfile.frames.clear();
		m_passGpuProfile.currentCpuPassStartNs.clear();

		if (m_passGpuProfile.queryCount == 0 || m_perFrame.frameUserData.empty())
		{
			return;
		}

		m_passGpuProfile.passNames.reserve(passExecutor.getPassCount());
		for (size_t passIndex = 0; passIndex < passExecutor.getPassCount(); ++passIndex)
		{
			const PassNode* pass = passExecutor.getPass(passIndex);
			m_passGpuProfile.passNames.push_back(pass != nullptr ? pass->getName() : "Unknown");
		}
		m_passGpuProfile.latestCpuPassDurationsMs.assign(passExecutor.getPassCount(), 0.0);
		m_passGpuProfile.latestPassDurationsMs.assign(passExecutor.getPassCount(), 0.0);
		m_passGpuProfile.currentCpuPassStartNs.assign(passExecutor.getPassCount(), 0ull);

		m_passGpuProfile.frames.resize(m_perFrame.frameUserData.size());
		for (PassGpuProfileFrame& frame : m_passGpuProfile.frames)
		{
			frame.queryPool = m_device.device->createQueryPool(m_passGpuProfile.queryCount);
			frame.cpuPassDurationsMs.assign(passExecutor.getPassCount(), 0.0);
			frame.passDurationsMs.assign(passExecutor.getPassCount(), 0.0);
			frame.valid = false;
			frame.hasRecordedQueries = false;
		}
	}

	void RenderDevice::destroyPassGpuProfileResources()
	{
		if (m_device.device != nullptr)
		{
			for (PassGpuProfileFrame& frame : m_passGpuProfile.frames)
			{
				if (!frame.queryPool.isNull())
				{
					m_device.device->destroyQueryPool(frame.queryPool);
					frame.queryPool = {};
				}
				frame.cpuPassDurationsMs.clear();
				frame.passDurationsMs.clear();
				frame.valid = false;
				frame.hasRecordedQueries = false;
			}
		}

		m_passGpuProfile.frames.clear();
		m_passGpuProfile.passNames.clear();
		m_passGpuProfile.latestCpuPassDurationsMs.clear();
		m_passGpuProfile.latestPassDurationsMs.clear();
		m_passGpuProfile.latestValid = false;
		m_passGpuProfile.queryCount = 0;
		m_passGpuProfile.timestampPeriodNs = 0.0f;
		m_passGpuProfile.currentCpuPassStartNs.clear();
	}

	void RenderDevice::resolvePassGpuProfileResults(uint32_t frameIndex)
	{
		if (frameIndex >= m_passGpuProfile.frames.size() || m_passGpuProfile.queryCount == 0)
		{
			return;
		}

		PassGpuProfileFrame& frame = m_passGpuProfile.frames[frameIndex];
		if (frame.queryPool.isNull() || !frame.hasRecordedQueries)
		{
			return;
		}

		std::vector<uint64_t> queryData(static_cast<size_t>(m_passGpuProfile.queryCount) * 2u, 0ull);
		if (!m_device.device->getQueryPoolResultsWithAvailability(frame.queryPool, 0, queryData))
		{
			frame.valid = false;
			return;
		}

		bool anyValidPass = false;
		for (size_t passIndex = 0; passIndex < frame.passDurationsMs.size(); ++passIndex)
		{
			const size_t beginIndex = passIndex * 4u;
			const size_t endIndex = beginIndex + 2u;
			const bool beginAvailable = queryData[beginIndex + 1u] != 0ull;
			const bool endAvailable = queryData[endIndex + 1u] != 0ull;
			if (!beginAvailable || !endAvailable || queryData[endIndex] < queryData[beginIndex])
			{
				frame.passDurationsMs[passIndex] = 0.0;
				continue;
			}

			const uint64_t delta = queryData[endIndex] - queryData[beginIndex];
			frame.passDurationsMs[passIndex] = static_cast<double>(delta) * static_cast<double>(m_passGpuProfile.
				timestampPeriodNs) * 1e-6;
			anyValidPass = true;
		}

		frame.valid = anyValidPass;
		if (m_passGpuProfile.latestCpuPassDurationsMs.size() == frame.cpuPassDurationsMs.size())
		{
			m_passGpuProfile.latestCpuPassDurationsMs = frame.cpuPassDurationsMs;
		}
		if (anyValidPass)
		{
			m_passGpuProfile.latestPassDurationsMs = frame.passDurationsMs;
			m_passGpuProfile.latestValid = true;
		}
	}

	void RenderDevice::resetPassGpuProfileQueries(rhi::CommandBuffer& cmdBuffer, uint32_t frameIndex)
	{
		if (frameIndex >= m_passGpuProfile.frames.size() || m_passGpuProfile.queryCount == 0)
		{
			return;
		}

		const rhi::QueryPoolHandle queryPool = m_passGpuProfile.frames[frameIndex].queryPool;
		if (queryPool.isNull())
		{
			return;
		}

		cmdBuffer.resetQueryPool(queryPool, 0, m_passGpuProfile.queryCount);
		m_passGpuProfile.frames[frameIndex].valid = false;
		m_passGpuProfile.frames[frameIndex].hasRecordedQueries = false;
	}

	void RenderDevice::writePassGpuProfileTimestamp(const PassContext& context, uint32_t passIndex, bool isBegin) const
	{
		if (context.commandBuffer == nullptr || context.frameIndex >= m_passGpuProfile.frames.size() || m_passGpuProfile
			.queryCount == 0)
		{
			return;
		}

		const rhi::QueryPoolHandle queryPool = m_passGpuProfile.frames[context.frameIndex].queryPool;
		if (queryPool.isNull())
		{
			return;
		}

		const uint32_t queryIndex = passIndex * 2u + (isBegin ? 0u : 1u);
		if (queryIndex >= m_passGpuProfile.queryCount)
		{
			return;
		}

		context.commandBuffer->writeTimestamp(queryPool, queryIndex, /*afterAllCommands=*/!isBegin);
	}

	void RenderDevice::drawPassGpuProfileOverlay(const RenderParams& params) const
	{
		if (m_passGpuProfile.passNames.empty())
		{
			ImGui::TextUnformatted("Waiting for runtime profiler data...");
			return;
		}

		static ImGuiUtils::ProfilerGraph cpuGraph(240);
		static ImGuiUtils::ProfilerGraph gpuGraph(240);
		static std::vector<legit::ProfilerTask> cpuTasks;
		static std::vector<legit::ProfilerTask> gpuTasks;
		static constexpr std::array<uint32_t, 8> kTaskColors = {
			legit::Colors::peterRiver,
			legit::Colors::emerald,
			legit::Colors::sunFlower,
			legit::Colors::carrot,
			legit::Colors::amethyst,
			legit::Colors::alizarin,
			legit::Colors::clouds,
			legit::Colors::turqoise,
		};

		auto buildTasks = [&](const std::vector<double>& durationsMs, std::vector<legit::ProfilerTask>& outTasks)
		{
			outTasks.clear();
			outTasks.reserve(std::min(m_passGpuProfile.passNames.size(), durationsMs.size()));
			double cursorSeconds = 0.0;
			for (size_t i = 0; i < m_passGpuProfile.passNames.size() && i < durationsMs.size(); ++i)
			{
				const double durationSeconds = std::max(0.0, durationsMs[i]) * 1e-3;
				if (durationSeconds <= 0.0)
				{
					continue;
				}

				legit::ProfilerTask task{};
				task.startTime = cursorSeconds;
				task.endTime = cursorSeconds + durationSeconds;
				task.name = m_passGpuProfile.passNames[i];
				task.color = kTaskColors[i % kTaskColors.size()];
				outTasks.push_back(task);
				cursorSeconds = task.endTime;
			}
		};

		buildTasks(m_passGpuProfile.latestCpuPassDurationsMs, cpuTasks);
		buildTasks(m_passGpuProfile.latestPassDurationsMs, gpuTasks);
		cpuGraph.LoadFrameData(cpuTasks.data(), cpuTasks.size());
		if (m_passGpuProfile.latestValid)
		{
			gpuGraph.LoadFrameData(gpuTasks.data(), gpuTasks.size());
		}
		else
		{
			gpuGraph.LoadFrameData(nullptr, 0);
		}

		float maxFrameTime = std::max(1.0f / 30.0f, params.deltaTime * 1.5f);
		float availableWidth = ImGui::GetContentRegionAvail().x;
		int legendWidth = 220;
		int graphWidth = std::max(120, static_cast<int>(availableWidth) - legendWidth);

		ImGui::TextUnformatted("CPU Pass Timeline");
		cpuGraph.useColoredLegendText = true;
		cpuGraph.RenderTimings(graphWidth, legendWidth, 120, 0, maxFrameTime);
		ImGui::Spacing();
		ImGui::TextUnformatted("GPU Pass Timeline");
		gpuGraph.useColoredLegendText = true;
		gpuGraph.RenderTimings(graphWidth, legendWidth, 120, 0, maxFrameTime);
	}

	void RenderDevice::drawGPUInfoOverlay(const RenderParams& params) const
	{
		ImGuiWindowFlags flags = ImGuiWindowFlags_AlwaysAutoResize;
		if (params.viewportImageRect.z > 1.0f && params.viewportImageRect.w > 1.0f)
		{
			ImGui::SetNextWindowPos(ImVec2(params.viewportImageRect.x + params.viewportImageRect.z - 360.0f,
			                               params.viewportImageRect.y + 12.0f),
			                        ImGuiCond_Always);
		}
		ImGui::SetNextWindowBgAlpha(0.78f);
		if (!ImGui::Begin("GPU Info", nullptr, flags))
		{
			ImGui::End();
			return;
		}

		if (params.debugOptions.showGPUCullingOverlay
			&& ImGui::CollapsingHeader("GPU Culling", ImGuiTreeNodeFlags_DefaultOpen))
		{
			drawGPUCullingOverlay(params);
		}

		if (params.debugOptions.showPassGpuProfile
			&& ImGui::CollapsingHeader("GPU Pass Profile", ImGuiTreeNodeFlags_DefaultOpen))
		{
			drawPassGpuProfileOverlay(params);
		}

		ImGui::End();
	}

		void RenderDevice::PassProfilingHooks::beforePass(const PassContext& context, const PassNode& pass,
		                                                  uint32_t passIndex) const
		{
		if (renderer != nullptr)
		{
			const char* passName = pass.getName();
			if (std::strcmp(passName, "PresentPass") == 0 || std::strcmp(passName, "GPUDrivenPresent") == 0)
			{
				renderer->acquireSwapchainImageForPresent();
			}
			if (passIndex < renderer->m_passGpuProfile.currentCpuPassStartNs.size())
			{
				const auto now = std::chrono::steady_clock::now().time_since_epoch();
				renderer->m_passGpuProfile.currentCpuPassStartNs[passIndex] =
					static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
			}
			renderer->writePassGpuProfileTimestamp(context, passIndex, true);
		}
	}

	void RenderDevice::PassProfilingHooks::afterPass(const PassContext& context, const PassNode& pass,
	                                                 uint32_t passIndex) const
	{
		(void)pass;
		if (renderer != nullptr)
		{
			if (context.frameIndex < renderer->m_passGpuProfile.frames.size()
				&& passIndex < renderer->m_passGpuProfile.currentCpuPassStartNs.size()
				&& passIndex < renderer->m_passGpuProfile.frames[context.frameIndex].cpuPassDurationsMs.size())
			{
				const uint64_t startNs = renderer->m_passGpuProfile.currentCpuPassStartNs[passIndex];
				if (startNs != 0)
				{
					const auto now = std::chrono::steady_clock::now().time_since_epoch();
					const uint64_t endNs =
						static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
					const double elapsedMs = static_cast<double>(endNs - startNs) * 1e-6;
					renderer->m_passGpuProfile.frames[context.frameIndex].cpuPassDurationsMs[passIndex] =
						elapsedMs;
					// Per-pass CPU cost as a plot, so a hotspot list comes from the profiler rather
					// than from a temporary log. One plot per pass name, microseconds.
					if (passIndex < renderer->m_passGpuProfile.passNames.size())
					{
						VKDEMO_PLOT(renderer->m_passGpuProfile.passNames[passIndex].c_str(),
						            elapsedMs * 1000.0);
					}
				}
			}
			renderer->writePassGpuProfileTimestamp(context, passIndex, false);
		}
	}

	void RenderDevice::createGPUCullingResources()
	{
		const uint32_t frameCount = std::max<uint32_t>(1u, static_cast<uint32_t>(m_perFrame.frameUserData.size()));

		// Wave 9 (step 3): the 9-binding culling descriptor layout is now an RHI ArgumentLayout
		// (binding 5 is a SAMPLED_IMAGE array of LDepthPyramidMaxMips), and each per-frame set is
		// an RHI ArgumentTable handle. updateGPUCullingArgumentTable writes
		// them via updateArgumentTable. The compute pipeline layout (step 4 migrates it) is still
		// native but sourced from the RHI-owned descriptor-set layout.
		const std::vector<rhi::ArgumentBinding> layoutEntries{
			makeArgumentBinding(0, rhi::BindlessResourceType::storageBuffer, 1, rhi::ResourceVisibility::compute),
			makeArgumentBinding(1, rhi::BindlessResourceType::storageBuffer, 1, rhi::ResourceVisibility::compute),
			makeArgumentBinding(2, rhi::BindlessResourceType::storageBuffer, 1, rhi::ResourceVisibility::compute),
			makeArgumentBinding(3, rhi::BindlessResourceType::storageBuffer, 1, rhi::ResourceVisibility::compute),
			makeArgumentBinding(4, rhi::BindlessResourceType::storageBuffer, 1, rhi::ResourceVisibility::compute),
			makeArgumentBinding(5, rhi::BindlessResourceType::sampledImage, shaderio::LDepthPyramidMaxMips,
			                    rhi::ResourceVisibility::compute),
			makeArgumentBinding(6, rhi::BindlessResourceType::uniformBuffer, 1, rhi::ResourceVisibility::compute),
			makeArgumentBinding(7, rhi::BindlessResourceType::storageBuffer, 1, rhi::ResourceVisibility::compute),
			makeArgumentBinding(8, rhi::BindlessResourceType::storageBuffer, 1, rhi::ResourceVisibility::compute),
		};
		const rhi::ArgumentLayoutHandle cullingLayout = createArgumentLayoutFromBindings(layoutEntries, "gpu-culling");

		m_device.gpuCullingArgumentTables.assign(frameCount, rhi::ArgumentTableHandle{});
		for (uint32_t frameIndex = 0; frameIndex < frameCount; ++frameIndex)
		{
			m_device.gpuCullingArgumentTables[frameIndex] = createArgumentTable(ArgumentTableDesc{
				.slot = ArgumentSlot::shaderSpecific,
				.layout = cullingLayout,
				.table = m_device.device->createArgumentTable(rhi::ArgumentTableCreateDesc{.layout = cullingLayout, .lifetime = rhi::ArgumentTableLifetime::persistent}),
				.primaryLogicalIndex = 0,
				.debugName = "gpu-culling",
			});
		}

		for (uint32_t frameIndex = 0; frameIndex < frameCount; ++frameIndex)
		{
			updateGPUCullingArgumentTable(frameIndex);
		}
	}

	void RenderDevice::createShadowCullingResources()
	{
		const uint32_t frameCount = std::max<uint32_t>(1u, static_cast<uint32_t>(m_perFrame.frameUserData.size()));

		// Wave 9 (shadowCulling RHI migration): the 2-binding descriptor layout is an RHI
		// ArgumentLayout and each per-frame set an ArgumentTable; the pipeline layout is an RHI
		// VulkanPipelineLayout carrying the ShadowCullPushConstants range. Isomorphic to gpuCulling.
		const std::vector<rhi::ArgumentBinding> layoutEntries{
			makeArgumentBinding(0, rhi::BindlessResourceType::storageBuffer, 1, rhi::ResourceVisibility::compute),
			makeArgumentBinding(1, rhi::BindlessResourceType::storageBuffer, 1, rhi::ResourceVisibility::compute),
		};
		const rhi::ArgumentLayoutHandle shadowLayout =
			createArgumentLayoutFromBindings(layoutEntries, "shadow-culling");

		m_device.shadowCullingArgumentTables.assign(frameCount, rhi::ArgumentTableHandle{});
		for (uint32_t frameIndex = 0; frameIndex < frameCount; ++frameIndex)
		{
			m_device.shadowCullingArgumentTables[frameIndex] = createArgumentTable(ArgumentTableDesc{
				.slot = ArgumentSlot::shaderSpecific,
				.layout = shadowLayout,
				.table = m_device.device->createArgumentTable(rhi::ArgumentTableCreateDesc{.layout = shadowLayout, .lifetime = rhi::ArgumentTableLifetime::persistent}),
				.primaryLogicalIndex = 0,
				.debugName = "shadow-culling",
			});
		}

		for (uint32_t frameIndex = 0; frameIndex < frameCount; ++frameIndex)
		{
			updateShadowCullingArgumentTable(frameIndex);
		}
	}

	void RenderDevice::updateGPUCullingArgumentTable(uint32_t frameIndex)
	{
		if (frameIndex >= m_perFrame.frameUserData.size() || frameIndex >= m_device.gpuCullingArgumentTables.size()
			|| m_device.gpuCullingArgumentTables[frameIndex].isNull())
		{
			return;
		}

		PerFrameResources::FrameUserData& frameUserData = m_perFrame.frameUserData[frameIndex];
		// binding 0/7/8 resolve to either the external persistent buffers or the per-frame native
		// object buffer (step 2 mirrored both as RHI handles), exactly like the native path did.
		const rhi::BufferHandle objectHandle =
			frameUserData.useExternalGPUCullingObjectBuffer
				? frameUserData.externalGPUCullingObjectBufferRHI
				: frameUserData.gpuCullingObjectBufferRHI;
		const rhi::BufferHandle meshletHandle =
			frameUserData.useExternalGPUCullingMeshletData
				? frameUserData.externalGPUCullingMeshletBufferRHI
				: objectHandle;
		const rhi::BufferHandle sceneObjectHandle =
			frameUserData.useExternalGPUCullingMeshletData
				? frameUserData.externalGPUCullingSceneObjectBufferRHI
				: objectHandle;
		if (objectHandle.isNull()
			|| meshletHandle.isNull()
			|| sceneObjectHandle.isNull()
			|| frameUserData.gpuCullingIndirectBufferRHI.isNull()
			|| frameUserData.gpuCullingDrawCountBufferRHI.isNull()
			|| frameUserData.gpuCullingStatsBufferRHI.isNull()
			|| frameUserData.gpuCullingUniformBufferRHI.isNull()
			|| frameUserData.gpuCullingResultBufferRHI.isNull())
		{
			return;
		}

		SceneResources& sceneResources = m_swapchainDependent.sceneResources;
		const uint32_t mipCount = sceneResources.getDepthPyramidMipCount();
		if (mipCount == 0)
		{
			return;
		}

		std::vector<rhi::ArgumentWrite> writes;
		writes.reserve(8 + shaderio::LDepthPyramidMaxMips);
		writes.push_back(rhi::ArgumentWrite{
			.binding = 0, .type = rhi::ArgumentType::storageBuffer, .buffer = objectHandle
		});
		writes.push_back(rhi::ArgumentWrite{
			.binding = 1, .type = rhi::ArgumentType::storageBuffer, .buffer = frameUserData.gpuCullingIndirectBufferRHI,
			.accessIntent = rhi::ArgumentAccessIntent::readWrite
		});
		writes.push_back(rhi::ArgumentWrite{
			.binding = 2, .type = rhi::ArgumentType::storageBuffer, .buffer = frameUserData.gpuCullingStatsBufferRHI,
			.size = sizeof(shaderio::GPUCullStats),
			.accessIntent = rhi::ArgumentAccessIntent::readWrite
		});
		writes.push_back(rhi::ArgumentWrite{
			.binding = 3, .type = rhi::ArgumentType::storageBuffer, .buffer = frameUserData.gpuCullingResultBufferRHI,
			.accessIntent = rhi::ArgumentAccessIntent::readWrite
		});
		writes.push_back(rhi::ArgumentWrite{
			.binding = 4, .type = rhi::ArgumentType::storageBuffer,
			.buffer = frameUserData.gpuCullingDrawCountBufferRHI, .size = sizeof(shaderio::GPUCullDrawCounts),
			.accessIntent = rhi::ArgumentAccessIntent::readWrite
		});
		for (uint32_t i = 0; i < static_cast<uint32_t>(shaderio::LDepthPyramidMaxMips); ++i)
		{
			writes.push_back(rhi::ArgumentWrite{
				.binding = 5,
				.arrayElement = i,
				.type = rhi::ArgumentType::sampledTexture,
				.textureView = sceneResources.getDepthPyramidMipView(std::min(i, mipCount - 1u)),
			});
		}
		writes.push_back(rhi::ArgumentWrite{
			.binding = 6, .type = rhi::ArgumentType::uniformBuffer, .buffer = frameUserData.gpuCullingUniformBufferRHI,
			.size = sizeof(shaderio::GPUCullingUniforms)
		});
		writes.push_back(rhi::ArgumentWrite{
			.binding = 7, .type = rhi::ArgumentType::storageBuffer, .buffer = meshletHandle
		});
		writes.push_back(rhi::ArgumentWrite{
			.binding = 8, .type = rhi::ArgumentType::storageBuffer, .buffer = sceneObjectHandle
		});

		m_device.device->updateArgumentTable(m_device.gpuCullingArgumentTables[frameIndex], writes);
	}

	void RenderDevice::createLightResources()
	{
		const uint32_t frameCount = std::max<uint32_t>(1U, static_cast<uint32_t>(m_perFrame.frameUserData.size()));
		m_lightResources.init(*m_device.device,
		                      LightResources::CreateInfo{
			                      .maxPointLights = 256,
			                      .maxSpotLights = 128,
			                      .frameCount = frameCount,
		                      });
	}


	void RenderDevice::setSceneRenderScale(float scale)
	{
		// Only record the requested scale; the rebuild is consumed at the safe point in
		// prepareFrameResources (before beginFrame), never mid-recording, so no active
		// command buffer can retain a destroyed pre-resize texture.
		m_sceneRenderScale = std::clamp(scale, 0.1f, 1.0f);
	}

	void RenderDevice::configureFrameGeneration(bool enabled,
		const rhi::Swapchain::FrameGenerationDesc& desc)
	{
		if (m_swapchainDependent.swapchain == nullptr)
		{
			return;
		}
		m_swapchainDependent.swapchain->setFrameGenerationEnabled(enabled);
		if (enabled)
		{
			m_swapchainDependent.swapchain->setFrameGenerationInputs(desc);
		}
	}

	void RenderDevice::rebuildSwapchainDependentResources(std::optional<rhi::Extent2D> requestedViewportSize)
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.RebuildSwapchainResources");
		if (requestedViewportSize.has_value() && isValidExtent(requestedViewportSize.value()))
		{
			if (extentChanged(m_swapchainDependent.viewportSize, requestedViewportSize.value()))
			{
				m_swapchainDependent.swapchain->requestRebuild();
			}
			m_swapchainDependent.viewportSize = requestedViewportSize.value();
		}

		bool swapchainRebuilt = false;
		if (m_swapchainDependent.swapchain->needsRebuild())
		{
			m_swapchainDependent.swapchain->rebuild();
			// WR-08: update authoritative format after rebuild.
			m_swapchainDependent.swapchainImageFormat = m_swapchainDependent.swapchain->getFormat();
			const rhi::Extent2D extent = m_swapchainDependent.swapchain->getExtent();
			m_swapchainDependent.windowSize = extent;
			m_swapchainDependent.currentImageIndex = 0;
			m_swapchainDependent.hasAcquiredImage = false;
			m_swapchainDependent.imageStates.assign(
				m_swapchainDependent.swapchain->getMaxFramesInFlight(),
				rhi::ResourceState::Undefined);
			swapchainRebuilt = true;
		}

		const rhi::Extent2D gBufferSize = m_swapchainDependent.sceneResources.getSize();
		const bool renderScaleChanged =
			m_swapchainDependent.sceneResources.getRenderScale() != m_sceneRenderScale;
		if (!extentChanged(gBufferSize, m_swapchainDependent.viewportSize) && !renderScaleChanged)
		{
			return;
		}

		// SceneResources are referenced by every graphics pass. Before destroying and
		// recreating them, wait for every frame slot to retire so no in-flight command
		// buffer can still reference the old attachments.
		const uint32_t frameCount = m_perFrame.frameScheduler.frameCount();
		for (uint32_t i = 0; i < frameCount; ++i)
		{
			m_perFrame.frameScheduler.waitForFrame(i);
		}

		m_perFrame.uploadManager.execute([&](rhi::CommandBuffer& rhiCmd)
		{
			m_swapchainDependent.sceneResources.update(rhiCmd, m_swapchainDependent.viewportSize, m_sceneRenderScale);
		});

		for (uint32_t frameIndex = 0; frameIndex < m_perFrame.frameUserData.size(); ++frameIndex)
		{
			updateGPUCullingArgumentTable(frameIndex);
		}
	}

	void RenderDevice::bindStaticPassResources(PassExecutor& passExecutor,
	                                           const StaticPassTextureStates& textureStates) const
	{
		// Bind static resources that don't change per-frame
		// Called once after swapchain/resources rebuild
		passExecutor.bindBuffer({
			.handle = kPassVertexBufferHandle,
			.rhiBuffer = m_device.vertexBuffer,
		});
		passExecutor.bindTexture({
			.handle = kPassGBuffer0Handle,
			.rhiTexture = m_swapchainDependent.sceneResources.getColorImage(0),
			.aspect = rhi::TextureAspect::color,
			.initialState = textureStates.gbuffer[0],
			.isSwapchain = false,
		});
		passExecutor.bindTexture({
			.handle = kPassGBuffer1Handle,
			.rhiTexture = m_swapchainDependent.sceneResources.getColorImage(1),
			.aspect = rhi::TextureAspect::color,
			.initialState = textureStates.gbuffer[1],
			.isSwapchain = false,
		});
		passExecutor.bindTexture({
			.handle = kPassGBuffer2Handle,
			.rhiTexture = m_swapchainDependent.sceneResources.getColorImage(2),
			.aspect = rhi::TextureAspect::color,
			.initialState = textureStates.gbuffer[2],
			.isSwapchain = false,
		});
		passExecutor.bindTexture({
			.handle = kPassSceneDepthHandle,
			.rhiTexture = m_swapchainDependent.sceneResources.getDepthImage(),
			.aspect = sceneDepthTextureAspect(m_swapchainDependent.sceneResources.getDepthFormat()),
			.initialState = rhi::ResourceState::Undefined,
			.isSwapchain = false,
		});
		passExecutor.bindTexture({
			.handle = kPassShadowHandle,
			.rhiTexture = m_swapchainDependent.sceneResources.getShadowMapImage(),
			.aspect = rhi::TextureAspect::depth,
			// After swapchain rebuild, cmdInitImageLayout initializes shadow map to GENERAL
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		passExecutor.bindTexture({
			.handle = kPassCSMShadowHandle,
			.rhiTexture = m_csmShadowResources.getCascadeImage(),
			.aspect = rhi::TextureAspect::depth,
			// Stable CSM layers retain their contents across frames.
			.initialState = textureStates.csmShadow,
			.isSwapchain = false,
		});
		passExecutor.bindTexture({
			.handle = kPassDepthPyramidHandle,
			.rhiTexture = m_swapchainDependent.sceneResources.getDepthPyramidImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		passExecutor.bindTexture({
			.handle = kPassOutputHandle,
			.rhiTexture = m_swapchainDependent.sceneResources.getOutputTextureImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		passExecutor.bindTexture({
			.handle = kPassSceneColorHdrHandle,
			.rhiTexture = m_swapchainDependent.sceneResources.getSceneColorHdrImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = textureStates.sceneColorHdr,
			.isSwapchain = false,
		});
		passExecutor.bindTexture({
			.handle = kPassBloomHalfHandle,
			.rhiTexture = m_swapchainDependent.sceneResources.getBloomHalfImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		passExecutor.bindTexture({
			.handle = kPassBloomQuarterHandle,
			.rhiTexture = m_swapchainDependent.sceneResources.getBloomQuarterImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		passExecutor.bindTexture({
			.handle = kPassBloomEighthHandle,
			.rhiTexture = m_swapchainDependent.sceneResources.getBloomEighthImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		passExecutor.bindTexture({
			.handle = kPassBloomSixteenthHandle,
			.rhiTexture = m_swapchainDependent.sceneResources.getBloomSixteenthImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		passExecutor.bindTexture({
			.handle = kPassBloomThirtySecondHandle,
			.rhiTexture = m_swapchainDependent.sceneResources.getBloomThirtySecondImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		passExecutor.bindTexture({
			.handle = kPassBloomUpsampleSixteenthHandle,
			.rhiTexture = m_swapchainDependent.sceneResources.
			                                                             getBloomUpsampleSixteenthImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		passExecutor.bindTexture({
			.handle = kPassBloomUpsampleEighthHandle,
			.rhiTexture = m_swapchainDependent.sceneResources.getBloomUpsampleEighthImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		passExecutor.bindTexture({
			.handle = kPassBloomUpsampleQuarterHandle,
			.rhiTexture = m_swapchainDependent.sceneResources.getBloomUpsampleQuarterImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		passExecutor.bindTexture({
			.handle = kPassBloomOutputHandle,
			.rhiTexture = m_swapchainDependent.sceneResources.getBloomOutputImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		passExecutor.bindTexture({
			.handle = kPassVelocityHandle,
			.rhiTexture = m_swapchainDependent.sceneResources.getVelocityImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = textureStates.velocity,
			.isSwapchain = false,
		});
		passExecutor.bindTexture({
			.handle = kPassSceneColorHistoryReadHandle,
			.rhiTexture = m_swapchainDependent.sceneResources.getSceneColorHistoryImage(1),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		passExecutor.bindTexture({
			.handle = kPassSceneColorHistoryWriteHandle,
			.rhiTexture = m_swapchainDependent.sceneResources.getSceneColorHistoryImage(0),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
	}

	rhi::CommandBuffer& RenderDevice::beginCommandRecording()
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.BeginCommandRecording");
		ASSERT(m_perFrame.activeCommandBuffer != nullptr,
		       "FrameScheduler must begin a command buffer before recording");
		return *m_perFrame.activeCommandBuffer;
	}
	void RenderDevice::drawFrame(rhi::CommandBuffer& cmdBuffer, const RenderParams& params, PassExecutor& passExecutor)
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.DrawFrame");
		const uint32_t currentFrameIndex = m_perFrame.frameScheduler.currentFrameIndex();
		auto& frameUserData = m_perFrame.frameUserData[currentFrameIndex];

		{
			demo::profiling::ScopedCpuRange buildRenderItemsRange("BuildRenderItems");

			// Update CSM cascade matrices based on current (or frozen observer-main) camera and light direction
			if (shouldUpdateCSMCascadeMatrices(params))
			{
				const Aabb sceneBounds = computeSceneBounds(params.gltfModel, params.gpuDrivenSceneView);
				const shaderio::CameraUniforms* csmCamera =
					params.cullingCameraUniforms != nullptr ? params.cullingCameraUniforms : params.cameraUniforms;
				const shaderio::CameraUniforms shadowFitCamera =
					makeUnjitteredShadowFitCamera(*csmCamera);
				m_csmShadowResources.updateCascadeMatrices(shadowFitCamera,
				                                           params.lightSettings.direction,
				                                           params.lightSettings.shadowDistance,
				                                           sceneBounds.min,
				                                           sceneBounds.max,
				                                           sceneBounds.valid,
				                                           params.lightSettings.normalBias);
			}

			m_frameLightingState = buildFrameLightingState(params);
			if (params.debugOptions.enablePointLights && params.debugOptions.enableTestPointLights)
			{
				ensureTestPointLights(params);
			}
			else
			{
				m_testPointLights.clear();
				m_testPointLightMotions.clear();
				m_testPointLightSceneBounds = {};
				m_testSpotLights.clear();
			}
			buildDebugDrawList(params);
			updateLightingUniformBuffer(currentFrameIndex,
			                            shaderio::LightingUniforms{m_frameLightingState.lightParams});
			updateLightCullingUniformBuffer(currentFrameIndex, buildLightCullingUniforms(params));
			updateGPUCullingBuffers(currentFrameIndex, params);
			recordGPUCullingCounterReset(
				cmdBuffer,
				frameUserData.gpuCullingStatsBufferRHI,
				frameUserData.gpuCullingDrawCountBufferRHI);
			updateShadowCullingBuffers(currentFrameIndex, params);

			// Route through pass executor to orchestrate multi-pass rendering
			// Static resources (GBuffer, SceneDepth, Shadow, CSM, Output, VertexBuffer) are already bound
			// in bindStaticPassResources() and persist across frames
			// Only bind dynamic per-frame resources here
			passExecutor.bindBuffer({
				.handle = kTransientAllocatorBufferHandle,
				.rhiBuffer = frameUserData.transientAllocator.getBufferHandle(),
			});
			passExecutor.bindBuffer({
				.handle = kPassPointLightBufferHandle,
				.rhiBuffer = m_lightResources.getPointLightBuffer(currentFrameIndex),
			});
			passExecutor.bindBuffer({
				.handle = kPassSpotLightBufferHandle,
				.rhiBuffer = m_lightResources.getSpotLightBuffer(currentFrameIndex),
			});
			passExecutor.bindBuffer({
				.handle = kPassPointLightCoarseBoundsHandle,
				.rhiBuffer = m_lightResources.getPointCoarseBoundsBuffer(currentFrameIndex),
			});
			passExecutor.bindBuffer({
				.handle = kPassSpotLightCoarseBoundsHandle,
				.rhiBuffer = m_lightResources.getSpotCoarseBoundsBuffer(currentFrameIndex),
			});
			passExecutor.bindBuffer({
				.handle = kPassLightCoarseCullingUniformHandle,
				.rhiBuffer = m_lightResources.getCoarseCullingUniformBuffer(currentFrameIndex),
			});
			passExecutor.bindBuffer({
				.handle = kPassGPUCullObjectBufferHandle,
				.rhiBuffer = frameUserData.useExternalGPUCullingObjectBuffer
					             ? frameUserData.externalGPUCullingObjectBufferRHI
					             : frameUserData.gpuCullingObjectBuffer,
			});
			passExecutor.bindBuffer({
				.handle = kPassGPUCullIndirectBufferHandle,
				.rhiBuffer = frameUserData.gpuCullingIndirectBuffer,
			});
			passExecutor.bindBuffer({
				.handle = kPassGPUCullStatsBufferHandle,
				.rhiBuffer = frameUserData.gpuCullingStatsBuffer,
			});
			passExecutor.bindBuffer({
				.handle = kPassGPUCullUniformBufferHandle,
				.rhiBuffer = frameUserData.gpuCullingUniformBuffer,
			});
			passExecutor.bindBuffer({
				.handle = kPassGPUCullResultBufferHandle,
				.rhiBuffer = frameUserData.gpuCullingResultBuffer,
			});
			m_perPass.drawStream.clear();
		}

		// Allocate CameraUniforms once for all passes
		const rhi::Extent2D viewportExtent = m_swapchainDependent.sceneResources.getSize();
		const float viewportWidth = static_cast<float>(viewportExtent.width);
		const float viewportHeight = static_cast<float>(viewportExtent.height);
		TransientAllocator::Allocation cameraAlloc =
			frameUserData.transientAllocator.allocate(sizeof(shaderio::CameraUniforms), 256);
		shaderio::CameraUniforms cameraData{};
		if (params.cameraUniforms != nullptr)
		{
			cameraData = *params.cameraUniforms;
		}
		else
		{
			// Fallback: default camera (consistent with passes)
			cameraData.view = glm::lookAt(glm::vec3(0.0f, 0.0f, 3.0f), glm::vec3(0.0f, 0.0f, 0.0f),
			                              glm::vec3(0.0f, 1.0f, 0.0f));
			cameraData.projection = clipspace::makePerspectiveProjection(
				glm::radians(45.0f), viewportWidth / viewportHeight, 0.1f, 100.0f,
				clipspace::getProjectionConvention(toClipSpaceBackend(m_backend)));
			cameraData.viewProjection = cameraData.projection * cameraData.view;
			cameraData.inverseViewProjection = glm::inverse(cameraData.viewProjection);
			cameraData.cameraPosition = glm::vec3(0.0f, 0.0f, 3.0f);
		}
		if (params.cameraUniforms == nullptr)
		{
			cameraData.unjitteredViewProjection = cameraData.viewProjection;
			cameraData.unjitteredInverseViewProjection = cameraData.inverseViewProjection;
			cameraData.prevUnjitteredViewProjection = cameraData.viewProjection;
			cameraData.prevJitteredViewProjection = cameraData.viewProjection;
		}
		// Derived here so every pass sees the inverse of the previous frame's *rendered* (jittered)
		// projection: `temporalPrevDepth` was rendered with `prevJitteredViewProjection`, so using
		// `prevUnjitteredViewProjection` under TAA / MetalFX introduced sub-pixel parallax error on
		// every grazing/beveled edge and collapsed temporal history length.
		cameraData.prevUnjitteredInverseViewProjection =
			glm::inverse(cameraData.prevJitteredViewProjection);
		if (std::getenv("MGIP_CAM_TRACE") != nullptr)
		{
			static int logged = 0;
			if (logged < 2)
			{
				++logged;
				LOGI("[CamTrace] frame uniforms fromParams=%d allocOffset=%llu pos=(%.2f,%.2f,%.2f) "
				     "vpRow3=(%.3f,%.3f,%.3f,%.3f) viewport=%ux%u",
				     params.cameraUniforms != nullptr ? 1 : 0,
				     static_cast<unsigned long long>(cameraAlloc.offset),
				     cameraData.cameraPosition.x, cameraData.cameraPosition.y, cameraData.cameraPosition.z,
				     cameraData.viewProjection[3][0], cameraData.viewProjection[3][1],
				     cameraData.viewProjection[3][2], cameraData.viewProjection[3][3],
				     viewportExtent.width, viewportExtent.height);
			}
		}
		std::memcpy(cameraAlloc.cpuPtr, &cameraData, sizeof(cameraData));
		frameUserData.transientAllocator.flushAllocation(cameraAlloc, sizeof(cameraData));

		demo::PassContext context{
			&frameUserData.transientAllocator, currentFrameIndex, m_perFrame.frameCounter, 0, &params,
			&m_perPass.drawStream, params.gltfModel, getCurrentMaterialArgumentTable(), cameraAlloc, true, &cmdBuffer
		};
		context.executor = &passExecutor;
		context.rtSchedule = m_rtSchedule;
		context.introSchedule = m_introSchedule;
		resetPassGpuProfileQueries(*context.commandBuffer, currentFrameIndex);

		{
			passExecutor.execute(context, &m_passProfilingHooks);
		}

		if (currentFrameIndex < m_passGpuProfile.frames.size())
		{
			m_passGpuProfile.frames[currentFrameIndex].hasRecordedQueries = true;
		}

		{
			// Update swapchain image state after rendering if this frame actually wrote a
			// presentable image. Late-acquire frames that skipped presentation leave the
			// swapchain ring untouched.
			if (m_swapchainDependent.hasAcquiredImage
				&& m_swapchainDependent.currentImageIndex < m_swapchainDependent.imageStates.size())
			{
				m_swapchainDependent.imageStates[m_swapchainDependent.currentImageIndex] = rhi::ResourceState::Present;
			}
		}
	}

	void RenderDevice::endFrame(rhi::CommandBuffer& cmdBuffer)
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.EndFrame");
		ASSERT(m_perFrame.frameScheduler.frameCount() != 0,
		       "Per-frame FrameScheduler must be initialized");

		if (m_swapchainDependent.hasAcquiredImage)
		{
			demo::profiling::ScopedCpuRange encodePresentRange("EncodePresent");
			m_swapchainDependent.swapchain->encodePresent(cmdBuffer);
		}

		{
			demo::profiling::ScopedCpuRange queueSubmitRange("QueueSubmit");
			const uint32_t submittedSlot = m_perFrame.frameScheduler.currentFrameIndex();
			const rhi::SubmissionToken submitted =
				m_perFrame.frameScheduler.submitFrame(
				cmdBuffer,
				m_swapchainDependent.acquireWaitPoint,
				m_swapchainDependent.renderCompleteSignal);
			if (submittedSlot < m_frameSlotSubmissions.size())
			{
				m_frameSlotSubmissions[submittedSlot] = submitted;
			}
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
			m_lastSubmittedFrameToken = submitted;
			releaseSceneTransactionFrameResources(submitted);
#endif
			m_perFrame.activeCommandBuffer = nullptr;
		}

		{
			demo::profiling::ScopedCpuRange presentRange("Present");
			const bool hadAcquiredImage = m_swapchainDependent.hasAcquiredImage;
			const rhi::PresentResult presentResult = m_swapchainDependent.swapchain->present();
			m_swapchainDependent.hasAcquiredImage = false;
			if (hadAcquiredImage
				&& (presentResult.status == rhi::PresentResult::Status::suboptimal
					|| presentResult.status == rhi::PresentResult::Status::outOfDate))
			{
				m_swapchainDependent.swapchain->requestRebuild();
			}
		}
		m_perFrame.frameCounter++;
	}
	void RenderDevice::DebugDrawList::addLine(const glm::vec3& a, const glm::vec3& b, const glm::vec4& color)
	{
		vertices.push_back(shaderio::DebugLineVertex{a, color});
		vertices.push_back(shaderio::DebugLineVertex{b, color});
	}

	void RenderDevice::DebugDrawList::addAabb(const Aabb& bounds, const glm::vec4& color)
	{
		if (!bounds.valid)
		{
			return;
		}

		const std::array<glm::vec3, 8> corners{
			{
				{bounds.min.x, bounds.min.y, bounds.min.z},
				{bounds.max.x, bounds.min.y, bounds.min.z},
				{bounds.min.x, bounds.max.y, bounds.min.z},
				{bounds.max.x, bounds.max.y, bounds.min.z},
				{bounds.min.x, bounds.min.y, bounds.max.z},
				{bounds.max.x, bounds.min.y, bounds.max.z},
				{bounds.min.x, bounds.max.y, bounds.max.z},
				{bounds.max.x, bounds.max.y, bounds.max.z},
			}
		};
		addFrustum(corners, color);
	}

	void RenderDevice::DebugDrawList::addFrustum(const std::array<glm::vec3, 8>& corners, const glm::vec4& color)
	{
		static constexpr std::array<std::pair<uint32_t, uint32_t>, 12> kEdges{
			{
				{0, 1}, {1, 3}, {3, 2}, {2, 0},
				{4, 5}, {5, 7}, {7, 6}, {6, 4},
				{0, 4}, {1, 5}, {2, 6}, {3, 7},
			}
		};

		for (const auto& [a, b] : kEdges)
		{
			addLine(corners[a], corners[b], color);
		}
	}

	void RenderDevice::DebugDrawList::addSphere(const glm::vec3& center, float radius, const glm::vec4& color,
	                                            uint32_t segments)
	{
		if (radius <= 0.0f || segments < 3)
		{
			return;
		}

		const float delta = 6.28318530718f / static_cast<float>(segments);
		for (uint32_t i = 0; i < segments; ++i)
		{
			const float angle0 = delta * static_cast<float>(i);
			const float angle1 = delta * static_cast<float>(i + 1);
			addLine(center + glm::vec3(std::cos(angle0) * radius, 0.0f, std::sin(angle0) * radius),
			        center + glm::vec3(std::cos(angle1) * radius, 0.0f, std::sin(angle1) * radius), color);
			addLine(center + glm::vec3(0.0f, std::cos(angle0) * radius, std::sin(angle0) * radius),
			        center + glm::vec3(0.0f, std::cos(angle1) * radius, std::sin(angle1) * radius), color);
			addLine(center + glm::vec3(std::cos(angle0) * radius, std::sin(angle0) * radius, 0.0f),
			        center + glm::vec3(std::cos(angle1) * radius, std::sin(angle1) * radius, 0.0f), color);
		}
	}

	void RenderDevice::DebugDrawList::addArrow(const glm::vec3& origin, const glm::vec3& direction, float length,
	                                           const glm::vec4& color)
	{
		if (length <= 0.0f)
		{
			return;
		}

		const glm::vec3 dir = glm::normalize(direction);
		const glm::vec3 end = origin + dir * length;
		addLine(origin, end, color);

		const glm::vec3 reference = std::abs(dir.y) > 0.95f ? glm::vec3(1.0f, 0.0f, 0.0f) : glm::vec3(0.0f, 1.0f, 0.0f);
		const glm::vec3 tangent = glm::normalize(glm::cross(dir, reference));
		const glm::vec3 bitangent = glm::normalize(glm::cross(dir, tangent));
		const float headLength = length * 0.15f;
		addLine(end, end - dir * headLength + tangent * headLength * 0.5f, color);
		addLine(end, end - dir * headLength - tangent * headLength * 0.5f, color);
		addLine(end, end - dir * headLength + bitangent * headLength * 0.5f, color);
		addLine(end, end - dir * headLength - bitangent * headLength * 0.5f, color);
	}

	RenderDevice::Aabb RenderDevice::computeSceneBounds(const GltfUploadResult* gltfModel,
	                                                    const GPUDrivenSceneView* gpuDrivenSceneView) const
	{
		Aabb bounds{};

		if (gpuDrivenSceneView != nullptr && gpuDrivenSceneView->sceneBoundsValid)
		{
			bounds.min = gpuDrivenSceneView->sceneBoundsMin;
			bounds.max = gpuDrivenSceneView->sceneBoundsMax;
			bounds.valid = true;
			return bounds;
		}

		const MeshHandle* meshHandles = nullptr;
		uint32_t meshCount = 0;
		if (gpuDrivenSceneView != nullptr && gpuDrivenSceneView->meshHandles != nullptr && gpuDrivenSceneView->
			meshHandleCount > 0u)
		{
			meshHandles = gpuDrivenSceneView->meshHandles;
			meshCount = gpuDrivenSceneView->meshHandleCount;
		}
		else if (gltfModel != nullptr && !gltfModel->meshes.empty())
		{
			meshHandles = gltfModel->meshes.data();
			meshCount = static_cast<uint32_t>(gltfModel->meshes.size());
		}

		if (meshHandles == nullptr || meshCount == 0u)
		{
			return bounds;
		}

		bounds.min = glm::vec3(std::numeric_limits<float>::max());
		bounds.max = glm::vec3(std::numeric_limits<float>::lowest());
		bounds.valid = false;

		for (uint32_t meshIndex = 0; meshIndex < meshCount; ++meshIndex)
		{
			const MeshHandle meshHandle = meshHandles[meshIndex];
			const MeshRecord* mesh = nullptr;
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
			mesh = tryGetSceneTransactionMesh(meshHandle);
#endif
			if (mesh == nullptr) mesh = m_meshPool.tryGet(meshHandle);
			if (mesh == nullptr)
			{
				continue;
			}

			bounds.min = glm::min(bounds.min, mesh->worldBoundsMin);
			bounds.max = glm::max(bounds.max, mesh->worldBoundsMax);
			bounds.valid = true;
		}

		return bounds;
	}

	// Scripted single-emitter event sequence (docs/rtgi-quality-tasks.md item 1).
	//
	// Legacy analytic-light fixture (not the emissive-mesh scene-transaction fixture added by T009).
	// This local light is deliberately independent of geometry: its per-frame position/intensity live
	// in the light buffer. It must not be reported as moving emissive triangles; T009 separately audits
	// actual scene-instance transforms, the emitter inventory and independent mesh-state references.
	//
	//   MGIP_LIGHT_SCRIPT="aEnd,bEnd[,offIntensity]"  seconds; before aEnd the light sits at A, between
	//                                                aEnd and bEnd at B, afterwards off (intensity 0)
	//   MGIP_LIGHT_STATE=A|B|off                     pins one state (used for the converged references)
	//   MGIP_LIGHT_A=x,y,z / MGIP_LIGHT_B=x,y,z      optional position overrides (defaults inside the
	//                                                emitter room, in front of the automation camera)
	// Emits one log line whenever the active state changes so the report can state the exact render frame.
	bool RenderDevice::applyScriptedLightEvent(const RenderParams& params)
	{
		const char* script = std::getenv("MGIP_LIGHT_SCRIPT");
		const char* pinned = std::getenv("MGIP_LIGHT_STATE");
		if (script == nullptr && pinned == nullptr)
		{
			return false;
		}
		auto parsePos = [](const char* env, const glm::vec3& fallback) {
			const char* v = std::getenv(env);
			if (v == nullptr) return fallback;
			float x = 0.0f, y = 0.0f, z = 0.0f;
			if (std::sscanf(v, "%f,%f,%f", &x, &y, &z) != 3) return fallback;
			return glm::vec3(x, y, z);
		};
		const glm::vec3 pointA = parsePos("MGIP_LIGHT_A", glm::vec3(4.5f, 6.2f, -9.0f));
		const glm::vec3 pointB = parsePos("MGIP_LIGHT_B", glm::vec3(11.5f, 6.2f, -9.0f));
		const float intensity = 40.0f;
		const float range = 7.0f;

		char state = 'A';
		if (pinned != nullptr)
		{
			state = (pinned[0] == 'B' || pinned[0] == 'b') ? 'B'
			      : (pinned[0] == 'o' || pinned[0] == 'O') ? 'O' : 'A';
		}
		else
		{
			float aEnd = 1.0f, bEnd = 2.0f;
			std::sscanf(script, "%f,%f", &aEnd, &bEnd);
			const float t = params.timeSeconds;
			state = (t < aEnd) ? 'A' : (t < bEnd) ? 'B' : 'O';
		}

		m_testPointLights.clear();
		m_testPointLightMotions.clear();
		m_testSpotLights.clear();
		if (state != 'O')
		{
			shaderio::LightData light{};
			light.positionOrDirection = (state == 'A') ? pointA : pointB;
			light.color = glm::vec3(1.0f, 0.97f, 0.92f);
			light.intensity = intensity;
			light.range = range;
			light.lightType = shaderio::LLightTypePoint;
			m_testPointLights.push_back(light);
		}
		if (m_scriptedLightState != state)
		{
			m_scriptedLightState = state;
			LOGI("[LightEvent] frame_time=%.3f state=%c position=(%.2f,%.2f,%.2f) intensity=%.1f lights=%zu",
			     params.timeSeconds, state,
			     state == 'O' ? 0.0f : (state == 'A' ? pointA.x : pointB.x),
			     state == 'O' ? 0.0f : pointA.y,
			     state == 'O' ? 0.0f : (state == 'A' ? pointA.z : pointB.z),
			     state == 'O' ? 0.0f : intensity, m_testPointLights.size());
		}
		return true;
	}

	void RenderDevice::ensureTestPointLights(const RenderParams& params)
	{
		if (applyScriptedLightEvent(params))
		{
			return;
		}
		glm::vec3 minBounds(-12.0f, 0.5f, -12.0f);
		glm::vec3 maxBounds(12.0f, 6.0f, 12.0f);
		if (m_frameLightingState.sceneBounds.valid)
		{
			minBounds = m_frameLightingState.sceneBounds.min;
			maxBounds = m_frameLightingState.sceneBounds.max;
			const glm::vec3 size = glm::max(maxBounds - minBounds, glm::vec3(1.0f));
			minBounds += size * 0.08f;
			maxBounds -= size * 0.08f;
		}

		const glm::vec3 sceneMinBounds = minBounds;
		const glm::vec3 sceneMaxBounds = maxBounds;
		const glm::vec3 sceneBoundsSize = glm::max(sceneMaxBounds - sceneMinBounds, glm::vec3(1.0f));
		const float sceneBoundsEpsilon = std::max(0.1f, glm::length(sceneBoundsSize) * 0.01f);
		const bool sceneBoundsChanged =
			!m_testPointLightSceneBounds.valid ||
			glm::length(m_testPointLightSceneBounds.min - sceneMinBounds) > sceneBoundsEpsilon ||
			glm::length(m_testPointLightSceneBounds.max - sceneMaxBounds) > sceneBoundsEpsilon;

		if (sceneBoundsChanged)
		{
			m_testPointLights.clear();
			m_testPointLightMotions.clear();
			m_testPointLightSceneBounds.min = sceneMinBounds;
			m_testPointLightSceneBounds.max = sceneMaxBounds;
			m_testPointLightSceneBounds.valid = true;
		}

		if (m_frameLightingState.sceneBounds.valid && params.cameraUniforms != nullptr)
		{
			const glm::mat4 inverseView = glm::inverse(params.cameraUniforms->view);
			const glm::vec3 cameraPosition = params.cameraUniforms->cameraPosition;
			const glm::vec3 cameraForward = -glm::normalize(glm::vec3(inverseView[2]));
			const float sceneDiagonal = glm::length(sceneBoundsSize);
			const float focusDistance = glm::clamp(sceneDiagonal * 0.08f, 8.0f, 35.0f);
			const float fieldRadius = glm::clamp(sceneDiagonal * 0.16f, 14.0f, 70.0f);
			const glm::vec3 focus = glm::clamp(cameraPosition + cameraForward * focusDistance, sceneMinBounds,
			                                   sceneMaxBounds);
			const glm::vec3 halfExtent(fieldRadius, std::max(6.0f, fieldRadius * 0.45f), fieldRadius);
			const glm::vec3 localMin = glm::max(sceneMinBounds, focus - halfExtent);
			const glm::vec3 localMax = glm::min(sceneMaxBounds, focus + halfExtent);
			if (glm::all(glm::greaterThan(localMax - localMin, glm::vec3(0.25f))))
			{
				minBounds = localMin;
				maxBounds = localMax;
			}
		}

		std::mt19937 rng(0x5EED1234u);
		std::uniform_real_distribution<float> unit(0.0f, 1.0f);
		std::uniform_real_distribution<float> phaseDistribution(0.0f, 6.28318530718f);
		std::uniform_real_distribution<float> speedDistribution(0.25f, 1.2f);
		std::uniform_real_distribution<float> amplitudeDistribution(0.06f, 0.18f);

		const glm::vec3 boundsSize = glm::max(maxBounds - minBounds, glm::vec3(1.0f));
		if (m_testPointLights.empty())
		{
			m_testPointLights.reserve(kTestPointLightCount);
			m_testPointLightMotions.reserve(kTestPointLightCount);
			for (uint32_t i = 0; i < kTestPointLightCount; ++i)
			{
				TestPointLightMotion motion{};
				motion.baseT = glm::vec3(unit(rng), unit(rng), unit(rng));
				motion.phase = glm::vec3(phaseDistribution(rng), phaseDistribution(rng), phaseDistribution(rng));
				motion.speed = glm::vec3(speedDistribution(rng), speedDistribution(rng), speedDistribution(rng));
				motion.amplitude = boundsSize * glm::vec3(amplitudeDistribution(rng), amplitudeDistribution(rng),
				                                          amplitudeDistribution(rng));
				motion.radiusT = unit(rng);
				motion.intensityT = unit(rng);
				m_testPointLightMotions.push_back(motion);

				shaderio::LightData light{};
				light.positionOrDirection = glm::mix(minBounds, maxBounds, motion.baseT);
				light.color = glm::vec3(0.35f + unit(rng) * 0.65f,
				                        0.35f + unit(rng) * 0.65f,
				                        0.35f + unit(rng) * 0.65f);
				light.spotDirection = glm::vec3(0.0f, -1.0f, 0.0f);
				light.spotInnerAngle = 0.0f;
				light.lightType = shaderio::LLightTypePoint;
				light.spotOuterAngle = 0.0f;
				m_testPointLights.push_back(light);
			}

			m_testSpotLights.clear();
			LOGI("Generated %zu animated random point lights for LightCoarseCulling", m_testPointLights.size());
		}

		const float time = params.debugOptions.freezeTestPointLights ? 0.0f : params.timeSeconds;
		const float maxRadius = std::max(0.1f, params.debugOptions.pointLightMaxRadius);
		const float minRadius = std::min(maxRadius, std::max(0.25f, maxRadius * 0.35f));
		const float intensityScale = std::max(0.0f, params.debugOptions.pointLightIntensityScale);
		for (size_t i = 0; i < m_testPointLights.size() && i < m_testPointLightMotions.size(); ++i)
		{
			const TestPointLightMotion& motion = m_testPointLightMotions[i];
			const glm::vec3 basePosition = glm::mix(minBounds, maxBounds, motion.baseT);
			const glm::vec3 offset(
				std::sin(time * motion.speed.x + motion.phase.x) * motion.amplitude.x,
				std::sin(time * motion.speed.y + motion.phase.y) * motion.amplitude.y,
				std::cos(time * motion.speed.z + motion.phase.z) * motion.amplitude.z);
			m_testPointLights[i].positionOrDirection = glm::clamp(basePosition + offset, minBounds, maxBounds);
			m_testPointLights[i].range = glm::mix(minRadius, maxRadius, motion.radiusT);
			m_testPointLights[i].intensity = glm::mix(8.0f, 26.0f, motion.intensityT) * intensityScale;
		}
	}

	std::array<glm::vec3, 8> RenderDevice::computePerspectiveFrustumCorners(
		const shaderio::CameraUniforms& cameraUniforms,
		float nearDistance,
		float farDistance) const
	{
		const glm::mat4 inverseView = glm::inverse(cameraUniforms.view);
		const glm::vec3 position = cameraUniforms.cameraPosition;
		const glm::vec3 right = glm::normalize(glm::vec3(inverseView[0]));
		const glm::vec3 up = glm::normalize(glm::vec3(inverseView[1]));
		const glm::vec3 forward = -glm::normalize(glm::vec3(inverseView[2]));

		const float tanHalfFovX = 1.0f / std::abs(cameraUniforms.projection[0][0]);
		const float tanHalfFovY = 1.0f / std::abs(cameraUniforms.projection[1][1]);

		const float nearHalfWidth = nearDistance * tanHalfFovX;
		const float nearHalfHeight = nearDistance * tanHalfFovY;
		const float farHalfWidth = farDistance * tanHalfFovX;
		const float farHalfHeight = farDistance * tanHalfFovY;

		const glm::vec3 nearCenter = position + forward * nearDistance;
		const glm::vec3 farCenter = position + forward * farDistance;

		return {
			{
				nearCenter - right * nearHalfWidth - up * nearHalfHeight,
				nearCenter + right * nearHalfWidth - up * nearHalfHeight,
				nearCenter - right * nearHalfWidth + up * nearHalfHeight,
				nearCenter + right * nearHalfWidth + up * nearHalfHeight,
				farCenter - right * farHalfWidth - up * farHalfHeight,
				farCenter + right * farHalfWidth - up * farHalfHeight,
				farCenter - right * farHalfWidth + up * farHalfHeight,
				farCenter + right * farHalfWidth + up * farHalfHeight,
			}
		};
	}

	std::array<glm::vec3, 8> RenderDevice::computeOrthoFrustumCorners(const glm::mat4& inverseViewProjection) const
	{
		const clipspace::ProjectionConvention projectionConvention =
			clipspace::getProjectionConvention(toClipSpaceBackend(m_backend));
		const std::array<glm::vec3, 8> clipCorners{
			{
				{-1.0f, -1.0f, projectionConvention.ndcNearZ},
				{1.0f, -1.0f, projectionConvention.ndcNearZ},
				{-1.0f, 1.0f, projectionConvention.ndcNearZ},
				{1.0f, 1.0f, projectionConvention.ndcNearZ},
				{-1.0f, -1.0f, projectionConvention.ndcFarZ},
				{1.0f, -1.0f, projectionConvention.ndcFarZ},
				{-1.0f, 1.0f, projectionConvention.ndcFarZ},
				{1.0f, 1.0f, projectionConvention.ndcFarZ},
			}
		};

		std::array<glm::vec3, 8> worldCorners{};
		for (size_t i = 0; i < clipCorners.size(); ++i)
		{
			const glm::vec4 world = inverseViewProjection * glm::vec4(clipCorners[i], 1.0f);
			worldCorners[i] = glm::vec3(world) / world.w;
		}
		return worldCorners;
	}

	shaderio::LightCullingUniforms RenderDevice::buildLightCullingUniforms(const RenderParams& params) const
	{
		shaderio::LightCullingUniforms uniforms{};
		const rhi::Extent2D extent = m_swapchainDependent.sceneResources.getSize();

		shaderio::CameraUniforms camera{};
		if (params.cameraUniforms != nullptr)
		{
			camera = *params.cameraUniforms;
		}
		else
		{
			camera.view = glm::lookAt(glm::vec3(8.0f, 2.0f, 0.0f), glm::vec3(0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
			camera.projection = clipspace::makePerspectiveProjection(
				glm::radians(45.0f), 16.0f / 9.0f, 0.1f, 100.0f,
				clipspace::getProjectionConvention(toClipSpaceBackend(m_backend)));
			camera.viewProjection = camera.projection * camera.view;
			camera.inverseViewProjection = glm::inverse(camera.viewProjection);
			camera.unjitteredViewProjection = camera.viewProjection;
			camera.unjitteredInverseViewProjection = camera.inverseViewProjection;
			camera.prevUnjitteredViewProjection = camera.viewProjection;
			camera.prevJitteredViewProjection = camera.viewProjection;
			camera.cameraPosition = glm::vec3(8.0f, 2.0f, 0.0f);
		}

		const clipspace::ProjectionConvention projectionConvention =
			clipspace::getProjectionConvention(toClipSpaceBackend(m_backend));
		const float nearPlane = std::abs(
			clipspace::extractNearPlane(camera.projection, projectionConvention));
		const float farPlane = std::abs(clipspace::extractFarPlane(camera.projection, projectionConvention));

		uniforms.screenSizeAndClipPlanes = glm::vec4(
			static_cast<float>(extent.width),
			static_cast<float>(extent.height),
			nearPlane,
			farPlane);
		uniforms.viewMatrix = camera.view;
		uniforms.projectionMatrix = camera.projection;
		uniforms.invProjectionMatrix = glm::inverse(camera.projection);
		return uniforms;
	}

	shaderio::GPUCullingUniforms RenderDevice::buildGPUCullingUniforms(const RenderParams& params,
	                                                                   uint32_t objectCount) const
	{
		shaderio::GPUCullingUniforms uniforms{};
		const rhi::Extent2D screenExtent = m_swapchainDependent.sceneResources.getSize();
		const rhi::Extent2D pyramidExtent = m_swapchainDependent.sceneResources.getDepthPyramidExtent();
		const uint32_t mipCount =
			std::min<uint32_t>(m_swapchainDependent.sceneResources.getDepthPyramidMipCount(),
			                   shaderio::LDepthPyramidMaxMips);

		shaderio::CameraUniforms camera{};
		const shaderio::CameraUniforms* cullCamera =
			params.cullingCameraUniforms != nullptr ? params.cullingCameraUniforms : params.cameraUniforms;
		if (cullCamera != nullptr)
		{
			camera = *cullCamera;
		}
		else
		{
			camera.view = glm::lookAt(glm::vec3(8.0f, 2.0f, 0.0f), glm::vec3(0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
			camera.projection = clipspace::makePerspectiveProjection(
				glm::radians(45.0f), 16.0f / 9.0f, 0.1f, 100.0f,
				clipspace::getProjectionConvention(toClipSpaceBackend(m_backend)));
			camera.viewProjection = camera.projection * camera.view;
			camera.inverseViewProjection = glm::inverse(camera.viewProjection);
			camera.unjitteredViewProjection = camera.viewProjection;
			camera.unjitteredInverseViewProjection = camera.inverseViewProjection;
			camera.prevUnjitteredViewProjection = camera.viewProjection;
			camera.prevJitteredViewProjection = camera.viewProjection;
			camera.cameraPosition = glm::vec3(8.0f, 2.0f, 0.0f);
		}

		const glm::mat4 inverseView = glm::inverse(camera.view);
		const auto frustumPlanes = extractFrustumPlanes(camera.viewProjection);

		uniforms.viewMatrix = camera.view;
		uniforms.projectionMatrix = camera.projection;
		uniforms.viewProjectionMatrix = camera.viewProjection;
		for (uint32_t planeIndex = 0; planeIndex < shaderio::LGPUCullingFrustumPlaneCount; ++planeIndex)
		{
			uniforms.frustumPlanes[planeIndex] = frustumPlanes[planeIndex];
		}
		uniforms.cameraRight = glm::vec4(glm::normalize(glm::vec3(inverseView[0])), 0.0f);
		uniforms.cameraUp = glm::vec4(glm::normalize(glm::vec3(inverseView[1])), 0.0f);
		uniforms.screenSizeAndPyramidSize =
			glm::vec4(static_cast<float>(screenExtent.width),
			          static_cast<float>(screenExtent.height),
			          static_cast<float>(pyramidExtent.width),
			          static_cast<float>(pyramidExtent.height));
		uniforms.cullingInfo = glm::vec4(static_cast<float>(objectCount),
		                                 static_cast<float>(mipCount),
		                                 params.debugOptions.enableGPUOcclusionCulling ? 1.0f : 0.0f,
		                                 2e-3f);
		const bool meshletCulling =
			params.gpuDrivenSceneView != nullptr
			&& params.gpuDrivenSceneView->gpuCullMeshletBuffer.isValid()
			&& params.gpuDrivenSceneView->gpuCullSceneObjectBuffer.isValid();
		uniforms.cullingControls = glm::vec4(params.debugOptions.enableGPUFrustumCulling ? 1.0f : 0.0f,
		                                     params.debugOptions.enableGPUOcclusionCulling ? 1.0f : 0.0f,
		                                     meshletCulling ? 1.0f : 0.0f,
		                                     (meshletCulling && params.debugOptions.enableGPUMeshletConeCulling)
			                                     ? 1.0f
			                                     : 0.0f);
		uniforms.cameraPositionAndMeshletInfo = glm::vec4(camera.cameraPosition, 0.0f);
		if (std::getenv("MGIP_CAM_TRACE") != nullptr)
		{
			static int logged = 0;
			if (logged < 2)
			{
				++logged;
				LOGI("[CamTrace] pos=(%.2f,%.2f,%.2f) vpRow3=(%.3f,%.3f,%.3f,%.3f) proj11=%.3f",
				     camera.cameraPosition.x, camera.cameraPosition.y, camera.cameraPosition.z,
				     camera.viewProjection[3][0], camera.viewProjection[3][1],
				     camera.viewProjection[3][2], camera.viewProjection[3][3],
				     camera.projection[1][1]);
			}
		}
		if (std::getenv("MGIP_CULL_TRACE") != nullptr)
		{
			static int logged = 0;
			if (logged < 3)
			{
				++logged;
				LOGI("[CullTrace] uniforms objectCount=%.0f frustum=%.0f occlusion=%.0f meshlet=%.0f cone=%.0f "
				     "meshletBuf=%d sceneObjBuf=%d",
				     uniforms.cullingInfo.x, uniforms.cullingControls.x, uniforms.cullingControls.y,
				     uniforms.cullingControls.z, uniforms.cullingControls.w,
				     (params.gpuDrivenSceneView != nullptr
				      && params.gpuDrivenSceneView->gpuCullMeshletBuffer.isValid()) ? 1 : 0,
				     (params.gpuDrivenSceneView != nullptr
				      && params.gpuDrivenSceneView->gpuCullSceneObjectBuffer.isValid()) ? 1 : 0);
			}
		}
		return uniforms;
	}

	shaderio::ShadowCullPushConstants RenderDevice::buildShadowCullPushConstants(
		uint32_t cascadeIndex, uint32_t objectCount) const
	{
		shaderio::ShadowCullPushConstants pushConstants{};
		const shaderio::ShadowUniforms* shadowUniforms = m_csmShadowResources.getShadowUniformsData();
		if (shadowUniforms == nullptr || cascadeIndex >= shaderio::LCascadeCount)
		{
			return pushConstants;
		}

		const CSMShadowResources::CascadeData& cascadeData = m_csmShadowResources.getCascadeData(cascadeIndex);
		const auto& frustumPlanes = cascadeData.cullingPlanes;
		for (uint32_t planeIndex = 0; planeIndex < shaderio::LGPUCullingFrustumPlaneCount; ++planeIndex)
		{
			pushConstants.frustumPlanes[planeIndex] = frustumPlanes[planeIndex];
		}
		pushConstants.objectCount = objectCount;
		return pushConstants;
	}

	RenderDevice::FrameLightingState RenderDevice::buildFrameLightingState(const RenderParams& params) const
	{
		FrameLightingState state{};
		const shaderio::CameraUniforms fallbackCamera{
			.view = glm::lookAt(glm::vec3(8.0f, 2.0f, 0.0f), glm::vec3(0.0f), glm::vec3(0.0f, 1.0f, 0.0f)),
			.projection = [this]
			{
				return clipspace::makePerspectiveProjection(
					glm::radians(45.0f), 16.0f / 9.0f, 0.1f, 100.0f,
					clipspace::getProjectionConvention(toClipSpaceBackend(m_backend)));
			}(),
			.viewProjection = glm::mat4(1.0f),
			.inverseViewProjection = glm::mat4(1.0f),
			.prevView = glm::mat4(1.0f),
			.prevProjection = glm::mat4(1.0f),
			.prevViewProjection = glm::mat4(1.0f),
			.unjitteredViewProjection = glm::mat4(1.0f),
			.unjitteredInverseViewProjection = glm::mat4(1.0f),
			.prevUnjitteredViewProjection = glm::mat4(1.0f),
			.prevJitteredViewProjection = glm::mat4(1.0f),
			.cameraPosition = glm::vec3(8.0f, 2.0f, 0.0f),
			.shadowConstantBias = 0.0f,
			.shadowDirectionAndSlopeBias = glm::vec4(0.0f),
		};

		const shaderio::CameraUniforms* lightCamera =
			params.cullingCameraUniforms != nullptr ? params.cullingCameraUniforms : params.cameraUniforms;
		shaderio::CameraUniforms camera = lightCamera != nullptr ? *lightCamera : fallbackCamera;
		if (lightCamera == nullptr)
		{
			camera.viewProjection = camera.projection * camera.view;
			camera.inverseViewProjection = glm::inverse(camera.viewProjection);
			camera.unjitteredViewProjection = camera.viewProjection;
			camera.unjitteredInverseViewProjection = camera.inverseViewProjection;
			camera.prevUnjitteredViewProjection = camera.viewProjection;
			camera.prevJitteredViewProjection = camera.viewProjection;
			camera.shadowConstantBias = 0.0f;
			camera.shadowDirectionAndSlopeBias = glm::vec4(0.0f);
		}

		state.sceneBounds = computeSceneBounds(params.gltfModel, params.gpuDrivenSceneView);

		const glm::vec3 lightTravelDir = glm::normalize(params.lightSettings.direction);
		const glm::vec3 dirToLight = -lightTravelDir;
		const bool observerFrozen = params.cullingCameraUniforms != nullptr;
		if (params.debugOptions.enabled || observerFrozen)
		{
			// Legacy single-shadow fitting is retained only for debug visualization.
			// Use the stable camera contract so TAA jitter cannot move the overlay.
			const shaderio::CameraUniforms shadowFitCamera =
				makeUnjitteredShadowFitCamera(camera);
			const clipspace::ProjectionConvention projectionConvention =
				clipspace::getProjectionConvention(toClipSpaceBackend(m_backend));
			const float cameraNear = std::abs(
				clipspace::extractNearPlane(shadowFitCamera.projection, projectionConvention));
			const float cameraFar =
				std::abs(clipspace::extractFarPlane(shadowFitCamera.projection, projectionConvention));
			state.shadowDistance = glm::clamp(params.lightSettings.shadowDistance, cameraNear + 0.5f,
			                                  std::max(cameraFar, cameraNear + 1.0f));
			state.viewFrustumCorners = clipspace::isOrthographicProjection(shadowFitCamera.projection)
				? computeOrthoFrustumCorners(shadowFitCamera.inverseViewProjection)
				: computePerspectiveFrustumCorners(shadowFitCamera, cameraNear, state.shadowDistance);

			std::array<glm::vec3, 8> shadowFitCorners = state.viewFrustumCorners;
			if (state.sceneBounds.valid)
			{
				shadowFitCorners = {
				{
					{state.sceneBounds.min.x, state.sceneBounds.min.y, state.sceneBounds.min.z},
					{state.sceneBounds.max.x, state.sceneBounds.min.y, state.sceneBounds.min.z},
					{state.sceneBounds.min.x, state.sceneBounds.max.y, state.sceneBounds.min.z},
					{state.sceneBounds.max.x, state.sceneBounds.max.y, state.sceneBounds.min.z},
					{state.sceneBounds.min.x, state.sceneBounds.min.y, state.sceneBounds.max.z},
					{state.sceneBounds.max.x, state.sceneBounds.min.y, state.sceneBounds.max.z},
					{state.sceneBounds.min.x, state.sceneBounds.max.y, state.sceneBounds.max.z},
					{state.sceneBounds.max.x, state.sceneBounds.max.y, state.sceneBounds.max.z},
				}
			};
			}

			glm::vec3 center(0.0f);
			for (const glm::vec3& corner : shadowFitCorners)
			{
				center += corner;
			}
			center /= static_cast<float>(shadowFitCorners.size());

			const glm::vec3 upReference =
				std::abs(lightTravelDir.y) > 0.95f ? glm::vec3(0.0f, 0.0f, 1.0f) : glm::vec3(0.0f, 1.0f, 0.0f);

			float radius = 0.0f;
			for (const glm::vec3& corner : shadowFitCorners)
			{
				radius = std::max(radius, glm::length(corner - center));
			}
			radius = std::max(radius, 5.0f);

			state.lightAnchor = center;
			const glm::vec3 lightPosition = center - lightTravelDir * (radius + 10.0f);
			const glm::mat4 lightView = glm::lookAt(lightPosition, center, upReference);

			glm::vec3 minExtents(std::numeric_limits<float>::max());
			glm::vec3 maxExtents(std::numeric_limits<float>::lowest());
			for (const glm::vec3& corner : shadowFitCorners)
			{
				const glm::vec3 lightSpace = glm::vec3(lightView * glm::vec4(corner, 1.0f));
				minExtents = glm::min(minExtents, lightSpace);
				maxExtents = glm::max(maxExtents, lightSpace);
			}

			const float xyExtent = std::max(maxExtents.x - minExtents.x, maxExtents.y - minExtents.y) * 0.5f + 2.0f;
			glm::vec2 lightSpaceCenter((minExtents.x + maxExtents.x) * 0.5f, (minExtents.y + maxExtents.y) * 0.5f);
			const float texelWorldSize = (xyExtent * 2.0f) / static_cast<float>(SceneResources::kShadowMapSize);
			lightSpaceCenter = glm::floor(lightSpaceCenter / texelWorldSize) * texelWorldSize;

			minExtents.x = lightSpaceCenter.x - xyExtent;
			maxExtents.x = lightSpaceCenter.x + xyExtent;
			minExtents.y = lightSpaceCenter.y - xyExtent;
			maxExtents.y = lightSpaceCenter.y + xyExtent;
			minExtents.z -= radius * 2.0f + 20.0f;
			maxExtents.z += 20.0f;

			const glm::mat4 lightProjection = clipspace::makeOrthographicProjection(
				minExtents.x, maxExtents.x, minExtents.y, maxExtents.y, -maxExtents.z, -minExtents.z,
				projectionConvention);
			state.shadowCamera.view = lightView;
			state.shadowCamera.projection = lightProjection;
			state.shadowCamera.viewProjection = lightProjection * lightView;
			state.shadowCamera.inverseViewProjection = glm::inverse(state.shadowCamera.viewProjection);
			state.shadowCamera.unjitteredViewProjection = state.shadowCamera.viewProjection;
			state.shadowCamera.unjitteredInverseViewProjection = state.shadowCamera.inverseViewProjection;
			state.shadowCamera.prevUnjitteredViewProjection = state.shadowCamera.viewProjection;
			state.shadowCamera.prevJitteredViewProjection = state.shadowCamera.viewProjection;
			state.shadowCamera.cameraPosition = lightPosition;
			// shader.shadow applies only a caster world-normal offset. Receiver depthBias
			// is converted with the selected cascade's invDepthRange in the lighting shader,
			// so forwarding it through the shadow camera would apply it twice in mixed units.
			state.shadowCamera.shadowConstantBias = 0.0f;
			state.shadowCamera.shadowDirectionAndSlopeBias =
				glm::vec4(dirToLight, std::max(params.lightSettings.normalBias, 0.0f));
			state.shadowFrustumCorners = computeOrthoFrustumCorners(glm::inverse(state.shadowCamera.viewProjection));
		}

		// Populate CSM cascade matrices and split distances for LightParams
		const shaderio::ShadowUniforms* shadowData = m_csmShadowResources.getShadowUniformsData();
		for (int i = 0; i < shaderio::LCascadeCount; ++i)
		{
			state.lightParams.worldToShadow[i] = shadowData->cascadeViewProjection[i];
		}
		const shaderio::CascadeShadowParams& sourceCascadeParams = shadowData->cascadeSplitDistances;
		shaderio::CascadeShadowParams& lightingCascadeParams = state.lightParams.cascadeSplitDistances;
		lightingCascadeParams.x = sourceCascadeParams.x;
		lightingCascadeParams.y = sourceCascadeParams.y;
		lightingCascadeParams.z = sourceCascadeParams.z;
		lightingCascadeParams.w = sourceCascadeParams.w;
		lightingCascadeParams.invDepthRange = sourceCascadeParams.invDepthRange;
		lightingCascadeParams.worldTexelSize = sourceCascadeParams.worldTexelSize;
		state.lightParams.lightDirectionAndShadowStrength =
			glm::vec4(dirToLight, params.lightSettings.shadowStrength);
		state.lightParams.lightColorAndNormalBias = glm::vec4(params.lightSettings.color,
		                                                      params.lightSettings.normalBias);
		state.lightParams.ambientColorAndTexelSize =
			glm::vec4(params.lightSettings.ambient,
			          1.0f / static_cast<float>(m_csmShadowResources.getCascadeResolution()));
		state.lightParams.shadowMetrics = glm::vec4(
			1.0f / static_cast<float>(m_csmShadowResources.getCascadeResolution()),
			params.lightSettings.depthBias,
			params.lightSettings.normalBias,
			static_cast<float>(m_csmShadowResources.getCascadeCount()));
		state.lightParams.iblParams = glm::vec4(
			params.debugOptions.enableIBL ? 1.0f : 0.0f,
			params.debugOptions.iblIntensity,
			static_cast<float>(m_device.iblEnvironmentMipCount > 0 ? m_device.iblEnvironmentMipCount - 1u : 0u),
			m_device.iblEnvironmentLoaded ? 1.0f : 0.0f);
		state.lightParams.iblDebugInfo = glm::vec4(static_cast<float>(params.debugOptions.iblDebugMode), 0.0f, 0.0f,
		                                           0.0f);
		state.lightParams.phase7Info = glm::vec4(0.0f);
		return state;
	}

	void RenderDevice::buildDebugDrawList(const RenderParams& params)
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.BuildDebugDrawList");
		m_debugDrawList.clear();
		if (!params.debugOptions.enabled)
		{
			return;
		}

		if (params.debugOptions.showSceneBounds)
		{
			m_debugDrawList.addAabb(m_frameLightingState.sceneBounds, glm::vec4(0.20f, 0.85f, 0.35f, 0.90f));
		}
		if (params.debugOptions.showShadowFrustum)
		{
			m_debugDrawList.addFrustum(m_frameLightingState.shadowFrustumCorners,
			                           glm::vec4(0.95f, 0.75f, 0.20f, 0.90f));
		}
		if (params.debugOptions.showViewFrustum)
		{
			m_debugDrawList.addFrustum(m_frameLightingState.viewFrustumCorners, glm::vec4(0.25f, 0.65f, 1.00f, 0.85f));
		}
		if (params.debugOptions.showLightDirection)
		{
			m_debugDrawList.addArrow(m_frameLightingState.lightAnchor, glm::normalize(params.lightSettings.direction),
			                         6.0f,
			                         glm::vec4(1.00f, 0.55f, 0.10f, 0.95f));
		}
		if (params.debugOptions.enablePointLights && params.debugOptions.showPointLights)
		{
			float markerRadius = 0.18f;
			if (m_frameLightingState.sceneBounds.valid)
			{
				const glm::vec3 boundsSize = glm::max(
					m_frameLightingState.sceneBounds.max - m_frameLightingState.sceneBounds.min,
					glm::vec3(1.0f));
				markerRadius = glm::clamp(glm::length(boundsSize) * 0.0025f, 0.18f, 1.5f);
			}
			for (const shaderio::LightData& light : m_testPointLights)
			{
				const glm::vec4 color(light.color, 0.85f);
				m_debugDrawList.addSphere(light.positionOrDirection, markerRadius, color, 12);
				m_debugDrawList.addSphere(light.positionOrDirection, light.range, glm::vec4(light.color, 0.22f), 24);
			}
		}
		const shaderio::CameraUniforms* cullDistCamera =
			params.cullingCameraUniforms != nullptr ? params.cullingCameraUniforms : params.cameraUniforms;
		if (params.debugOptions.showCullDistance && cullDistCamera != nullptr)
		{
			m_debugDrawList.addSphere(cullDistCamera->cameraPosition, params.debugOptions.cullDistance,
			                          glm::vec4(0.95f, 0.20f, 0.30f, 0.70f), 48);
		}
	}

	void RenderDevice::prebuildRequiredPipelineVariants()
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.PrebuildPipelines");
		createPrebuiltGraphicsPipelineVariants();
		if (m_backend != rhi::BackendType::d3d12)
		{
			createPrebuiltComputePipelineVariant();
		}
		createGPUCullingPipeline();
		createShadowCullingPipeline();
	}

	void RenderDevice::createPrebuiltGraphicsPipelineVariants()
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.CreateGraphicsPipelines");
		if (m_backend != rhi::BackendType::d3d12)
		{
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
			*m_device.device, vertSpirvCode, vertSpirvSize, "prebuilt-raster-vertex");
		const rhi::ShaderLibraryHandle fragLibrary =
			vertSpirvCode == fragSpirvCode && vertSpirvSize == fragSpirvSize
				? vertLibrary
				: loadEmbeddedSpirvLibrary(
					*m_device.device, fragSpirvCode, fragSpirvSize, "prebuilt-raster-fragment");

		ASSERT(!m_perFrame.frameUserData.empty(), "Per-frame resources must exist before graphics pipeline creation");
		const rhi::ArgumentLayoutHandle materialLayout =
            m_device.device->getArgumentTableLayout(m_materials.materialArgumentTable);
        const rhi::ArgumentLayoutHandle sceneLayout = m_device.device->getArgumentTableLayout(
            m_perFrame.frameUserData.front().sceneArgumentTable);
        ASSERT(materialLayout.isValid() && sceneLayout.isValid(),
		       "Prebuilt graphics pipelines require argument tables");

		const rhi::ShaderReflectionData rasterReflection = buildRasterShaderReflection();
		const std::vector<rhi::RootBindingDesc> rootBindings =
			rhi::derivePipelineRootBindings(rasterReflection);
		const std::array<rhi::ArgumentLayoutHandle, 2> graphicsArgumentLayouts{
			{
				materialLayout,
				sceneLayout,
			}
		};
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
				(m_swapchainDependent.sceneResources.getColorFormat()),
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
				.depthFormat = (m_swapchainDependent.sceneResources.getDepthFormat()),
			},
			.bindingSchema = graphicsBindingSchema.view(),
		};
		graphicsDesc.rasterState.topology = rhi::PrimitiveTopology::triangleList;
		graphicsDesc.rasterState.cullMode = rhi::CullMode::none;
		graphicsDesc.rasterState.frontFace = rhi::FrontFace::counterClockwise;
		graphicsDesc.rasterState.sampleCount = rhi::SampleCount::count1;

		graphicsDesc.specializationVariant = 1;
		const PipelineHandle graphicsPipelineWithTexture = m_device.device->createGraphicsPipeline(graphicsDesc);
		m_device.prebuiltPipelines.graphicsTextured = graphicsPipelineWithTexture;

		graphicsDesc.specializationVariant = 0;
		shaderStages[1].specializationVariant = 0;
		// Non-textured variant: useTexture = false (uint32_t = 4 bytes; Specialization constant)
		uint32_t useTextureFalse = uint32_t{0};
		rhi::SpecializationConstant specConstantFalse(
			0, 0, sizeof(uint32_t), rhi::SpecializationConstantType::boolean);
		rhi::SpecializationData specDataFalse{std::as_bytes(std::span{&useTextureFalse, 1})};
		shaderStages[1].specializationData = specDataFalse;
		shaderStages[1].specializationConstants = std::span{&specConstantFalse, 1};
		const PipelineHandle graphicsPipelineWithoutTexture = m_device.device->createGraphicsPipeline(graphicsDesc);
		m_device.prebuiltPipelines.graphicsNonTextured = graphicsPipelineWithoutTexture;
		}

		// Create GBuffer pipeline layout with uniform buffer bindings
		{
			// Set 1: Camera uniform buffer layout (dynamic)
			std::vector<rhi::ArgumentBinding> cameraLayoutEntries{
				makeArgumentBinding(shaderio::LBindCamera, rhi::BindlessResourceType::uniformBufferDynamic, 1,
				                    rhi::ResourceVisibility::allGraphics),
				makeArgumentBinding(shaderio::LBindLighting, rhi::BindlessResourceType::uniformBuffer, 1,
				                    rhi::ResourceVisibility::fragment),
				makeArgumentBinding(shaderio::LBindLightCulling, rhi::BindlessResourceType::uniformBuffer, 1,
				                    rhi::ResourceVisibility::compute),
				makeArgumentBinding(shaderio::LBindPostProcess, rhi::BindlessResourceType::uniformBufferDynamic, 1,
				                    rhi::ResourceVisibility::fragment),
			};

			// One shared camera ArgumentLayout, a per-frame ArgumentTable. Dynamic-ness of the
			// camera/post-process UBOs comes from the layout (dynamicBindings), so the writes use
			// the plain uniformBuffer type and updateArgumentTable emits the *_DYNAMIC descriptor.
			const rhi::ArgumentLayoutHandle cameraLayout = createArgumentLayoutFromBindings(
				cameraLayoutEntries, "gbuffer-camera");
			const std::array<rhi::ArgumentBinding, 1> geometryCameraLayoutEntries{{
				makeArgumentBinding(shaderio::LBindCamera,
				                    rhi::BindlessResourceType::uniformBufferDynamic, 1,
				                    rhi::ResourceVisibility::allGraphics),
			}};
			const rhi::ArgumentLayoutHandle geometryCameraLayout =
				m_backend == rhi::BackendType::metal
					? createArgumentLayoutFromBindings(
						geometryCameraLayoutEntries, "metal-geometry-camera")
					: cameraLayout;
			for (uint32_t i = 0; i < m_perFrame.frameUserData.size(); ++i)
			{
				PerFrameResources::FrameUserData& fud = m_perFrame.frameUserData[i];
				const rhi::ArgumentTableHandle cameraTable = m_device.device->createArgumentTable(rhi::ArgumentTableCreateDesc{.layout = cameraLayout, .lifetime = rhi::ArgumentTableLifetime::persistent});
				fud.cameraArgumentTable = createArgumentTable(ArgumentTableDesc{
					.slot = ArgumentSlot::shaderSpecific,
					.layout = cameraLayout,
					.table = cameraTable,
					.primaryLogicalIndex = shaderio::LBindCamera,
					.debugName = "gbuffer-camera",
				});

				const std::array<rhi::ArgumentWrite, 4> cameraWrites{
					{
						rhi::ArgumentWrite{
							.binding = shaderio::LBindCamera, .type = rhi::ArgumentType::uniformBuffer,
							.buffer = fud.transientBufferRHI, .offset = 0, .size = sizeof(shaderio::CameraUniforms)
						},
						rhi::ArgumentWrite{
							.binding = shaderio::LBindLighting, .type = rhi::ArgumentType::uniformBuffer,
							.buffer = fud.lightingBufferRHI, .offset = 0, .size = sizeof(shaderio::LightingUniforms)
						},
						rhi::ArgumentWrite{
							.binding = shaderio::LBindLightCulling, .type = rhi::ArgumentType::uniformBuffer,
							.buffer = fud.lightCullingBufferRHI, .offset = 0,
							.size = sizeof(shaderio::LightCullingUniforms)
						},
						rhi::ArgumentWrite{
							.binding = shaderio::LBindPostProcess, .type = rhi::ArgumentType::uniformBuffer,
							.buffer = fud.transientBufferRHI, .offset = 0, .size = sizeof(shaderio::PostProcessUniforms)
						},
					}
				};
				m_device.device->updateArgumentTable(cameraTable, cameraWrites);
			}

			// Set 2: Draw uniform buffer (dynamic). One shared ArgumentLayout, per-frame table.
			std::vector<rhi::ArgumentBinding> drawLayoutEntries{
				makeArgumentBinding(shaderio::LBindDrawModel, rhi::BindlessResourceType::uniformBufferDynamic, 1,
				                    rhi::ResourceVisibility::vertex | rhi::ResourceVisibility::fragment),
			};
			if (m_backend == rhi::BackendType::metal)
			{
				drawLayoutEntries.push_back(makeArgumentBinding(
					shaderio::LBindDrawModelMdi, rhi::BindlessResourceType::storageBuffer, 1,
					rhi::ResourceVisibility::vertex | rhi::ResourceVisibility::fragment));
			}
			const rhi::ArgumentLayoutHandle drawLayout = createArgumentLayoutFromBindings(
				drawLayoutEntries, "gbuffer-draw");
			for (uint32_t i = 0; i < m_perFrame.frameUserData.size(); ++i)
			{
				PerFrameResources::FrameUserData& fud = m_perFrame.frameUserData[i];
				const rhi::ArgumentTableHandle drawTable = m_device.device->createArgumentTable(rhi::ArgumentTableCreateDesc{.layout = drawLayout, .lifetime = rhi::ArgumentTableLifetime::persistent});
				fud.drawArgumentTable = createArgumentTable(ArgumentTableDesc{
					.slot = ArgumentSlot::shaderSpecific,
					.layout = drawLayout,
					.table = drawTable,
					.primaryLogicalIndex = shaderio::LBindDrawModel,
					.debugName = "gbuffer-draw",
				});
				const std::array<rhi::ArgumentWrite, 2> drawWrites{{
					rhi::ArgumentWrite{
						.binding = shaderio::LBindDrawModel, .type = rhi::ArgumentType::uniformBuffer,
						.buffer = fud.transientBufferRHI, .offset = 0,
						.size = sizeof(shaderio::DrawUniforms)
					},
					rhi::ArgumentWrite{
						.binding = shaderio::LBindDrawModelMdi, .type = rhi::ArgumentType::storageBuffer,
						.buffer = fud.transientBufferRHI, .offset = 0,
						.size = sizeof(shaderio::DrawUniforms)
					},
				}};
				const uint32_t drawWriteCount = m_backend == rhi::BackendType::metal ? 2u : 1u;
				m_device.device->updateArgumentTable(
					drawTable, rhi::ArgumentWriteBatch{drawWrites.data(), drawWriteCount});
			}

			// MDI draw-data: one shared storage-buffer ArgumentLayout for the three per-frame MDI
			// variants and all CSM cascades. Descriptor sets are written lazily by the
			// ensure*MdiDrawDataBuffer / updateShadowCullingDrawDataArgumentTable paths.
			std::vector<rhi::ArgumentBinding> shadowMdiDrawLayoutEntries;
			if (m_backend == rhi::BackendType::metal)
			{
				// Slang assigns draw and drawData to Metal buffer indices 1 and 2 for this
				// shader module. Keep the unused draw binding in MDI pipelines so drawData
				// retains the module ABI; the table below supplies a harmless dummy address.
				shadowMdiDrawLayoutEntries.push_back(makeArgumentBinding(
					shaderio::LBindDrawModel, rhi::BindlessResourceType::uniformBufferDynamic, 1,
					rhi::ResourceVisibility::vertex | rhi::ResourceVisibility::fragment));
			}
			shadowMdiDrawLayoutEntries.push_back(makeArgumentBinding(
				shaderio::LBindDrawModelMdi, rhi::BindlessResourceType::storageBuffer, 1,
				rhi::ResourceVisibility::vertex | rhi::ResourceVisibility::fragment));
			const rhi::ArgumentLayoutHandle mdiDrawLayout = createArgumentLayoutFromBindings(
				shadowMdiDrawLayoutEntries, "mdi-draw");
			const auto makeMdiTable = [&](const char* name, rhi::BufferHandle dummyBuffer)
			{
				const rhi::ArgumentTableHandle table = createArgumentTable(ArgumentTableDesc{
					.slot = ArgumentSlot::shaderSpecific,
					.layout = mdiDrawLayout,
					.table = m_device.device->createArgumentTable(rhi::ArgumentTableCreateDesc{.layout = mdiDrawLayout, .lifetime = rhi::ArgumentTableLifetime::persistent}),
					.primaryLogicalIndex = shaderio::LBindDrawModelMdi,
					.debugName = name,
				});
				if (m_backend == rhi::BackendType::metal)
				{
					const std::array<rhi::ArgumentWrite, 2> dummyWrites{{
						rhi::ArgumentWrite{
							.binding = shaderio::LBindDrawModel,
							.type = rhi::ArgumentType::uniformBuffer,
							.buffer = dummyBuffer,
							.size = sizeof(shaderio::DrawUniforms),
						},
						rhi::ArgumentWrite{
							.binding = shaderio::LBindDrawModelMdi,
							.type = rhi::ArgumentType::storageBuffer,
							.buffer = dummyBuffer,
							.size = sizeof(shaderio::DrawUniforms),
						},
					}};
					m_device.device->updateArgumentTable(table, dummyWrites);
				}
				return table;
			};
			for (uint32_t i = 0; i < m_perFrame.frameUserData.size(); ++i)
			{
				PerFrameResources::FrameUserData& fud = m_perFrame.frameUserData[i];
				fud.mdiDrawArgumentTable = makeMdiTable("mdi-draw", fud.transientBufferRHI);
				fud.gbufferMdiDrawArgumentTable = makeMdiTable("gbuffer-mdi-draw", fud.transientBufferRHI);
				fud.depthMdiDrawArgumentTable = makeMdiTable("depth-mdi-draw", fud.transientBufferRHI);
				for (uint32_t cascadeIndex = 0; cascadeIndex < shaderio::LCascadeCount; ++cascadeIndex)
				{
					fud.csmShadowMdiDrawArgumentTables[cascadeIndex] =
						makeMdiTable("csm-shadow-mdi-draw", fud.transientBufferRHI);
				}

				updateMdiDrawDataArgumentTable(i);
				updateGBufferMdiDrawDataArgumentTable(i);
				updateDepthMdiDrawDataArgumentTable(i);
				updateShadowCullingDrawDataArgumentTable(i);
			}

			const rhi::ArgumentLayoutHandle materialLayout =
                m_device.device->getArgumentTableLayout(m_materials.materialArgumentTable);
            ASSERT(materialLayout.isValid(), "Material argument table must exist before graphics pipelines");
			m_device.gbufferArgumentLayouts = {materialLayout, geometryCameraLayout, drawLayout};
			m_device.mdiArgumentLayouts = {materialLayout, geometryCameraLayout, mdiDrawLayout};
			m_device.csmShadowMdiArgumentLayouts = {materialLayout, geometryCameraLayout, mdiDrawLayout};
			m_device.debugArgumentLayouts = {materialLayout, geometryCameraLayout};
			m_device.fullscreenArgumentLayouts = {materialLayout, cameraLayout};
		}

		const std::array<rhi::RootBindingDesc, 1> d3d12MdiDrawIndexRootBinding{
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
		const std::span<const rhi::RootBindingDesc> mdiDrawIndexRootBindings =
			m_backend == rhi::BackendType::d3d12
				? std::span<const rhi::RootBindingDesc>{d3d12MdiDrawIndexRootBinding}
				: std::span<const rhi::RootBindingDesc>{};

		// Create depth prepass pipelines (Opaque + AlphaTest variants)
		{
			const uint32_t* depthPrepassSpirvCode = shader_depth_prepass_slang;
			const size_t depthPrepassSpirvSize = std::size(shader_depth_prepass_slang) * sizeof(uint32_t);
			const rhi::ShaderLibraryHandle depthPrepassLibrary = loadEmbeddedSpirvLibrary(
				*m_device.device, depthPrepassSpirvCode, depthPrepassSpirvSize, "depth-prepass");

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

			const rhi::PipelineBindingSchemaStorage depthBindingSchema{m_device.gbufferArgumentLayouts};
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
					.depthFormat = (m_swapchainDependent.sceneResources.getDepthFormat()),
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
			m_depthPrepassOpaquePipeline = m_device.device->createGraphicsPipeline(depthDesc);

			uint32_t alphaTestTrue = uint32_t{1};
			rhi::SpecializationData specDataTrue{std::as_bytes(std::span{&alphaTestTrue, 1})};
			depthShaderStages[1].specializationData = specDataTrue;
			depthDesc.specializationVariant = 11;
			m_depthPrepassAlphaTestPipeline = m_device.device->createGraphicsPipeline(depthDesc);

			if (!m_device.mdiArgumentLayouts[0].isNull())
			{
				const rhi::PipelineBindingSchemaStorage depthMdiBindingSchema{
					m_device.mdiArgumentLayouts, mdiDrawIndexRootBindings};
				rhi::GraphicsPipelineDesc depthMdiDesc = depthDesc;
				std::array<rhi::ShaderEntry, 2> depthMdiShaderStages = depthMdiStages;
				depthMdiDesc.shaderStages = depthMdiShaderStages;
				depthMdiDesc.bindingSchema = depthMdiBindingSchema.view();
				depthMdiDesc.supportsGpuGeneratedCommands = true;

				depthMdiShaderStages[1].specializationData = specDataFalse;
				depthMdiShaderStages[1].specializationConstants = std::span{&specConstantAlphaTest, 1};
				depthMdiDesc.specializationVariant = 13;
				m_depthPrepassOpaqueMDIPipeline = m_device.device->createGraphicsPipeline(depthMdiDesc);

				depthMdiShaderStages[1].specializationData = specDataTrue;
				depthMdiDesc.specializationVariant = 14;
				m_depthPrepassAlphaTestMDIPipeline = m_device.device->createGraphicsPipeline(depthMdiDesc);
			}
		}

		// Create GBuffer pipelines (Opaque + AlphaTest variants)
		{
			const uint32_t* gbufferSpirvCode = shader_gbuffer_slang;
			const size_t gbufferSpirvSize = std::size(shader_gbuffer_slang) * sizeof(uint32_t);
			const rhi::ShaderLibraryHandle gbufferLibrary = loadEmbeddedSpirvLibrary(
				*m_device.device, gbufferSpirvCode, gbufferSpirvSize, "gbuffer");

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
			const std::array<rhi::BlendAttachmentState, kPackedGBufferTargetCount> gbufferBlendStates{
				{
					rhi::BlendAttachmentState{.blendEnable = false, .colorWriteMask = rhi::ColorComponentFlags::all},
					rhi::BlendAttachmentState{.blendEnable = false, .colorWriteMask = rhi::ColorComponentFlags::all},
					rhi::BlendAttachmentState{.blendEnable = false, .colorWriteMask = rhi::ColorComponentFlags::all},
				}
			};

			// Packed GBuffer formats: 3 color attachments + depth
			const std::array<rhi::TextureFormat, kPackedGBufferTargetCount> gbufferColorFormats{
				m_swapchainDependent.sceneResources.getColorFormat(0),
				m_swapchainDependent.sceneResources.getColorFormat(1),
				m_swapchainDependent.sceneResources.getColorFormat(2),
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

			const rhi::PipelineBindingSchemaStorage gbufferBindingSchema{m_device.gbufferArgumentLayouts};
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
					.depthFormat = (m_swapchainDependent.sceneResources.getDepthFormat()),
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
			m_gbufferOpaquePipeline = m_device.device->createGraphicsPipeline(gbufferGraphicsDesc);

			// Variant 1: AlphaTest (alphaTestEnabled = true)
			uint32_t alphaTestTrue = uint32_t{1};
			rhi::SpecializationData specDataTrue{std::as_bytes(std::span{&alphaTestTrue, 1})};
			gbufferShaderStages[1].specializationData = specDataTrue;
			gbufferGraphicsDesc.specializationVariant = 4; // GBuffer AlphaTest variant
			m_gbufferAlphaTestPipeline = m_device.device->createGraphicsPipeline(gbufferGraphicsDesc);

			if (!m_device.mdiArgumentLayouts[0].isNull())
			{
				const rhi::PipelineBindingSchemaStorage gbufferMdiBindingSchema{
					m_device.mdiArgumentLayouts, mdiDrawIndexRootBindings};
				rhi::GraphicsPipelineDesc gbufferMdiGraphicsDesc = gbufferGraphicsDesc;
				gbufferMdiGraphicsDesc.shaderStages = gbufferMdiShaderStages;
				gbufferMdiGraphicsDesc.bindingSchema = gbufferMdiBindingSchema.view();
				gbufferMdiGraphicsDesc.supportsGpuGeneratedCommands = true;

				gbufferMdiShaderStages[1].specializationData = specDataFalse;
				gbufferMdiShaderStages[1].specializationConstants = std::span{&specConstantAlphaTest, 1};
				gbufferMdiGraphicsDesc.specializationVariant = 15;
				m_gbufferOpaqueMDIPipeline = m_device.device->createGraphicsPipeline(gbufferMdiGraphicsDesc);

				gbufferMdiShaderStages[1].specializationData = specDataTrue;
				gbufferMdiGraphicsDesc.specializationVariant = 16;
				m_gbufferAlphaTestMDIPipeline = m_device.device->createGraphicsPipeline(gbufferMdiGraphicsDesc);
			}
		}

		// Create Shadow pipeline
		{
			const uint32_t* shadowSpirvCode = shader_shadow_slang;
			const size_t shadowSpirvSize = std::size(shader_shadow_slang) * sizeof(uint32_t);
			const rhi::ShaderLibraryHandle shadowLibrary = loadEmbeddedSpirvLibrary(
				*m_device.device, shadowSpirvCode, shadowSpirvSize, "shadow");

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
			const rhi::PipelineBindingSchemaStorage shadowBindingSchema{m_device.gbufferArgumentLayouts};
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
					.depthFormat = (m_csmShadowResources.getShadowFormat()),
				},
				.bindingSchema = shadowBindingSchema.view(),
			};
			shadowDesc.rasterState.topology = rhi::PrimitiveTopology::triangleList;
			shadowDesc.rasterState.cullMode = rhi::CullMode::none;
			shadowDesc.rasterState.frontFace = rhi::FrontFace::counterClockwise;
			shadowDesc.rasterState.sampleCount = rhi::SampleCount::count1;

			shadowDesc.specializationVariant = 6;
			m_shadowPipeline = m_device.device->createGraphicsPipeline(shadowDesc);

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
				m_device.csmShadowMdiArgumentLayouts, mdiDrawIndexRootBindings};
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
			m_csmShadowOpaquePipeline = m_device.device->createGraphicsPipeline(shadowMdiDesc);

			uint32_t alphaTestTrue = uint32_t{1};
			rhi::SpecializationData specDataTrue{std::as_bytes(std::span{&alphaTestTrue, 1})};
			shadowMdiStages[1].specializationData = specDataTrue;
			shadowMdiDesc.specializationVariant = 7;
			m_csmShadowPipeline = m_device.device->createGraphicsPipeline(shadowMdiDesc);
		}

		// Create Forward pipeline for transparent objects
		{
			const uint32_t* forwardSpirvCode = shader_forward_slang;
			const size_t forwardSpirvSize = std::size(shader_forward_slang) * sizeof(uint32_t);
			const rhi::ShaderLibraryHandle forwardLibrary = loadEmbeddedSpirvLibrary(
				*m_device.device, forwardSpirvCode, forwardSpirvSize, "forward");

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
			const rhi::TextureFormat swapchainFormat = m_swapchainDependent.swapchainImageFormat;
			const rhi::TextureFormat hdrSceneColorFormat =
				(SceneResources::kSceneColorHdrFormat);
			const rhi::TextureFormat depthFormat = (
				m_swapchainDependent.sceneResources.getDepthFormat());

			const rhi::PipelineBindingSchemaStorage forwardBindingSchema{m_device.gbufferArgumentLayouts};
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
			m_forwardPipeline = m_device.device->createGraphicsPipeline(forwardGraphicsDesc);

			if (!m_device.mdiArgumentLayouts[0].isNull())
			{
				const rhi::PipelineBindingSchemaStorage forwardMdiBindingSchema{
					m_device.mdiArgumentLayouts, mdiDrawIndexRootBindings};
				rhi::GraphicsPipelineDesc forwardMdiGraphicsDesc = forwardGraphicsDesc;
				forwardMdiGraphicsDesc.shaderStages = forwardMdiShaderStages;
				forwardMdiGraphicsDesc.renderingInfo.colorFormats = std::span{&hdrSceneColorFormat, 1};
				forwardMdiGraphicsDesc.bindingSchema = forwardMdiBindingSchema.view();
				forwardMdiGraphicsDesc.supportsGpuGeneratedCommands = true;

				forwardMdiGraphicsDesc.specializationVariant = 17;
				m_forwardMDIPipeline = m_device.device->createGraphicsPipeline(forwardMdiGraphicsDesc);
			}
		}

		// Create Debug line pipeline
		{
			const uint32_t* debugSpirvCode = shader_debug_slang;
			const size_t debugSpirvSize = std::size(shader_debug_slang) * sizeof(uint32_t);
			const rhi::ShaderLibraryHandle debugLibrary = loadEmbeddedSpirvLibrary(
				*m_device.device, debugSpirvCode, debugSpirvSize, "debug");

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
				m_device.debugArgumentLayouts, debugRootBindings};
			const rhi::PipelineBindingSchemaStorage debugCullBindingSchema{
				m_device.debugArgumentLayouts, debugRootBindings};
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
			m_debugPipeline = m_device.device->createGraphicsPipeline(debugDesc);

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
			if (m_backend != rhi::BackendType::d3d12)
			{
				m_gpuCullingDebugPipeline = m_device.device->createGraphicsPipeline(debugCullDesc);
			}
		}
	}

	void RenderDevice::initImGui(void* window)
	{
		ImGuiRhiRenderer::InitInfo rendererInfo{
			.device = m_device.device.get(),
			.swapchainFormat = m_swapchainDependent.swapchainImageFormat,
			.frameCount = getFrameResourceCount(),
			.window = window,
		};
		m_imguiRenderer.init(rendererInfo);
	}
	// createDescriptorPool() removed (D-05, plan 04-04): backend descriptor pool was only used for
	// create/destroy — no direct vkAllocateDescriptorSets consumer. Descriptor set allocation
	// now goes through VulkanDevice::m_argumentPool (ArgumentTable backend lazy-created pool).

	static void writeHostVisibleBuffer(rhi::Device& device, rhi::BufferHandle handle, const void* data,
	                                   const uint64_t size)
	{
		if (handle.isNull() || data == nullptr || size == 0)
		{
			return;
		}
		void* mapped = device.mapBuffer(handle);
		if (mapped == nullptr)
		{
			return;
		}
		std::memcpy(mapped, data, static_cast<size_t>(size));
		// cpuToGpu memory uses HOST_COHERENT; no flush required (matches VMA_MEMORY_USAGE_CPU_TO_GPU
		// path verified in TransientAllocator.cpp — persistent mapping, no flush).
	}

	static void writeHostVisibleBufferRange(rhi::Device& device, rhi::BufferHandle handle,
	                                        const uint64_t offset,
	                                        const void* data,
	                                        const uint64_t size)
	{
		if (handle.isNull() || data == nullptr || size == 0)
		{
			return;
		}
		void* mapped = device.mapBuffer(handle);
		if (mapped == nullptr)
		{
			return;
		}
		std::byte* dst = static_cast<std::byte*>(mapped) + offset;
		std::memcpy(dst, data, static_cast<size_t>(size));
		// cpuToGpu memory uses HOST_COHERENT; no flush required.
	}

	void RenderDevice::createMaterialArgumentTable()
	{
		// Create per-frame material bind groups early - needed for pipeline layout creation
		std::vector<rhi::ArgumentBinding> layoutEntries;
		if (m_backend == rhi::BackendType::metal)
		{
			layoutEntries = {
				rhi::ArgumentBinding{
					.binding = kMaterialBindlessTexturesIndex,
					.type = rhi::ArgumentType::sampledTexture,
					.visibility = rhi::ShaderStage::allGraphics,
					.arrayCount = m_materials.maxTextures,
					.bindless = true,
				},
				rhi::ArgumentBinding{
					.binding = shaderio::LBindSharedTextureSampler,
					.type = rhi::ArgumentType::sampler,
					.visibility = rhi::ShaderStage::allGraphics,
					.arrayCount = 1,
				},
			};
		}
		else
		{
			layoutEntries.push_back(makeArgumentBinding(
				kMaterialBindlessTexturesIndex, rhi::BindlessResourceType::sampledTexture,
				m_materials.maxTextures, rhi::ResourceVisibility::allGraphics, true));
		}

		const uint32_t frameCount = std::max<uint32_t>(1u, static_cast<uint32_t>(m_perFrame.frameUserData.size()));
		m_materials.materialArgumentTables.clear();
		m_materials.materialArgumentTables.reserve(frameCount);
		m_materials.materialArgumentTableGenerations.assign(frameCount, 0);
		m_materials.materialDescriptorViews.assign(m_materials.maxTextures, {});
		m_materials.materialDescriptorValid.assign(m_materials.maxTextures, 0);
		m_materials.materialDescriptorGeneration = 0;

		const rhi::ArgumentLayoutHandle materialLayout = createArgumentLayoutFromBindings(
			layoutEntries, "material-texture-bind-group");
		for (uint32_t frameIndex = 0; frameIndex < frameCount; ++frameIndex)
		{
			m_materials.materialArgumentTables.push_back(createArgumentTable(ArgumentTableDesc{
				.slot = ArgumentSlot::material,
				.layout = materialLayout,
				.table = m_device.device->createArgumentTable(rhi::ArgumentTableCreateDesc{.layout = materialLayout, .lifetime = rhi::ArgumentTableLifetime::persistent}),
				.primaryLogicalIndex = kMaterialBindlessTexturesIndex,
				.debugName = "material-texture-bind-group",
			}));
		}

		m_materials.materialArgumentTable =
			m_materials.materialArgumentTables.empty()
				? rhi::ArgumentTableHandle{}
				: m_materials.materialArgumentTables.front();
	}

	void RenderDevice::createGraphicsArgumentTables()
	{
		if (m_materials.materialArgumentTables.size() < m_perFrame.frameUserData.size())
		{
			std::vector<rhi::ArgumentBinding> layoutEntries;
			if (m_backend == rhi::BackendType::metal)
			{
				layoutEntries = {
					rhi::ArgumentBinding{
						.binding = kMaterialBindlessTexturesIndex,
						.type = rhi::ArgumentType::sampledTexture,
						.visibility = rhi::ShaderStage::allGraphics,
						.arrayCount = m_materials.maxTextures,
						.bindless = true,
					},
					rhi::ArgumentBinding{
						.binding = shaderio::LBindSharedTextureSampler,
						.type = rhi::ArgumentType::sampler,
						.visibility = rhi::ShaderStage::allGraphics,
						.arrayCount = 1,
					},
				};
			}
			else
			{
				layoutEntries.push_back(makeArgumentBinding(
					kMaterialBindlessTexturesIndex, rhi::BindlessResourceType::sampledTexture,
					m_materials.maxTextures, rhi::ResourceVisibility::allGraphics, true));
			}

			const size_t existingCount = m_materials.materialArgumentTables.size();
			m_materials.materialArgumentTables.reserve(m_perFrame.frameUserData.size());
			m_materials.materialArgumentTableGenerations.resize(m_perFrame.frameUserData.size(), 0);
			const rhi::ArgumentLayoutHandle materialLayout = createArgumentLayoutFromBindings(
				layoutEntries, "material-texture-bind-group");
			for (size_t frameIndex = existingCount; frameIndex < m_perFrame.frameUserData.size(); ++frameIndex)
			{
				m_materials.materialArgumentTables.push_back(createArgumentTable(ArgumentTableDesc{
					.slot = ArgumentSlot::material,
					.layout = materialLayout,
					.table = m_device.device->createArgumentTable(rhi::ArgumentTableCreateDesc{.layout = materialLayout, .lifetime = rhi::ArgumentTableLifetime::persistent}),
					.primaryLogicalIndex = kMaterialBindlessTexturesIndex,
					.debugName = "material-texture-bind-group",
				}));
			}
		}

		// Create per-frame scene bind groups - must be called after createFrameSubmission()
		{
			std::vector<rhi::ArgumentBinding> layoutEntries{
				makeArgumentBinding(kSceneBindlessInfoIndex, rhi::BindlessResourceType::uniformBuffer, 1,
				                    rhi::ResourceVisibility::allGraphics)
			};

			const rhi::ArgumentLayoutHandle sceneLayout = createArgumentLayoutFromBindings(
				layoutEntries, "scene-dynamic-bind-group");
			for (uint32_t i = 0; i < m_perFrame.frameUserData.size(); ++i)
			{
				m_perFrame.frameUserData[i].sceneArgumentTable = createArgumentTable(ArgumentTableDesc{
					.slot = ArgumentSlot::drawDynamic,
					.layout = sceneLayout,
					.table = m_device.device->createArgumentTable(rhi::ArgumentTableCreateDesc{.layout = sceneLayout, .lifetime = rhi::ArgumentTableLifetime::persistent}),
					.primaryLogicalIndex = kSceneBindlessInfoIndex,
					.debugName = "scene-dynamic-bind-group",
				});
			}
		}
	}

	void RenderDevice::updateGraphicsArgumentTables()
	{
		// Wave 8: shared material sampler for combinedImageSampler ArgumentWrites, created once
		// through the RHI (linear mag/min/mip, repeat, full LOD range).
		if (m_materials.materialSamplerHandle.isNull())
		{
			m_materials.materialSamplerHandle = m_device.device->createSampler(rhi::SamplerDesc{
				.magFilter = rhi::Filter::linear,
				.minFilter = rhi::Filter::linear,
				.mipmapMode = rhi::MipmapMode::linear,
				.addressModeU = rhi::AddressMode::repeat,
				.addressModeV = rhi::AddressMode::repeat,
				.addressModeW = rhi::AddressMode::repeat,
				// maxLod stays at the SamplerDesc default (1000.0f = full LOD range).
				.debugName = "MaterialSampler",
			});
		}

		// Demo material slots: Metal binds the textures and one shared sampler
		// separately; Vulkan and D3D12 retain their combined descriptor contract.
		const bool useSeparateSamplerBinding = m_backend == rhi::BackendType::metal;
		std::vector<rhi::ArgumentWrite> materialWrites(kDemoMaterialSlotCount);
		for (uint32_t slot = 0; slot < kDemoMaterialSlotCount; ++slot)
		{
			const MaterialHandle materialHandle = m_materials.sampleMaterials[slot];
			const MaterialResources::MaterialRecord* material = tryGetMaterial(materialHandle);
			ASSERT(material != nullptr, "Sample material handle must resolve to an active pool entry");
			ASSERT(material->descriptorIndex < kDemoMaterialSlotCount,
			       "Sample material descriptor index must stay in [0, kDemoMaterialSlotCount)");

			const MaterialResources::TextureHotData* textureHot = tryGetTextureHot(material->sampledTexture);
			ASSERT(textureHot != nullptr, "Material texture handle must resolve to an active pool entry");
			ASSERT(textureHot->runtimeKind == MaterialResources::TextureRuntimeKind::materialSampled,
			       "Material descriptor writes require material-sampled textures");

			m_materials.materialDescriptorViews[material->descriptorIndex] = textureHot->sampledViewHandle;
			m_materials.materialDescriptorValid[material->descriptorIndex] = 1;
			materialWrites[material->descriptorIndex] = rhi::ArgumentWrite{
				.binding = kMaterialBindlessTexturesIndex,
				.arrayElement = material->descriptorIndex,
				.type = useSeparateSamplerBinding
					? rhi::ArgumentType::sampledTexture
					: rhi::ArgumentType::combinedImageSampler,
				.textureView = textureHot->sampledViewHandle,
				.sampler = useSeparateSamplerBinding
					? rhi::SamplerHandle{}
					: m_materials.materialSamplerHandle,
			};
		}
		if (useSeparateSamplerBinding)
		{
			materialWrites.push_back(rhi::ArgumentWrite{
				.binding = shaderio::LBindSharedTextureSampler,
				.type = rhi::ArgumentType::sampler,
				.sampler = m_materials.materialSamplerHandle,
			});
		}

		for (uint32_t frameIndex = 0; frameIndex < m_materials.materialArgumentTables.size(); ++frameIndex)
		{
			updateArgumentTable(m_materials.materialArgumentTables[frameIndex], materialWrites.data(),
			                    static_cast<uint32_t>(materialWrites.size()));
			m_materials.materialArgumentTableGenerations[frameIndex] = m_materials.materialDescriptorGeneration;
		}

		for (auto& frameUserData : m_perFrame.frameUserData)
		{
			const rhi::ArgumentWrite sceneWrite{
				.binding = kSceneBindlessInfoIndex,
				.type = rhi::ArgumentType::uniformBuffer,
				.buffer = frameUserData.transientBufferRHI,
				.offset = 0,
				.size = sizeof(shaderio::SceneInfo),
			};
			updateArgumentTable(frameUserData.sceneArgumentTable, &sceneWrite, 1);
		}
	}

#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
	std::shared_ptr<RenderDevice::SceneTransactionResources>
	RenderDevice::loadPublishedSceneTransactionResources() const noexcept
	{
		if (std::shared_ptr<SceneTransactionResources> frameResources =
				m_sceneTransactionFrameResources.load(std::memory_order_acquire))
		{
			return frameResources;
		}
		for (;;)
		{
			const uint64_t generationBefore =
				m_sceneTransactionPublishedGeneration.load(std::memory_order_acquire);
			std::shared_ptr<SceneTransactionResources> resources =
				m_sceneTransactionResources.load(std::memory_order_acquire);
			const uint64_t generationAfter =
				m_sceneTransactionPublishedGeneration.load(std::memory_order_acquire);
			if (generationBefore != generationAfter)
			{
				continue;
			}
			if (resources == nullptr)
			{
				if (generationAfter == 0u) return nullptr;
				continue;
			}
			if (resources->publicationGeneration == generationAfter)
			{
				return resources;
			}
		}
	}

	void RenderDevice::acquireSceneTransactionFrameResources(
		std::shared_ptr<SceneTransactionResources> resources) noexcept
	{
		m_lastSubmittedFrameToken = {};
		if (resources == nullptr || resources->frameUse == nullptr)
		{
			m_sceneTransactionFrameResources.store(nullptr, std::memory_order_release);
			return;
		}
		resources->frameUse->recordingCount.fetch_add(1u, std::memory_order_acq_rel);
		if (std::getenv("MGIP_EMISSIVE_MESH_TRACE") != nullptr)
		{
			size_t luminous = 0u;
			glm::vec3 emission(0.0f);
			for (const auto& entry : resources->materials)
			{
				const glm::vec3 e = entry.record.emissiveFactor;
				if (e.x > 0.0f || e.y > 0.0f || e.z > 0.0f) ++luminous;
				emission += e;
			}
			LOGI("[EmissiveMaterialLease] publication=%llu materials=%zu luminous_materials=%zu emission_sum=(%.6f,%.6f,%.6f)",
			     static_cast<unsigned long long>(resources->publicationGeneration), resources->materials.size(),
			     luminous, emission.x, emission.y, emission.z);
		}
		m_sceneTransactionFrameResources.store(std::move(resources),
		                                      std::memory_order_release);
	}

	void RenderDevice::releaseSceneTransactionFrameResources(
		rhi::SubmissionToken token) noexcept
	{
		std::shared_ptr<SceneTransactionResources> resources =
			m_sceneTransactionFrameResources.exchange(nullptr,
			                                          std::memory_order_acq_rel);
		if (resources == nullptr || resources->frameUse == nullptr) return;
		auto& frameUse = *resources->frameUse;
		if (token.isValid() && token.queue == frameUse.queue)
		{
			uint64_t observed = frameUse.latestSubmissionValue.load(
				std::memory_order_relaxed);
			while (observed < token.value &&
			       !frameUse.latestSubmissionValue.compare_exchange_weak(
				       observed, token.value,
				       std::memory_order_release, std::memory_order_relaxed))
			{
			}
		}
		frameUse.recordingCount.fetch_sub(1u, std::memory_order_release);
	}
#endif

	void RenderDevice::syncMaterialArgumentTable(uint32_t frameIndex)
	{
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		if (loadPublishedSceneTransactionResources() != nullptr)
		{
			// The complete persistent table was written while the generation was
			// private. Per-frame legacy table rewrites must not overwrite it.
			return;
		}
#endif
		if (frameIndex >= m_materials.materialArgumentTables.size() || frameIndex >= m_materials.
			materialArgumentTableGenerations.size())
		{
			return;
		}

		if (m_materials.materialArgumentTableGenerations[frameIndex] == m_materials.materialDescriptorGeneration)
		{
			return;
		}

		// Resolve a safe placeholder view for invalid/stale slots so the GPU never samples a
		// destroyed view after scene switches or partial uploads.
		rhi::TextureViewHandle placeholderViewHandle{};
		if (const MaterialResources::MaterialRecord* placeholderMaterial = tryGetMaterial(
			m_materials.sampleMaterials[0]))
		{
			if (const MaterialResources::TextureHotData* placeholderTexture = tryGetTextureHot(
				placeholderMaterial->sampledTexture))
			{
				placeholderViewHandle = placeholderTexture->sampledViewHandle;
			}
		}

		std::vector<rhi::ArgumentWrite> writes;
		const bool useSeparateSamplerBinding = m_backend == rhi::BackendType::metal;
		writes.reserve(m_materials.materialDescriptorViews.size() +
		               (useSeparateSamplerBinding ? 1u : 0u));
		for (uint32_t index = 0; index < m_materials.materialDescriptorViews.size(); ++index)
		{
			rhi::TextureViewHandle view;
			if (m_materials.materialDescriptorValid[index] == 0)
			{
				if (placeholderViewHandle.isNull())
				{
					continue;
				}
				view = placeholderViewHandle; // overwrite stale slots with a safe placeholder view
			}
			else
			{
				view = m_materials.materialDescriptorViews[index];
				if (view.isNull())
				{
					continue;
				}
			}
			writes.push_back(rhi::ArgumentWrite{
				.binding = kMaterialBindlessTexturesIndex,
				.arrayElement = index,
				.type = useSeparateSamplerBinding
					? rhi::ArgumentType::sampledTexture
					: rhi::ArgumentType::combinedImageSampler,
				.textureView = view,
				.sampler = useSeparateSamplerBinding
					? rhi::SamplerHandle{}
					: m_materials.materialSamplerHandle,
			});
		}
		if (useSeparateSamplerBinding)
		{
			writes.push_back(rhi::ArgumentWrite{
				.binding = shaderio::LBindSharedTextureSampler,
				.type = rhi::ArgumentType::sampler,
				.sampler = m_materials.materialSamplerHandle,
			});
		}

		if (!writes.empty())
		{
			updateArgumentTable(m_materials.materialArgumentTables[frameIndex], writes.data(),
			                    static_cast<uint32_t>(writes.size()));
		}

		m_materials.materialArgumentTableGenerations[frameIndex] = m_materials.materialDescriptorGeneration;
	}

	rhi::ArgumentTableHandle RenderDevice::getCurrentMaterialArgumentTable() const
	{
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		const std::shared_ptr<SceneTransactionResources> transaction =
			loadPublishedSceneTransactionResources();
		if (transaction != nullptr && !transaction->descriptorTable.isNull())
		{
			return transaction->descriptorTable;
		}
#endif
		if (m_materials.materialArgumentTables.empty())
		{
			return m_materials.materialArgumentTable;
		}

		uint32_t frameIndex = 0;
		if (m_perFrame.frameScheduler.frameCount() != 0)
		{
			frameIndex = m_perFrame.frameScheduler.currentFrameIndex();
		}
		if (frameIndex >= m_materials.materialArgumentTables.size())
		{
			return m_materials.materialArgumentTables.front();
		}
		return m_materials.materialArgumentTables[frameIndex];
	}

	// Maps a legacy BindlessResourceType to the new ArgumentType + dynamic-offset flag.
	// Note: BindlessResourceType::sampledTexture is a COMBINED_IMAGE_SAMPLER (shaders sample
	// via sampler2D), so it maps to ArgumentType::combinedImageSampler, not sampledTexture.
	static std::pair<rhi::ArgumentType, bool> toArgumentType(rhi::BindlessResourceType type)
	{
		using BR = rhi::BindlessResourceType;
		using AT = rhi::ArgumentType;
		switch (type)
		{
		case BR::sampler: return {AT::sampler, false};
		case BR::sampledTexture: return {AT::combinedImageSampler, false};
		case BR::sampledImage: return {AT::sampledTexture, false};
		case BR::storageTexture: return {AT::storageTexture, false};
		case BR::uniformBuffer: return {AT::uniformBuffer, false};
		case BR::storageBuffer: return {AT::storageBuffer, false};
		case BR::uniformBufferDynamic: return {AT::uniformBuffer, true};
		case BR::storageBufferDynamic: return {AT::storageBuffer, true};
		default: return {AT::storageBuffer, false};
		}
	}

	rhi::ArgumentBinding makeArgumentBinding(uint32_t logicalIndex,
	                                         rhi::BindlessResourceType resourceType,
	                                         uint32_t descriptorCount,
	                                         rhi::ResourceVisibility visibility,
	                                         bool bindless)
	{
		const std::pair<rhi::ArgumentType, bool> mapped = toArgumentType(resourceType);
		return rhi::ArgumentBinding{
			.binding = logicalIndex,
			.type = mapped.first,
			.visibility = static_cast<rhi::ShaderStage>(static_cast<uint32_t>(visibility)),
			.arrayCount = descriptorCount,
			.bindless = bindless,
			.dynamicOffset = mapped.second,
		};
	}

	rhi::ArgumentLayoutHandle RenderDevice::createArgumentLayoutFromBindings(
		std::span<const rhi::ArgumentBinding> bindings,
		const char* debugName)
	{
		const rhi::ArgumentLayoutDesc layoutDesc{
			.bindings = bindings,
			.debugName = debugName,
		};
		const rhi::ArgumentLayoutHandle layout = m_device.device->createArgumentLayout(layoutDesc);
		m_materials.ownedArgumentLayouts.push_back(layout);
		return layout;
	}

	rhi::ArgumentLayoutHandle RenderDevice::createArgumentLayout(const ArgumentLayoutDesc& desc)
	{
		std::vector<rhi::ArgumentBinding> bindings;
		bindings.reserve(desc.entryCount);
		for (uint32_t i = 0; i < desc.entryCount; ++i)
		{
			bindings.push_back(makeArgumentBinding(desc.entries[i].binding,
			                                       desc.entries[i].type,
			                                       desc.entries[i].count,
			                                       static_cast<rhi::ResourceVisibility>(desc.entries[i].visibility)));
		}
		return createArgumentLayoutFromBindings(bindings, "argument-layout");
	}

	void RenderDevice::destroyArgumentTable(rhi::ArgumentTableHandle handle)
	{
		if (handle.isNull())
		{
			return;
		}
		// The source layout is owned separately and released during renderer teardown.
		m_device.device->destroyArgumentTable(handle);
	}

	rhi::ArgumentTableHandle RenderDevice::createArgumentTable(ArgumentTableDesc desc)
	{
		ASSERT(isStableArgumentSlot(desc.slot), "ArgumentTableDesc slot must be one of stable set slots 0..3");
		ASSERT(desc.table.isValid(), "ArgumentTableDesc table must be a valid ArgumentTable handle");
		m_materials.ownedArgumentTables.push_back(desc.table);
		return desc.table;
	}

	rhi::ArgumentTableHandle RenderDevice::createPersistentArgumentTable(
		rhi::ArgumentLayoutHandle layout, const char* debugName)
	{
		ASSERT(!layout.isNull(), "createPersistentArgumentTable requires a valid argument layout handle");
		return createArgumentTable(ArgumentTableDesc{
			.slot = ArgumentSlot::shaderSpecific,
			.layout = layout,
			.table = m_device.device->createArgumentTable(rhi::ArgumentTableCreateDesc{.layout = layout, .lifetime = rhi::ArgumentTableLifetime::persistent}),
			.primaryLogicalIndex = 0,
			.debugName = debugName,
		});
	}

	rhi::ArgumentTableHandle RenderDevice::createTemporaryArgumentTable(rhi::ArgumentLayoutHandle layoutHandle,
	                                                                    const rhi::ArgumentWrite* writes,
	                                                                    uint32_t writeCount,
	                                                                    ArgumentSlot slot,
	                                                                    const char* debugName)
	{
		ASSERT(!layoutHandle.isNull(), "createTemporaryArgumentTable requires a valid argument layout handle");
		(void)slot;
		(void)debugName;

		// Allocate a fresh ArgumentTable from the shared layout and write it now. The handle is
		// recycled (destroyArgumentTable) when this frame index is recorded again.
		const rhi::ArgumentTableHandle table = m_device.device->createArgumentTable(rhi::ArgumentTableCreateDesc{.layout = layoutHandle, .lifetime = rhi::ArgumentTableLifetime::frameLocal, .debugName = debugName});
		if (writeCount > 0)
		{
			m_device.device->updateArgumentTable(table, rhi::ArgumentWriteBatch{writes, writeCount});
		}

		const uint32_t frameIndex = getCurrentFrameIndexHint();
		if (frameIndex < m_perFrame.frameUserData.size())
		{
			m_perFrame.frameUserData[frameIndex].transientArgumentTables.push_back(table);
		}
		return table;
	}

	void RenderDevice::updateArgumentTable(rhi::ArgumentTableHandle handle,
	                                       const rhi::ArgumentWrite* writes,
	                                       uint32_t writeCount) const
	{
		if (writeCount == 0 || writes == nullptr || handle.isNull())
		{
			return;
		}
		m_device.device->updateArgumentTable(handle, rhi::ArgumentWriteBatch{writes, writeCount});
	}

	void RenderDevice::destroyArgumentTablesAndLayouts()
	{
		for (const rhi::ArgumentTableHandle table : m_materials.ownedArgumentTables)
		{
			m_device.device->destroyArgumentTable(table);
		}
		m_materials.ownedArgumentTables.clear();
		for (const rhi::ArgumentLayoutHandle layout : m_materials.ownedArgumentLayouts)
		{
			m_device.device->destroyArgumentLayout(layout);
		}
		m_materials.ownedArgumentLayouts.clear();

		m_materials.materialArgumentTable = rhi::ArgumentTableHandle{};
		m_materials.materialArgumentTables.clear();
		m_materials.materialDescriptorViews.clear();
		m_materials.materialDescriptorValid.clear();
		m_materials.materialArgumentTableGenerations.clear();
		m_materials.materialDescriptorGeneration = 0;
		for (auto& frameUserData : m_perFrame.frameUserData)
		{
			frameUserData.sceneArgumentTable = rhi::ArgumentTableHandle{};
			frameUserData.cameraArgumentTable = rhi::ArgumentTableHandle{};
			frameUserData.drawArgumentTable = rhi::ArgumentTableHandle{};
			frameUserData.mdiDrawArgumentTable = rhi::ArgumentTableHandle{};
			frameUserData.gbufferMdiDrawArgumentTable = rhi::ArgumentTableHandle{};
			frameUserData.depthMdiDrawArgumentTable = rhi::ArgumentTableHandle{};
			frameUserData.csmShadowMdiDrawArgumentTables.fill(rhi::ArgumentTableHandle{});
		}
	}

	RenderDevice::UploadedImageHandles RenderDevice::uploadRawRgba8Image(rhi::CommandBuffer& cmd,
	                                                                    std::span<const uint8_t> rgba8Pixels,
	                                                                    uint32_t width,
	                                                                    uint32_t height,
	                                                                    const char* debugName)
	{
		ASSERT(debugName != nullptr, "Raw RGBA8 image must have a debug name");

		const uint32_t mipLevels = 1;
		const rhi::TextureDesc imageDesc{
			.dimension = rhi::TextureDimension::e2D,
			.format = rhi::TextureFormat::rgba8Unorm,
			.usage = rhi::TextureUsageFlags::sampled | rhi::TextureUsageFlags::transferDst |
				rhi::TextureUsageFlags::transferSrc,
			.extent = {width, height, 1},
			.mipLevels = mipLevels,
			.arrayLayers = 1,
			.debugName = debugName,
		};
		const rhi::BufferTextureCopyDesc uploadRegion{
			.aspect = rhi::TextureAspect::color,
			.mipLevel = 0,
			.baseArrayLayer = 0,
			.layerCount = 1,
			.width = width,
			.height = height,
			.depth = 1,
		};
		const uint64_t sourceBytes = static_cast<uint64_t>(rgba8Pixels.size_bytes());
		const TextureUploadValidationResult preflight = validateTextureUploadRegion(
			imageDesc, uploadRegion, 0u, sourceBytes, sourceBytes);
		if (!preflight.valid() || preflight.requiredBytes != sourceBytes)
		{
			LOGE("Rejecting raw RGBA8 image upload before RHI effects: reason=%s required=%llu source=%llu",
			     textureUploadValidationErrorName(preflight.error),
			     static_cast<unsigned long long>(preflight.requiredBytes),
			     static_cast<unsigned long long>(sourceBytes));
			return {};
		}

		const rhi::TextureHandle imageHandle = m_device.device->createTexture(imageDesc);
		const rhi::TextureSubresourceRange imageRange{
			.aspect = rhi::TextureAspect::color,
			.baseMipLevel = 0,
			.levelCount = mipLevels,
			.baseArrayLayer = 0,
			.layerCount = 1,
		};
		const rhi::TextureBarrier uploadBeginBarrier{
			.texture = imageHandle,
			.before = rhi::ResourceState::Undefined,
			.after = rhi::ResourceState::TransferDst,
			.range = imageRange,
		};
		cmd.resourceBarrier(std::span{&uploadBeginBarrier, 1}, {});

		BatchUploadContext upload;
		const std::span<const std::byte> dataSpan = std::as_bytes(rgba8Pixels);
		upload.init(*m_device.device, static_cast<uint64_t>(dataSpan.size_bytes()));
		const BatchUploadContext::Slice slice = upload.allocate(static_cast<uint64_t>(dataSpan.size_bytes()), 4);
		std::memcpy(slice.cpuPtr, dataSpan.data(), dataSpan.size_bytes());
		const TextureUploadValidationResult recorded = upload.recordTextureUpload(
			slice, imageHandle, imageDesc, uploadRegion);
		ASSERT(recorded.valid(), "Preflighted raw RGBA8 upload changed before command recording");
		upload.executeUploads(cmd);

		const rhi::TextureBarrier uploadEndBarrier{
			.texture = imageHandle,
			.before = rhi::ResourceState::TransferDst,
			.after = rhi::ResourceState::ShaderRead,
			.range = imageRange,
		};
		cmd.resourceBarrier(std::span{&uploadEndBarrier, 1}, {});

		rhi::BufferHandle staging = upload.releaseStagingBuffer();
		if (!staging.isNull())
		{
			m_device.rhiStagingBuffers.push_back(staging);
		}

		const rhi::TextureViewHandle viewHandle = m_device.device->createTextureView(rhi::TextureViewCreateDesc{
			.image = imageHandle,
			.format = rhi::TextureFormat::rgba8Unorm,
			.viewType = rhi::ImageViewType::e2D,
			.aspect = rhi::TextureAspect::color,
			.levelCount = mipLevels,
			.layerCount = 1,
			.debugName = debugName,
		});

		return UploadedImageHandles{
			.texture = imageHandle,
			.view = viewHandle,
			.width = width,
			.height = height,
		};
	}

	void RenderDevice::createPrebuiltComputePipelineVariant()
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
			*m_device.device, computeSpirvCode, computeSpirvSize, "prebuilt-compute");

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
		m_device.prebuiltPipelines.compute = m_device.device->createComputePipeline(computeDesc);
	}


	void RenderDevice::createGPUCullingPipeline()
	{
		if (m_device.gpuCullingArgumentTables.empty() || m_device.gpuCullingArgumentTables.front().isNull())
		{
			return;
		}

#ifdef USE_SLANG
		const rhi::ArgumentLayoutHandle tableLayout =
            m_device.device->getArgumentTableLayout(m_device.gpuCullingArgumentTables.front());
        ASSERT(tableLayout.isValid(), "GPU culling pipeline requires an argument layout");
        const std::array<rhi::ArgumentLayoutHandle, 1> argumentLayouts{{tableLayout}};
		const rhi::PipelineBindingSchemaStorage bindingSchema{argumentLayouts};

		const rhi::ComputePipelineDesc computeDesc{
			.shaderStage =
			{
				.stage = rhi::ShaderStage::compute,
				.library = loadEmbeddedSpirvLibrary(
					*m_device.device, shader_gpu_culling_slang, "gpu-culling"),
				.entryPoint = "gpuCullingMain",
				},
				.bindingSchema = bindingSchema.view(),
				.threadgroupSize = {shaderio::LGPUCullingThreadCount, 1, 1},
				.specializationVariant = 13,
			};
		m_gpuCullingPipeline = m_device.device->createComputePipeline(computeDesc);
#endif
	}

	void RenderDevice::createShadowCullingPipeline()
	{
		if (m_device.shadowCullingArgumentTables.empty() || m_device.shadowCullingArgumentTables.front().isNull())
		{
			return;
		}

#ifdef USE_SLANG
		const rhi::ArgumentLayoutHandle tableLayout =
            m_device.device->getArgumentTableLayout(m_device.shadowCullingArgumentTables.front());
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
					*m_device.device, shader_shadow_culling_slang, "shadow-culling"),
				.entryPoint = "shadowCullingMain",
				},
				.bindingSchema = bindingSchema.view(),
				.threadgroupSize = {shaderio::LGPUCullingThreadCount, 1, 1},
				.specializationVariant = 14,
			};
		m_shadowCullingPipeline = m_device.device->createComputePipeline(computeDesc);
#endif
	}

	// Texture-view lifetime now lives on rhi::Device (VulkanDevice). These remain as thin
	// forwards so existing RenderDevice-based callers (CSM, swapchain) keep working.
	rhi::TextureViewHandle RenderDevice::createTextureView(const rhi::TextureViewCreateDesc& desc)
	{
		return m_device.device->createTextureView(desc);
	}

	void RenderDevice::destroyTextureView(rhi::TextureViewHandle handle)
	{
		m_device.device->destroyTextureView(handle);
	}
	void RenderDevice::destroyPipelines()
	{
		const std::array<PipelineHandle, 28> handles{
			m_device.prebuiltPipelines.compute,
			m_device.prebuiltPipelines.graphicsTextured,
			m_device.prebuiltPipelines.graphicsNonTextured,
			m_lightPipeline,
			m_depthPrepassOpaquePipeline,
			m_depthPrepassAlphaTestPipeline,
			m_depthPrepassOpaqueMDIPipeline,
			m_depthPrepassAlphaTestMDIPipeline,
			m_gpuCullingPipeline,
			m_shadowCullingPipeline,
			m_gbufferOpaquePipeline,
			m_gbufferAlphaTestPipeline,
			m_gbufferOpaqueMDIPipeline,
			m_gbufferAlphaTestMDIPipeline,
			m_shadowPipeline,
			m_csmShadowOpaquePipeline,
			m_csmShadowPipeline,
			m_forwardPipeline,
			m_forwardMDIPipeline,
			m_gpuDrivenLightHdrPipeline,
			m_gpuDrivenSkyboxPipeline,
			m_bloomPrefilterPipeline,
			m_bloomDownsamplePipeline,
			m_finalColorPipeline,
			m_velocityPipeline,
			m_taaResolvePipeline,
			m_debugPipeline,
			m_gpuCullingDebugPipeline,
		};
		for (const PipelineHandle handle : handles)
		{
			if (!handle.isNull())
				m_device.device->destroyPipeline(handle);
		}
		m_device.prebuiltPipelines.compute = kNullPipelineHandle;
		m_device.prebuiltPipelines.graphicsTextured = kNullPipelineHandle;
		m_device.prebuiltPipelines.graphicsNonTextured = kNullPipelineHandle;
		m_lightPipeline = kNullPipelineHandle;
		m_depthPrepassOpaquePipeline = kNullPipelineHandle;
		m_depthPrepassAlphaTestPipeline = kNullPipelineHandle;
		m_depthPrepassOpaqueMDIPipeline = kNullPipelineHandle;
		m_depthPrepassAlphaTestMDIPipeline = kNullPipelineHandle;
		m_gpuCullingPipeline = kNullPipelineHandle;
		m_shadowCullingPipeline = kNullPipelineHandle;
		m_gbufferOpaquePipeline = kNullPipelineHandle;
		m_gbufferAlphaTestPipeline = kNullPipelineHandle;
		m_gbufferOpaqueMDIPipeline = kNullPipelineHandle;
		m_gbufferAlphaTestMDIPipeline = kNullPipelineHandle;
		m_shadowPipeline = kNullPipelineHandle;
		m_csmShadowOpaquePipeline = kNullPipelineHandle;
		m_csmShadowPipeline = kNullPipelineHandle;
		m_forwardPipeline = kNullPipelineHandle;
		m_forwardMDIPipeline = kNullPipelineHandle;
		m_gpuDrivenLightHdrPipeline = kNullPipelineHandle;
		m_gpuDrivenSkyboxPipeline = kNullPipelineHandle;
		m_bloomPrefilterPipeline = kNullPipelineHandle;
		m_bloomDownsamplePipeline = kNullPipelineHandle;
		m_finalColorPipeline = kNullPipelineHandle;
		m_velocityPipeline = kNullPipelineHandle;
		m_taaResolvePipeline = kNullPipelineHandle;
		m_debugPipeline = kNullPipelineHandle;
		m_gpuCullingDebugPipeline = kNullPipelineHandle;
	}

	const RenderDevice::MaterialResources::TextureHotData* RenderDevice::tryGetTextureHot(TextureHandle handle) const
	{
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		const std::shared_ptr<SceneTransactionResources> transaction =
			loadPublishedSceneTransactionResources();
		if (transaction != nullptr)
		{
			for (const auto& entry : transaction->textures)
			{
				if (entry.handle == handle)
				{
					return &entry.record.hot;
				}
			}
		}
#endif
		const MaterialResources::TextureRecord* textureRecord = m_materials.texturePool.tryGet(handle);
		return textureRecord != nullptr ? &textureRecord->hot : nullptr;
	}

	const RenderDevice::MaterialResources::MaterialRecord* RenderDevice::tryGetMaterial(MaterialHandle handle) const
	{
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		const std::shared_ptr<SceneTransactionResources> transaction =
			loadPublishedSceneTransactionResources();
		if (transaction != nullptr)
		{
			for (const auto& entry : transaction->materials)
			{
				if (entry.handle == handle)
				{
					return &entry.record;
				}
			}
		}
#endif
		return m_materials.materialPool.tryGet(handle);
	}

	RenderDevice::MaterialResources::MaterialRecord* RenderDevice::tryGetMaterial(MaterialHandle handle)
	{
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		const std::shared_ptr<SceneTransactionResources> transaction =
			loadPublishedSceneTransactionResources();
		if (transaction != nullptr)
		{
			for (auto& entry : transaction->materials)
			{
				if (entry.handle == handle)
				{
					return &entry.record;
				}
			}
		}
#endif
		return m_materials.materialPool.tryGet(handle);
	}

#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
	bool RenderDevice::isMaterialHandleLive(MaterialHandle handle) const noexcept
	{
		return tryGetMaterial(handle) != nullptr;
	}

	const MeshRecord* RenderDevice::tryGetSceneTransactionMesh(MeshHandle handle) const noexcept
	{
		const std::shared_ptr<SceneTransactionResources> transaction =
			loadPublishedSceneTransactionResources();
		if (transaction == nullptr)
		{
			return nullptr;
		}
		for (const auto& entry : transaction->meshes)
		{
			if (entry.handle == handle)
			{
				return &entry.record;
			}
		}
		return nullptr;
	}

	bool RenderDevice::updateMaterialParameters(
		MaterialHandle handle,
		const editor::SceneMaterialParametersValue& parameters) noexcept
	{
		MaterialResources::MaterialRecord* material = tryGetMaterial(handle);
		if (material == nullptr)
		{
			return false;
		}
		material->baseColorFactor = glm::vec4(
			static_cast<float>(parameters.baseColorFactor[0]),
			static_cast<float>(parameters.baseColorFactor[1]),
			static_cast<float>(parameters.baseColorFactor[2]),
			static_cast<float>(parameters.baseColorFactor[3]));
		material->metallicFactor = static_cast<float>(parameters.metallicFactor);
		material->roughnessFactor = static_cast<float>(parameters.roughnessFactor);
		material->emissiveFactor = glm::vec3(
			static_cast<float>(parameters.emissiveFactor[0]),
			static_cast<float>(parameters.emissiveFactor[1]),
			static_cast<float>(parameters.emissiveFactor[2]));
		material->alphaCutoff = static_cast<float>(parameters.alphaCutoff);
		material->alphaMode = static_cast<int32_t>(parameters.alphaMode);
		material->doubleSided = parameters.doubleSided;
		return true;
	}

	bool RenderDevice::updateMaterialTextureBinding(
		MaterialHandle handle,
		editor::SceneTextureSemantic semantic,
		TextureHandle texture) noexcept
	{
		MaterialResources::MaterialRecord* material = tryGetMaterial(handle);
		if (material == nullptr ||
			(!texture.isNull() && tryGetTextureHot(texture) == nullptr))
		{
			return false;
		}

		switch (semantic)
		{
		case editor::SceneTextureSemantic::BaseColor:
			material->baseColorTexture = texture;
			material->sampledTexture = texture;
			break;
		case editor::SceneTextureSemantic::MetallicRoughness:
			material->metallicRoughnessTexture = texture;
			break;
		case editor::SceneTextureSemantic::Normal:
			material->normalTexture = texture;
			break;
		case editor::SceneTextureSemantic::Occlusion:
			material->occlusionTexture = texture;
			break;
		case editor::SceneTextureSemantic::Emissive:
			material->emissiveTexture = texture;
			break;
		}
		const std::shared_ptr<SceneTransactionResources> transaction =
			loadPublishedSceneTransactionResources();
		if (transaction != nullptr)
		{
			++transaction->descriptorGeneration;
		}
		else
		{
			++m_materials.materialDescriptorGeneration;
		}
		return true;
	}

	void RenderDevice::waitForIdle(editor::SceneDeviceIdleReason reason)
	{
		const size_t index = editor::sceneDeviceIdleReasonIndex(reason);
		if (index < m_sceneDeviceIdleCounts.size())
		{
			++m_sceneDeviceIdleCounts[index];
		}
		waitForIdle();
	}
#endif

	const RenderDevice::MaterialResources::TextureColdData* RenderDevice::tryGetTextureCold(TextureHandle handle) const
	{
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		const std::shared_ptr<SceneTransactionResources> transaction =
			loadPublishedSceneTransactionResources();
		if (transaction != nullptr)
		{
			for (const auto& entry : transaction->textures)
			{
				if (entry.handle == handle)
				{
					return &entry.record.cold;
				}
			}
		}
#endif
		const MaterialResources::TextureRecord* textureRecord = m_materials.texturePool.tryGet(handle);
		return textureRecord != nullptr ? &textureRecord->cold : nullptr;
	}

	void RenderDevice::waitForIdle()
	{
		flushPendingUploadCommands(true);
		m_device.device->waitIdle();
	}

	void RenderDevice::executeUploadCommand(std::function<void(rhi::CommandBuffer&)> uploadFn)
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.ExecuteUploadCommand");
		// Upload cmd pool + fence lifecycle sunk into VulkanDevice (UPL-02).
		m_perFrame.uploadManager.execute(std::move(uploadFn));
	}

	void RenderDevice::flushPendingUploadCommands(bool waitForCompletion)
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.FlushUploadCommands");
		if (m_device.device == nullptr)
		{
			return;
		}
		// Step 1: backend fence/cmd retirement — VulkanDevice polls or blocks on upload fences
		// and recycles their cmd buffers (UPL-02/03 lifecycle preserved).
		m_perFrame.uploadManager.flush(waitForCompletion);

		// Step 2: render-layer staging buffer retirement.
		// rhiStagingBuffers (rhi::BufferHandle retirement queue) stays here — VulkanDevice
		// cannot hold render-layer handle vectors (D-05 UPL-03 fence-gated free).
		freeRhiStagingBuffers(m_device.device.get(), m_device.rhiStagingBuffers);
		m_meshPool.freeStagingBuffers();
	}

	GltfUploadResult RenderDevice::uploadGltfModel(const GltfModel& model, rhi::CommandBuffer& cmd)
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.UploadGltfModel");
		GltfUploadResult result;
		initializeGltfUploadResult(model, result);

		std::vector<uint32_t> textureIndices(model.images.size());
		std::vector<uint32_t> materialIndices(model.materials.size());
		std::vector<uint32_t> meshIndices(model.meshes.size());
		std::iota(textureIndices.begin(), textureIndices.end(), 0u);
		std::iota(materialIndices.begin(), materialIndices.end(), 0u);
		std::iota(meshIndices.begin(), meshIndices.end(), 0u);

		uploadGltfModelBatch(model, textureIndices, materialIndices, meshIndices, result, cmd);
		return result;
	}

	SceneUploadResult RenderDevice::commitSceneUploadPlan(const SceneAsset& asset, const SceneUploadPlan& plan,
	                                                      rhi::CommandBuffer& cmd)
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.CommitSceneUploadPlan");
		const SceneUploadPlanValidationResult validation =
			SceneUploadPlanner::validate(makeSceneAssetView(asset), plan);
		ASSERT(validation.valid, "SceneUploadPlan validation failed before GPU commit");

		SceneUploadResult result{};
		result.meshes.resize(asset.meshes.size(), kNullMeshHandle);
		result.materials.resize(asset.materials.size(), kNullMaterialHandle);
		result.textures.resize(asset.textures.size(), kNullTextureHandle);

		struct PreparedSceneTextureUpload
		{
			const TextureUploadPlan* plan{nullptr};
			rhi::TextureDesc textureDesc{};
			Ktx2Loader::Ktx2Texture ktx{};
			const uint8_t* source{nullptr};
			size_t sourceSize{0u};
			uint64_t alignment{1u};
			uint64_t sliceOffset{0u};
			bool isKtx{false};
		};
		std::vector<PreparedSceneTextureUpload> preparedTextureUploads;
		preparedTextureUploads.reserve(plan.textures.size());
		uint64_t estimatedTextureUploadBytes = 0;
		uint64_t estimatedVertexUploadBytes = 0;
		uint64_t estimatedIndexUploadBytes = 0;
		for (const TextureUploadPlan& texturePlan : plan.textures)
		{
			if (texturePlan.textureIndex >= asset.textures.size())
			{
				LOGE("Rejecting SceneAsset texture upload before RHI effects: texture index is out of range");
				return result;
			}
			const SceneTexture& texture = asset.textures[texturePlan.textureIndex];
			if (texturePlan.payloadByteSize == 0u ||
				texturePlan.payloadSrcOffset > asset.texturePayload.size() ||
				texturePlan.payloadByteSize > asset.texturePayload.size() - texturePlan.payloadSrcOffset ||
				texturePlan.payloadSrcOffset != texture.payloadOffset ||
				texturePlan.payloadByteSize != texture.payloadSize)
			{
				LOGE("Rejecting SceneAsset texture upload before RHI effects: texture %u payload range is invalid",
				     texturePlan.textureIndex);
				return result;
			}

			PreparedSceneTextureUpload prepared{};
			prepared.plan = &texturePlan;
			prepared.source = asset.texturePayload.data() + texturePlan.payloadSrcOffset;
			prepared.sourceSize = static_cast<size_t>(texturePlan.payloadByteSize);
			prepared.isKtx = texturePlan.payloadKind == TexturePayloadKind::Ktx2Container;
			prepared.alignment = prepared.isKtx ? 16u : 4u;
			if (prepared.isKtx != texture.isKtx2)
			{
				LOGE("Rejecting SceneAsset texture upload before RHI effects: texture %u payload kind is inconsistent",
				     texturePlan.textureIndex);
				return result;
			}

			if (prepared.isKtx)
			{
				const Ktx2ContainerValidationResult containerValidation =
					validateKtx2ContainerRanges(std::span<const uint8_t>{
						prepared.source, prepared.sourceSize});
				if (!containerValidation.valid())
				{
					LOGE("Rejecting SceneAsset KTX texture %u before RHI effects: container-%s",
					     texturePlan.textureIndex,
					     ktx2ContainerValidationErrorName(containerValidation.error));
					return result;
				}
				Ktx2Loader loader;
				if (!loader.loadFromMemory(prepared.source, prepared.sourceSize, prepared.ktx))
				{
					LOGE("Rejecting SceneAsset KTX texture %u before RHI effects: %s",
					     texturePlan.textureIndex, loader.getLastError().c_str());
					return result;
				}
				prepared.source = prepared.ktx.data.data();
				prepared.sourceSize = prepared.ktx.data.size();
				prepared.textureDesc = {
					.dimension = rhi::TextureDimension::e2D,
					.format = prepared.ktx.format,
					.usage = rhi::TextureUsageFlags::sampled | rhi::TextureUsageFlags::transferDst,
					.extent = {prepared.ktx.width, prepared.ktx.height, 1u},
					.mipLevels = std::max(prepared.ktx.mipLevels, 1u),
					.arrayLayers = 1u,
					.debugName = "SceneAssetTexture",
				};
				if (!m_device.device->isFormatSupported(
						prepared.ktx.format, rhi::FormatFeatureFlag::sampledImage))
				{
					LOGE("Rejecting SceneAsset KTX texture %u before RHI effects: unsupported format %s",
					     texturePlan.textureIndex, formatDisplayName(prepared.ktx.format));
					return result;
				}
			}
			else
			{
				if ((texturePlan.format != rhi::TextureFormat::rgba8Unorm &&
					 texturePlan.format != rhi::TextureFormat::rgba8Srgb) ||
					texturePlan.format != texture.format ||
					texturePlan.width != texture.width || texturePlan.height != texture.height ||
					texturePlan.mipLevels != 1u || texture.mipLevels != 1u)
				{
					LOGE("Rejecting SceneAsset raw texture %u before RHI effects: raw payload is not one RGBA8 mip",
					     texturePlan.textureIndex);
					return result;
				}
				prepared.textureDesc = {
					.dimension = rhi::TextureDimension::e2D,
					.format = texturePlan.format,
					.usage = rhi::TextureUsageFlags::sampled | rhi::TextureUsageFlags::transferDst,
					.extent = {texturePlan.width, texturePlan.height, 1u},
					.mipLevels = 1u,
					.arrayLayers = 1u,
					.debugName = "SceneAssetTexture",
				};
			}

			uint64_t sliceEnd = 0;
			if (!tryAlignUpU64(estimatedTextureUploadBytes, prepared.alignment, prepared.sliceOffset) ||
				!tryAddU64(prepared.sliceOffset, prepared.sourceSize, sliceEnd))
			{
				LOGE("Rejecting SceneAsset texture upload before RHI effects: aggregate staging layout overflow");
				return result;
			}
			std::string footprintError;
			const bool footprintValid = prepared.isKtx
				? validateKtxTextureUpload(
					prepared.ktx, prepared.textureDesc, prepared.sliceOffset, sliceEnd, footprintError)
				: validateRawRgba8TextureUpload(
					prepared.textureDesc, prepared.sourceSize, prepared.sliceOffset, sliceEnd, footprintError);
			if (!footprintValid)
			{
				LOGE("Rejecting SceneAsset texture %u before RHI effects: %s",
				     texturePlan.textureIndex, footprintError.c_str());
				return result;
			}
			estimatedTextureUploadBytes = sliceEnd;
			preparedTextureUploads.push_back(std::move(prepared));
		}
		for (const MeshUploadPlan& meshPlan : plan.meshes)
		{
			estimatedVertexUploadBytes += meshPlan.vertexByteSize;
			estimatedIndexUploadBytes += meshPlan.indexByteSize;
		}

		struct PendingTextureUploadState
		{
			rhi::TextureHandle texture{};
			uint32_t mipLevels{1};
		};

		BatchUploadContext textureBatchUpload;
		textureBatchUpload.init(*m_device.device, static_cast<uint64_t>(estimatedTextureUploadBytes));
		std::vector<PendingTextureUploadState> textureUploadStates;
		BatchUploadContext meshBatchUpload;
		meshBatchUpload.init(*m_device.device,
		                     static_cast<uint64_t>(estimatedVertexUploadBytes + estimatedIndexUploadBytes));
		m_meshPool.reserve(estimatedVertexUploadBytes, estimatedIndexUploadBytes, cmd);

		for (PreparedSceneTextureUpload& prepared : preparedTextureUploads)
		{
			const TextureUploadPlan& texturePlan = *prepared.plan;
			if (!result.textures[texturePlan.textureIndex].isNull())
			{
				continue;
			}
			const rhi::TextureFormat rhiFormat = prepared.textureDesc.format;
			const uint32_t width = prepared.textureDesc.extent.width;
			const uint32_t height = prepared.textureDesc.extent.height;
			const uint32_t mipLevels = prepared.textureDesc.mipLevels;
			const rhi::TextureHandle imageHandle = m_device.device->createTexture(prepared.textureDesc);
			const rhi::TextureSubresourceRange imageRange{
				.aspect = rhi::TextureAspect::color,
				.baseMipLevel = 0,
				.levelCount = mipLevels,
				.baseArrayLayer = 0,
				.layerCount = 1,
			};
			const rhi::TextureBarrier uploadBeginBarrier{
				.texture = imageHandle,
				.before = rhi::ResourceState::Undefined,
				.after = rhi::ResourceState::TransferDst,
				.range = imageRange,
			};
			cmd.resourceBarrier(std::span{&uploadBeginBarrier, 1}, {});
			textureUploadStates.push_back(PendingTextureUploadState{.texture = imageHandle, .mipLevels = mipLevels});

			const BatchUploadContext::Slice slice = textureBatchUpload.allocate(
				prepared.sourceSize, prepared.alignment);
			ASSERT(slice.offset == prepared.sliceOffset,
			       "SceneAsset texture staging layout changed after preflight");
			std::memcpy(slice.cpuPtr, prepared.source, prepared.sourceSize);
			if (prepared.isKtx)
			{
				for (uint32_t mip = 0; mip < mipLevels; ++mip)
				{
					const rhi::BufferTextureCopyDesc region{
						.bufferOffset = prepared.ktx.mipOffsets[mip],
						.texture = imageHandle,
						.aspect = rhi::TextureAspect::color,
						.mipLevel = mip,
						.baseArrayLayer = 0,
						.layerCount = 1,
						.width = textureMipExtent(width, mip),
						.height = textureMipExtent(height, mip),
						.depth = 1,
					};
					const TextureUploadValidationResult recorded = textureBatchUpload.recordTextureUpload(
						slice, imageHandle, prepared.textureDesc, region);
					ASSERT(recorded.valid(), "Preflighted SceneAsset KTX mip changed before command recording");
				}
			}
			else
			{
				const TextureUploadValidationResult recorded = textureBatchUpload.recordTextureUpload(
					slice,
					imageHandle,
					prepared.textureDesc,
					rhi::BufferTextureCopyDesc{
						.texture = imageHandle,
						.aspect = rhi::TextureAspect::color,
						.mipLevel = 0,
						.baseArrayLayer = 0,
						.layerCount = 1,
						.width = width,
						.height = height,
						.depth = 1,
					});
				ASSERT(recorded.valid(), "Preflighted SceneAsset RGBA8 upload changed before command recording");
			}

			const rhi::TextureViewHandle imageViewHandle = m_device.device->createTextureView(rhi::TextureViewCreateDesc{
				.image = imageHandle,
				.format = rhiFormat,
				.viewType = rhi::ImageViewType::e2D,
				.aspect = rhi::TextureAspect::color,
				.levelCount = mipLevels,
				.layerCount = 1,
			});

			result.textures[texturePlan.textureIndex] = m_materials.texturePool.emplace(
				MaterialResources::TextureRecord{
					.hot = {
						.runtimeKind = MaterialResources::TextureRuntimeKind::materialSampled,
						.sampledViewHandle = imageViewHandle,
					},
					.cold = {
						.ownedTexture = imageHandle,
						.ownedTextureView = imageViewHandle,
						.sourceExtent = {width, height},
						.mipLevels = mipLevels,
					},
				});
		}

		for (const MaterialCreatePlan& materialPlan : plan.materials)
		{
			if (materialPlan.materialIndex >= asset.materials.size() || !result.materials[materialPlan.materialIndex].
				isNull())
			{
				continue;
			}

			MaterialResources::MaterialRecord record;
			if (materialPlan.baseColorTexture >= 0 && static_cast<size_t>(materialPlan.baseColorTexture) < result.
				textures.size())
			{
				record.baseColorTexture = result.textures[materialPlan.baseColorTexture];
				record.sampledTexture = record.baseColorTexture;
			}
			if (materialPlan.metallicRoughnessTexture >= 0 && static_cast<size_t>(materialPlan.metallicRoughnessTexture)
				< result.textures.size())
			{
				record.metallicRoughnessTexture = result.textures[materialPlan.metallicRoughnessTexture];
			}
			if (materialPlan.normalTexture >= 0 && static_cast<size_t>(materialPlan.normalTexture) < result.textures.
				size())
			{
				record.normalTexture = result.textures[materialPlan.normalTexture];
			}
			if (materialPlan.occlusionTexture >= 0 && static_cast<size_t>(materialPlan.occlusionTexture) < result.
				textures.size())
			{
				record.occlusionTexture = result.textures[materialPlan.occlusionTexture];
			}
			if (materialPlan.emissiveTexture >= 0 && static_cast<size_t>(materialPlan.emissiveTexture) < result.textures
				.size())
			{
				record.emissiveTexture = result.textures[materialPlan.emissiveTexture];
			}

			record.baseColorFactor = materialPlan.baseColorFactor;
			record.metallicFactor = materialPlan.metallicFactor;
			record.roughnessFactor = materialPlan.roughnessFactor;
			record.normalScale = materialPlan.normalScale;
			record.occlusionStrength = materialPlan.occlusionStrength;
			record.emissiveFactor = materialPlan.emissiveFactor;
			record.alphaMode = materialPlan.alphaMode;
			record.alphaCutoff = materialPlan.alphaCutoff;
			record.doubleSided = materialPlan.doubleSided;
			record.descriptorIndex = static_cast<rhi::ResourceIndex>(materialPlan.materialIndex);
			record.debugName = asset.materials[materialPlan.materialIndex].name.empty()
				                   ? "scene-material"
				                   : asset.materials[materialPlan.materialIndex].name.c_str();

			result.materials[materialPlan.materialIndex] = m_materials.materialPool.emplace(std::move(record));
		}

		for (const MeshUploadPlan& meshPlan : plan.meshes)
		{
			if (meshPlan.meshIndex >= asset.meshes.size() || !result.meshes[meshPlan.meshIndex].isNull())
			{
				continue;
			}

			const SceneMesh& mesh = asset.meshes[meshPlan.meshIndex];
			if (meshPlan.vertexSrcOffset + meshPlan.vertexByteSize > asset.vertexPayload.size()
				|| meshPlan.indexSrcOffset + meshPlan.indexByteSize > asset.indexPayload.size())
			{
				continue;
			}

			const uint8_t* vertexBegin = asset.vertexPayload.data() + meshPlan.vertexSrcOffset;
			const uint32_t* indexBegin = reinterpret_cast<const uint32_t*>(asset.indexPayload.data() + meshPlan.
				indexSrcOffset);
			// Derived LOD indices for this mesh, when the asset carries a chain.
			std::span<const uint32_t> derivedIndices{};
			if (meshPlan.meshIndex < asset.meshLodPayloads.size())
			{
				const SceneAsset::MeshLodPayload& lodPayload = asset.meshLodPayloads[meshPlan.meshIndex];
				if (!lodPayload.indexData.empty())
				{
					derivedIndices = std::span<const uint32_t>(lodPayload.indexData.data(),
					                                           lodPayload.indexData.size());
				}
			}

			SceneMeshData sceneMeshData{
				.interleavedVertexData = std::span<const uint8_t>(vertexBegin,
				                                                  static_cast<size_t>(meshPlan.vertexByteSize)),
				.vertexCount = meshPlan.vertexCount,
				.indices = std::span<const uint32_t>(indexBegin, meshPlan.indexCount),
				.derivedIndices = derivedIndices,
				.transform = mesh.exportTransform,
				.materialIndex = static_cast<int32_t>(mesh.materialIndex),
			};

			MeshHandle meshHandle = m_meshPool.uploadMesh(sceneMeshData, cmd, &meshBatchUpload);
			if (meshHandle.isNull())
			{
				continue;
			}

			result.meshes[meshPlan.meshIndex] = meshHandle;

			const SceneMaterial* material = mesh.materialIndex < asset.materials.size()
				                                ? &asset.materials[mesh.materialIndex]
				                                : nullptr;
			if (material != nullptr)
			{
				m_meshPool.setMeshAlphaMode(meshHandle, material->alphaMode, material->alphaCutoff);
				m_meshPool.setMeshMaterialData(meshHandle,
				                               material->baseColorFactor,
				                               material->baseColorTexture >= 0
					                               ? static_cast<int32_t>(getGltfTextureBaseIndex() + material->
						                               baseColorTexture)
					                               : -1,
				                               material->normalTexture >= 0
					                               ? static_cast<int32_t>(getGltfTextureBaseIndex() + material->
						                               normalTexture)
					                               : -1,
				                               material->metallicRoughnessTexture >= 0
					                               ? static_cast<int32_t>(getGltfTextureBaseIndex() + material->
						                               metallicRoughnessTexture)
					                               : -1,
				                               material->occlusionTexture >= 0
					                               ? static_cast<int32_t>(getGltfTextureBaseIndex() + material->
						                               occlusionTexture)
					                               : -1,
				                               material->emissiveTexture >= 0
					                               ? static_cast<int32_t>(getGltfTextureBaseIndex() + material->
						                               emissiveTexture)
					                               : -1,
				                               material->metallicFactor,
				                               material->roughnessFactor,
				                               material->normalScale,
				                               material->occlusionStrength,
				                               glm::vec4(material->emissiveFactor, 0.0f),
				                               material->materialWorkflow);

				if (material->alphaMode == shaderio::LAlphaOpaque)
				{
					result.opaqueMeshIndices.push_back(meshPlan.meshIndex);
					result.shadowCasterIndices.push_back(meshPlan.meshIndex);
				}
				else if (material->alphaMode == shaderio::LAlphaMask)
				{
					result.alphaTestMeshIndices.push_back(meshPlan.meshIndex);
					result.shadowCasterIndices.push_back(meshPlan.meshIndex);
				}
				else
				{
					result.transparentMeshIndices.push_back(meshPlan.meshIndex);
				}
			}
			else
			{
				result.opaqueMeshIndices.push_back(meshPlan.meshIndex);
				result.shadowCasterIndices.push_back(meshPlan.meshIndex);
			}
		}

		result.instanceToDrawRecord.assign(plan.instances.instances.size(), UINT32_MAX);
		result.drawCommandToDrawRecord.assign(plan.drawCommands.size(), UINT32_MAX);
		result.drawRecords.reserve(plan.drawCommands.empty()
			                           ? plan.instances.instances.size()
			                           : plan.drawCommands.size());

		auto appendDrawRecord = [&](uint32_t instanceIndex,
		                            uint32_t meshIndex,
		                            uint32_t materialIndex,
		                            const glm::mat4& worldTransform,
		                            SceneDrawBucket bucket,
		                            const glm::vec4& boundsSphere) -> uint32_t
		{
			if (meshIndex >= result.meshes.size())
			{
				return UINT32_MAX;
			}

			const MeshHandle meshHandle = result.meshes[meshIndex];
			if (meshHandle.isNull())
			{
				return UINT32_MAX;
			}

			MaterialHandle materialHandle = kNullMaterialHandle;
			if (materialIndex < result.materials.size())
			{
				materialHandle = result.materials[materialIndex];
			}

			const uint32_t alphaMode = bucket == SceneDrawBucket::Transparent
				                           ? shaderio::LAlphaBlend
				                           : (bucket == SceneDrawBucket::AlphaMask
					                              ? shaderio::LAlphaMask
					                              : shaderio::LAlphaOpaque);
			float alphaCutoff = 0.5f;
			if (materialIndex < asset.materials.size())
			{
				alphaCutoff = asset.materials[materialIndex].alphaCutoff;
			}

			const uint32_t drawRecordIndex = static_cast<uint32_t>(result.drawRecords.size());
			result.drawRecords.push_back(SceneUploadResult::SceneDrawRecord{
				.instanceIndex = instanceIndex,
				.meshIndex = meshIndex,
				.materialIndex = materialIndex,
				.meshHandle = meshHandle,
				.materialHandle = materialHandle,
				.worldTransform = worldTransform,
				.boundsSphere = boundsSphere,
				.alphaMode = alphaMode,
				.alphaCutoff = alphaCutoff,
			});
			result.drawMeshHandles.push_back(meshHandle);
			if (bucket == SceneDrawBucket::Transparent)
			{
				result.transparentDrawIndices.push_back(drawRecordIndex);
				result.transparentDrawDistances.push_back(0.0f);
			}
			else if (bucket == SceneDrawBucket::AlphaMask)
			{
				result.shadowCasterDrawIndices.push_back(drawRecordIndex);
				result.alphaTestDrawIndices.push_back(drawRecordIndex);
			}
			else
			{
				result.shadowCasterDrawIndices.push_back(drawRecordIndex);
				result.opaqueDrawIndices.push_back(drawRecordIndex);
			}
			return drawRecordIndex;
		};

		if (!plan.drawCommands.empty())
		{
			for (uint32_t commandIndex = 0; commandIndex < static_cast<uint32_t>(plan.drawCommands.size()); ++
			     commandIndex)
			{
				const DrawCommandBuildPlan& command = plan.drawCommands[commandIndex];
				if (command.instanceIndex >= plan.instances.instances.size())
				{
					continue;
				}

				const SceneDrawInstance& instance = plan.instances.instances[command.instanceIndex];
				glm::vec4 boundsSphere(0.0f);
				for (const InstanceCullRecord& cullRecord : plan.cullRecords)
				{
					if (cullRecord.instanceIndex == command.instanceIndex)
					{
						boundsSphere = cullRecord.boundingSphere;
						break;
					}
				}

				const uint32_t drawRecordIndex = appendDrawRecord(command.instanceIndex,
				                                                  command.meshIndex,
				                                                  command.materialIndex,
				                                                  instance.worldTransform,
				                                                  command.bucket,
				                                                  boundsSphere);
				if (drawRecordIndex == UINT32_MAX)
				{
					continue;
				}
				result.drawCommandToDrawRecord[commandIndex] = drawRecordIndex;
				if (command.instanceIndex < result.instanceToDrawRecord.size()
					&& result.instanceToDrawRecord[command.instanceIndex] == UINT32_MAX)
				{
					result.instanceToDrawRecord[command.instanceIndex] = drawRecordIndex;
				}
			}
		}
		else
		{
			for (uint32_t instanceIndex = 0; instanceIndex < static_cast<uint32_t>(plan.instances.instances.size()); ++
			     instanceIndex)
			{
				const SceneDrawInstance& instance = plan.instances.instances[instanceIndex];
				SceneDrawBucket bucket = SceneDrawBucket::Opaque;
				if (instance.materialIndex < asset.materials.size())
				{
					const int32_t alphaMode = asset.materials[instance.materialIndex].alphaMode;
					bucket = alphaMode == shaderio::LAlphaBlend
						         ? SceneDrawBucket::Transparent
						         : (alphaMode == shaderio::LAlphaMask
							            ? SceneDrawBucket::AlphaMask
							            : SceneDrawBucket::Opaque);
				}

				glm::vec4 boundsSphere(0.0f);
				for (const InstanceCullRecord& cullRecord : plan.cullRecords)
				{
					if (cullRecord.instanceIndex == instanceIndex)
					{
						boundsSphere = cullRecord.boundingSphere;
						break;
					}
				}

				const uint32_t drawRecordIndex = appendDrawRecord(instanceIndex,
				                                                  instance.meshIndex,
				                                                  instance.materialIndex,
				                                                  instance.worldTransform,
				                                                  bucket,
				                                                  boundsSphere);
				if (drawRecordIndex != UINT32_MAX)
				{
					result.instanceToDrawRecord[instanceIndex] = drawRecordIndex;
				}
			}
		}

		textureBatchUpload.executeUploads(cmd);
		meshBatchUpload.executeUploads(cmd);

		for (const PendingTextureUploadState& state : textureUploadStates)
		{
			const rhi::TextureBarrier uploadEndBarrier{
				.texture = state.texture,
				.before = rhi::ResourceState::TransferDst,
				.after = rhi::ResourceState::ShaderRead,
				.range =
				{
					.aspect = rhi::TextureAspect::color,
					.baseMipLevel = 0,
					.levelCount = state.mipLevels,
					.baseArrayLayer = 0,
					.layerCount = 1,
				},
			};
			cmd.resourceBarrier(std::span{&uploadEndBarrier, 1}, {});
		}

		rhi::BufferHandle textureStagingBuffer = textureBatchUpload.releaseStagingBuffer();
		if (!textureStagingBuffer.isNull())
		{
			m_device.rhiStagingBuffers.push_back(textureStagingBuffer);
		}
		rhi::BufferHandle meshStagingBuffer = meshBatchUpload.releaseStagingBuffer();
		if (!meshStagingBuffer.isNull())
		{
			m_meshPool.deferStagingBuffer(meshStagingBuffer);
		}

		const uint32_t gltfTextureBaseIndex = getGltfTextureBaseIndex();
		for (uint32_t textureIndex = 0; textureIndex < result.textures.size(); ++textureIndex)
		{
			if (!result.textures[textureIndex].isNull())
			{
				updateBindlessTexture(gltfTextureBaseIndex + textureIndex, result.textures[textureIndex]);
			}
		}

		result.transparentDistances.resize(result.transparentMeshIndices.size(), 0.0f);
		result.transparentSortDirty = true;
		rebuildShadowPackedBuffers(asset, result, cmd);
		return result;
	}

	void RenderDevice::initializeGltfUploadResult(const GltfModel& model, GltfUploadResult& outResult) const
	{
		outResult = {};
		outResult.meshes.resize(model.meshes.size(), kNullMeshHandle);
		outResult.materials.resize(model.materials.size(), kNullMaterialHandle);
		outResult.textures.resize(model.images.size(), kNullTextureHandle);
	}

	void RenderDevice::uploadGltfModelBatch(const GltfModel& model,
	                                        std::span<const uint32_t> textureIndices,
	                                        std::span<const uint32_t> materialIndices,
	                                        std::span<const uint32_t> meshIndices,
	                                        GltfUploadResult& ioResult,
	                                        rhi::CommandBuffer& cmd)
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.UploadGltfBatch");
		if (ioResult.meshes.size() != model.meshes.size()
			|| ioResult.materials.size() != model.materials.size()
			|| ioResult.textures.size() != model.images.size())
		{
			initializeGltfUploadResult(model, ioResult);
		}

		struct PreparedGltfTextureUpload
		{
			uint32_t textureIndex{0u};
			const GltfImageData* rawImage{nullptr};
			Ktx2Loader::Ktx2Texture ktx{};
			std::filesystem::path ktxPath;
			rhi::TextureDesc textureDesc{};
			const uint8_t* source{nullptr};
			size_t sourceSize{0u};
			uint64_t alignment{1u};
			uint64_t sliceOffset{0u};
			uint32_t requestedMipLevels{1u};
			bool isKtx{false};
		};
		std::vector<PreparedGltfTextureUpload> preparedTextureUploads;
		preparedTextureUploads.reserve(textureIndices.size());
		uint64_t estimatedTextureUploadBytes = 0u;
		for (const uint32_t textureIndex : textureIndices)
		{
			if (textureIndex >= model.images.size() || !ioResult.textures[textureIndex].isNull())
			{
				continue;
			}
			const GltfImageData& imageData = model.images[textureIndex];
			if (!isUploadableGltfImage(imageData))
			{
				continue;
			}

			PreparedGltfTextureUpload prepared{};
			prepared.textureIndex = textureIndex;
			Ktx2Loader loader;
			const bool loadedKtx = tryLoadKtx2Texture(
				model, imageData, loader, prepared.ktx, &prepared.ktxPath);
			prepared.isKtx = loadedKtx && m_device.device->isFormatSupported(
				prepared.ktx.format, rhi::FormatFeatureFlag::sampledImage);
			if (loadedKtx && !prepared.isKtx)
			{
				LOGW("Unsupported KTX2 format %s for %s; validating the raw fallback before upload",
				     formatDisplayName(prepared.ktx.format), prepared.ktxPath.string().c_str());
			}
			prepared.rawImage = prepared.isKtx ? nullptr : findRawImageFallback(model, imageData);
			if (!prepared.isKtx && prepared.rawImage == nullptr)
			{
				LOGW("Skipping glTF KTX2 texture without a raw image fallback: uri=%s path=%s reason=%s",
				     imageData.uri.empty() ? "<embedded>" : imageData.uri.c_str(),
				     prepared.ktxPath.empty() ? "<none>" : prepared.ktxPath.string().c_str(),
				     loader.getLastError().empty() ? "unsupported or missing KTX2" : loader.getLastError().c_str());
				continue;
			}

			prepared.alignment = prepared.isKtx ? 16u : 4u;
			if (prepared.isKtx)
			{
				prepared.source = prepared.ktx.data.data();
				prepared.sourceSize = prepared.ktx.data.size();
				prepared.requestedMipLevels = std::max(prepared.ktx.mipLevels, 1u);
				prepared.textureDesc = {
					.dimension = rhi::TextureDimension::e2D,
					.format = prepared.ktx.format,
					.usage = rhi::TextureUsageFlags::sampled | rhi::TextureUsageFlags::transferDst,
					.extent = {prepared.ktx.width, prepared.ktx.height, 1u},
					.mipLevels = prepared.requestedMipLevels,
					.arrayLayers = 1u,
					.debugName = "GltfTexture",
				};
			}
			else
			{
				prepared.source = prepared.rawImage->pixels.data();
				prepared.sourceSize = prepared.rawImage->pixels.size();
				const uint32_t width = static_cast<uint32_t>(prepared.rawImage->width);
				const uint32_t height = static_cast<uint32_t>(prepared.rawImage->height);
				prepared.requestedMipLevels = MipmapGenerator::calculateMipLevelCount(width, height);
				prepared.textureDesc = {
					.dimension = rhi::TextureDimension::e2D,
					.format = imageData.isSrgb
						? rhi::TextureFormat::rgba8Srgb
						: rhi::TextureFormat::rgba8Unorm,
					.usage = rhi::TextureUsageFlags::sampled | rhi::TextureUsageFlags::transferDst,
					.extent = {width, height, 1u},
					.mipLevels = 1u,
					.arrayLayers = 1u,
					.debugName = "GltfTexture",
				};
			}

			uint64_t sliceEnd = 0u;
			if (!tryAlignUpU64(estimatedTextureUploadBytes, prepared.alignment, prepared.sliceOffset) ||
				!tryAddU64(prepared.sliceOffset, prepared.sourceSize, sliceEnd))
			{
				LOGE("Rejecting glTF texture %u before RHI effects: aggregate texture staging layout overflow",
				     textureIndex);
				continue;
			}
			std::string footprintError;
			const bool footprintValid = prepared.isKtx
				? validateKtxTextureUpload(
					prepared.ktx, prepared.textureDesc, prepared.sliceOffset, sliceEnd, footprintError)
				: validateRawRgba8TextureUpload(
					prepared.textureDesc, prepared.sourceSize, prepared.sliceOffset, sliceEnd, footprintError);
			if (!footprintValid)
			{
				LOGE("Rejecting glTF texture before RHI effects: texture=%u uri=%s reason=%s",
				     textureIndex,
				     imageData.uri.empty() ? "<embedded>" : imageData.uri.c_str(),
				     footprintError.c_str());
				continue;
			}
			estimatedTextureUploadBytes = sliceEnd;
			preparedTextureUploads.push_back(std::move(prepared));
		}

		BatchUploadContext textureBatchUpload;
		const uint64_t estimatedMeshUploadBytes = computeSelectedMeshUploadSize(model, meshIndices);
		uint64_t estimatedBatchUploadBytes = 0u;
		if (!tryAddU64(estimatedTextureUploadBytes, estimatedMeshUploadBytes, estimatedBatchUploadBytes))
		{
			LOGE("Rejecting glTF upload batch before RHI effects: combined staging size overflow");
			return;
		}
		const TextureUploadDiagnostics textureDiagnostics = gatherTextureUploadDiagnostics(model, textureIndices);
		LOGI(
			"glTF upload batch: textures=%zu materials=%zu meshes=%zu textureBytes=%llu meshBytes=%llu totalBytes=%llu mipGenTextures=%u maxTexture=%ux%u",
			textureIndices.size(),
			materialIndices.size(),
			meshIndices.size(),
			static_cast<unsigned long long>(estimatedTextureUploadBytes),
			static_cast<unsigned long long>(estimatedMeshUploadBytes),
			static_cast<unsigned long long>(estimatedBatchUploadBytes),
			textureDiagnostics.mipGenerationCount,
			textureDiagnostics.maxWidth,
			textureDiagnostics.maxHeight);
		for (const PreparedGltfTextureUpload& prepared : preparedTextureUploads)
		{
			const GltfImageData& imageData = model.images[prepared.textureIndex];
			LOGI("  glTF texture[%u]: uri=%s size=%ux%u pixels=%zu ktx2=%d mipLevels=%u",
			     prepared.textureIndex,
			     imageData.uri.empty() ? "<embedded>" : imageData.uri.c_str(),
			     prepared.textureDesc.extent.width,
			     prepared.textureDesc.extent.height,
			     imageData.pixels.size(),
			     prepared.isKtx ? 1 : 0,
			     prepared.requestedMipLevels);
		}
		struct PendingTextureUploadState
		{
			rhi::TextureHandle texture{};
			uint32_t mipLevels{1};
		};

		textureBatchUpload.init(*m_device.device, static_cast<uint64_t>(estimatedTextureUploadBytes));
		std::vector<PendingTextureUploadState> textureUploadStates;
		BatchUploadContext meshBatchUpload;
		meshBatchUpload.init(*m_device.device, static_cast<uint64_t>(estimatedMeshUploadBytes));

		uint64_t selectedVertexBytes = 0;
		uint64_t selectedIndexBytes = 0;
		for (const uint32_t meshIndex : meshIndices)
		{
			if (meshIndex >= model.meshes.size() || !ioResult.meshes[meshIndex].isNull())
			{
				continue;
			}

			const GltfMeshData& meshData = model.meshes[meshIndex];
			selectedVertexBytes += static_cast<uint64_t>(meshData.positions.size() / 3u) * 48ull;
			selectedIndexBytes += static_cast<uint64_t>(meshData.indices.size()) * sizeof(uint32_t);
		}
		m_meshPool.reserve(selectedVertexBytes, selectedIndexBytes, cmd);

		for (PreparedGltfTextureUpload& prepared : preparedTextureUploads)
		{
			const uint32_t textureIndex = prepared.textureIndex;
			if (!ioResult.textures[textureIndex].isNull())
			{
				continue;
			}
			const rhi::TextureFormat rhiFormat = prepared.textureDesc.format;
			const uint32_t width = prepared.textureDesc.extent.width;
			const uint32_t height = prepared.textureDesc.extent.height;
			const uint32_t mipLevels = prepared.textureDesc.mipLevels;
			const rhi::TextureHandle imageHandle = m_device.device->createTexture(prepared.textureDesc);
			const rhi::TextureSubresourceRange imageRange{
				.aspect = rhi::TextureAspect::color,
				.baseMipLevel = 0,
				.levelCount = mipLevels,
				.baseArrayLayer = 0,
				.layerCount = 1,
			};
			const rhi::TextureBarrier uploadBeginBarrier{
				.texture = imageHandle,
				.before = rhi::ResourceState::Undefined,
				.after = rhi::ResourceState::TransferDst,
				.range = imageRange,
			};
			cmd.resourceBarrier(std::span{&uploadBeginBarrier, 1}, {});
			textureUploadStates.push_back(PendingTextureUploadState{.texture = imageHandle, .mipLevels = mipLevels});

			const BatchUploadContext::Slice slice = textureBatchUpload.allocate(
				prepared.sourceSize, prepared.alignment);
			ASSERT(slice.offset == prepared.sliceOffset,
			       "glTF texture staging layout changed after preflight");
			std::memcpy(slice.cpuPtr, prepared.source, prepared.sourceSize);
			if (prepared.isKtx)
			{
				for (uint32_t mip = 0; mip < mipLevels; ++mip)
				{
					const rhi::BufferTextureCopyDesc region{
						.bufferOffset = prepared.ktx.mipOffsets[mip],
						.texture = imageHandle,
						.aspect = rhi::TextureAspect::color,
						.mipLevel = mip,
						.baseArrayLayer = 0,
						.layerCount = 1,
						.width = textureMipExtent(width, mip),
						.height = textureMipExtent(height, mip),
						.depth = 1,
					};
					const TextureUploadValidationResult recorded = textureBatchUpload.recordTextureUpload(
						slice, imageHandle, prepared.textureDesc, region);
					ASSERT(recorded.valid(), "Preflighted glTF KTX mip changed before command recording");
				}
			}
			else
			{
				const TextureUploadValidationResult recorded = textureBatchUpload.recordTextureUpload(
					slice,
					imageHandle,
					prepared.textureDesc,
					rhi::BufferTextureCopyDesc{
						.texture = imageHandle,
						.aspect = rhi::TextureAspect::color,
						.mipLevel = 0,
						.baseArrayLayer = 0,
						.layerCount = 1,
						.width = width,
						.height = height,
						.depth = 1,
					});
				ASSERT(recorded.valid(), "Preflighted glTF RGBA8 upload changed before command recording");

				// Temporary validation path: keep raw glTF texture uploads at base mip only
				// so we can isolate device-loss issues from the runtime mip-generation chain.
				if (prepared.requestedMipLevels > 1)
				{
					LOGI(
						"Skipping runtime mip generation for raw glTF texture: uri=%s size=%ux%u requestedMipLevels=%u",
						prepared.rawImage->uri.empty() ? "<embedded>" : prepared.rawImage->uri.c_str(),
						width,
						height,
						prepared.requestedMipLevels);
				}
			}

			const rhi::TextureViewHandle imageViewHandle = m_device.device->createTextureView(rhi::TextureViewCreateDesc{
				.image = imageHandle,
				.format = rhiFormat,
				.viewType = rhi::ImageViewType::e2D,
				.aspect = rhi::TextureAspect::color,
				.levelCount = mipLevels,
				.layerCount = 1,
			});

			ioResult.textures[textureIndex] = m_materials.texturePool.emplace(MaterialResources::TextureRecord{
				.hot =
				{
					.runtimeKind = MaterialResources::TextureRuntimeKind::materialSampled,
					.sampledViewHandle = imageViewHandle,
				},
				.cold =
				{
					.ownedTexture = imageHandle,
					.ownedTextureView = imageViewHandle,
					.sourceExtent = {width, height},
					.mipLevels = mipLevels,
				},
			});
		}

		for (const uint32_t materialIndex : materialIndices)
		{
			if (materialIndex >= model.materials.size() || !ioResult.materials[materialIndex].isNull())
			{
				continue;
			}

			const auto& matData = model.materials[materialIndex];
			MaterialResources::MaterialRecord record;

			if (matData.baseColorTexture >= 0 && static_cast<size_t>(matData.baseColorTexture) < ioResult.textures.
				size())
			{
				record.baseColorTexture = ioResult.textures[matData.baseColorTexture];
				record.sampledTexture = record.baseColorTexture;
			}
			if (matData.metallicRoughnessTexture >= 0 && static_cast<size_t>(matData.metallicRoughnessTexture) <
				ioResult.textures.size())
			{
				record.metallicRoughnessTexture = ioResult.textures[matData.metallicRoughnessTexture];
			}
			if (matData.normalTexture >= 0 && static_cast<size_t>(matData.normalTexture) < ioResult.textures.size())
			{
				record.normalTexture = ioResult.textures[matData.normalTexture];
			}
			if (matData.occlusionTexture >= 0 && static_cast<size_t>(matData.occlusionTexture) < ioResult.textures.
				size())
			{
				record.occlusionTexture = ioResult.textures[matData.occlusionTexture];
			}
			if (matData.emissiveTexture >= 0 && static_cast<size_t>(matData.emissiveTexture) < ioResult.textures.size())
			{
				record.emissiveTexture = ioResult.textures[matData.emissiveTexture];
			}

			record.baseColorFactor = matData.baseColorFactor;
			record.metallicFactor = matData.metallicFactor;
			record.roughnessFactor = matData.roughnessFactor;
			record.normalScale = matData.normalScale;
			record.occlusionStrength = matData.occlusionStrength;
			record.emissiveFactor = matData.emissiveFactor;
			record.alphaMode = matData.alphaMode;
			record.alphaCutoff = matData.alphaCutoff;
			record.descriptorIndex = static_cast<rhi::ResourceIndex>(materialIndex);
			record.debugName = matData.name.empty() ? "gltf-material" : matData.name.c_str();

			ioResult.materials[materialIndex] = m_materials.materialPool.emplace(std::move(record));
		}

		for (const uint32_t meshIndex : meshIndices)
		{
			if (meshIndex >= model.meshes.size() || !ioResult.meshes[meshIndex].isNull())
			{
				continue;
			}

			const GltfMeshData& meshData = model.meshes[meshIndex];
			MeshHandle meshHandle = m_meshPool.uploadMesh(meshData, cmd, &meshBatchUpload);
			if (meshHandle.isNull())
			{
				continue;
			}

			ioResult.meshes[meshIndex] = meshHandle;

			if (meshData.materialIndex >= 0 && meshData.materialIndex < static_cast<int>(model.materials.size()))
			{
				const auto& matData = model.materials[meshData.materialIndex];
				m_meshPool.setMeshAlphaMode(meshHandle, matData.alphaMode, matData.alphaCutoff);
				m_meshPool.setMeshMaterialData(meshHandle,
				                               matData.baseColorFactor,
				                               matData.baseColorTexture >= 0
					                               ? static_cast<int32_t>(getGltfTextureBaseIndex() + matData.
						                               baseColorTexture)
					                               : -1,
				                               matData.normalTexture >= 0
					                               ? static_cast<int32_t>(getGltfTextureBaseIndex() + matData.
						                               normalTexture)
					                               : -1,
				                               matData.metallicRoughnessTexture >= 0
					                               ? static_cast<int32_t>(getGltfTextureBaseIndex() + matData.
						                               metallicRoughnessTexture)
					                               : -1,
				                               matData.occlusionTexture >= 0
					                               ? static_cast<int32_t>(getGltfTextureBaseIndex() + matData.
						                               occlusionTexture)
					                               : -1,
				                               matData.emissiveTexture >= 0
					                               ? static_cast<int32_t>(getGltfTextureBaseIndex() + matData.
						                               emissiveTexture)
					                               : -1,
				                               matData.metallicFactor,
				                               matData.roughnessFactor,
				                               matData.normalScale,
				                               matData.occlusionStrength,
				                               glm::vec4(matData.emissiveFactor, 0.0f),
				                               matData.materialWorkflow);

				if (matData.alphaMode == shaderio::LAlphaOpaque)
				{
					ioResult.opaqueMeshIndices.push_back(meshIndex);
					ioResult.shadowCasterIndices.push_back(meshIndex);
				}
				else if (matData.alphaMode == shaderio::LAlphaMask)
				{
					ioResult.alphaTestMeshIndices.push_back(meshIndex);
					ioResult.shadowCasterIndices.push_back(meshIndex);
				}
				else
				{
					ioResult.transparentMeshIndices.push_back(meshIndex);
				}
			}
			else
			{
				ioResult.opaqueMeshIndices.push_back(meshIndex);
				ioResult.shadowCasterIndices.push_back(meshIndex);
			}
		}

		textureBatchUpload.executeUploads(cmd);
		meshBatchUpload.executeUploads(cmd);

		for (const PendingTextureUploadState& state : textureUploadStates)
		{
			const rhi::TextureBarrier uploadEndBarrier{
				.texture = state.texture,
				.before = rhi::ResourceState::TransferDst,
				.after = rhi::ResourceState::ShaderRead,
				.range =
				{
					.aspect = rhi::TextureAspect::color,
					.baseMipLevel = 0,
					.levelCount = state.mipLevels,
					.baseArrayLayer = 0,
					.layerCount = 1,
				},
			};
			cmd.resourceBarrier(std::span{&uploadEndBarrier, 1}, {});
		}

		rhi::BufferHandle textureStagingBuffer = textureBatchUpload.releaseStagingBuffer();
		if (!textureStagingBuffer.isNull())
		{
			m_device.rhiStagingBuffers.push_back(textureStagingBuffer);
		}
		rhi::BufferHandle meshStagingBuffer = meshBatchUpload.releaseStagingBuffer();
		if (!meshStagingBuffer.isNull())
		{
			m_meshPool.deferStagingBuffer(meshStagingBuffer);
		}

		const uint32_t gltfTextureBaseIndex = kDemoMaterialSlotCount;
		for (const uint32_t textureIndex : textureIndices)
		{
			if (textureIndex < ioResult.textures.size() && !ioResult.textures[textureIndex].isNull())
			{
				updateBindlessTexture(gltfTextureBaseIndex + textureIndex, ioResult.textures[textureIndex]);
			}
		}

		ioResult.transparentDistances.resize(ioResult.transparentMeshIndices.size(), 0.0f);
		ioResult.transparentSortDirty = true;
		rebuildShadowPackedBuffers(model, ioResult, cmd);
	}

	UploadBufferRecord RenderDevice::createShadowPackedUploadBuffer(rhi::CommandBuffer& cmd,
	                                                                std::span<const std::byte> data,
	                                                                rhi::BufferUsageFlags usage,
	                                                                const char* debugName)
	{
		if (data.empty())
		{
			return {};
		}

		const rhi::BufferHandle buffer = m_device.device->createBuffer(rhi::BufferDesc{
			.size = static_cast<uint64_t>(data.size_bytes()),
			.usage = usage | rhi::BufferUsageFlags::transferDst | rhi::BufferUsageFlags::shaderDeviceAddress,
			.memoryUsage = rhi::MemoryUsage::gpuOnly,
			.allowGpuAddress = true,
			.debugName = debugName,
		});

		BatchUploadContext upload;
		upload.init(*m_device.device, static_cast<uint64_t>(data.size_bytes()));
		const BatchUploadContext::Slice slice = upload.allocate(static_cast<uint64_t>(data.size_bytes()), 16);
		std::memcpy(slice.cpuPtr, data.data(), data.size_bytes());
		upload.recordBufferUpload(slice, buffer, 0, static_cast<uint64_t>(data.size_bytes()));
		upload.executeUploads(cmd);

		rhi::BufferHandle staging = upload.releaseStagingBuffer();
		if (!staging.isNull())
		{
			m_device.rhiStagingBuffers.push_back(staging);
		}

		const rhi::GpuPtr address = m_device.device->getBufferGpuAddress(buffer);
		return UploadBufferRecord{
			.buffer = buffer,
			.address = address,
		};
	}

	void RenderDevice::rebuildShadowPackedBuffers(const GltfModel& model, GltfUploadResult& result,
	                                              rhi::CommandBuffer& cmd)
	{
		if (!result.shadowPackedVertexBuffer.buffer.isNull() || !result.shadowPackedIndexBuffer.buffer.isNull())
		{
			waitForAllFrameSlots();
		}
		destroyUploadBufferRecord(m_device.device.get(), result.shadowPackedVertexBuffer);
		destroyUploadBufferRecord(m_device.device.get(), result.shadowPackedIndexBuffer);
		result.shadowPackedMeshes.clear();

		if (result.shadowCasterIndices.empty())
		{
			return;
		}

		std::vector<uint8_t> packedVertexData;
		std::vector<uint32_t> packedIndexData;
		packedVertexData.reserve(result.shadowCasterIndices.size() * 48u * 64u);

		for (const size_t meshIndex : result.shadowCasterIndices)
		{
			if (meshIndex >= model.meshes.size())
			{
				continue;
			}

			const GltfMeshData& meshData = model.meshes[meshIndex];
			if (meshData.positions.empty() || meshData.indices.empty())
			{
				continue;
			}
			const MeshRecord* meshRecord = meshIndex < result.meshes.size()
				                               ? m_meshPool.tryGet(result.meshes[meshIndex])
				                               : nullptr;

			const uint32_t vertexCount = static_cast<uint32_t>(meshData.positions.size() / 3u);
			const uint32_t vertexBase = static_cast<uint32_t>(packedVertexData.size() / 48u);
			const uint32_t firstIndex = static_cast<uint32_t>(packedIndexData.size());

			packedVertexData.resize(packedVertexData.size() + static_cast<size_t>(vertexCount) * 48u);
			for (uint32_t vertexIndex = 0; vertexIndex < vertexCount; ++vertexIndex)
			{
				float* dst = reinterpret_cast<float*>(packedVertexData.data() + (static_cast<size_t>(vertexBase) +
					vertexIndex) * 48u);

				dst[0] = meshData.positions[vertexIndex * 3u + 0u];
				dst[1] = meshData.positions[vertexIndex * 3u + 1u];
				dst[2] = meshData.positions[vertexIndex * 3u + 2u];

				if (!meshData.normals.empty())
				{
					dst[3] = meshData.normals[vertexIndex * 3u + 0u];
					dst[4] = meshData.normals[vertexIndex * 3u + 1u];
					dst[5] = meshData.normals[vertexIndex * 3u + 2u];
				}
				else
				{
					dst[3] = 0.0f;
					dst[4] = 1.0f;
					dst[5] = 0.0f;
				}

				if (!meshData.texCoords.empty())
				{
					dst[6] = meshData.texCoords[vertexIndex * 2u + 0u];
					dst[7] = meshData.texCoords[vertexIndex * 2u + 1u];
				}
				else
				{
					dst[6] = 0.0f;
					dst[7] = 0.0f;
				}

				if (!meshData.tangents.empty())
				{
					dst[8] = meshData.tangents[vertexIndex * 4u + 0u];
					dst[9] = meshData.tangents[vertexIndex * 4u + 1u];
					dst[10] = meshData.tangents[vertexIndex * 4u + 2u];
					dst[11] = meshData.tangents[vertexIndex * 4u + 3u];
				}
				else
				{
					dst[8] = 1.0f;
					dst[9] = 0.0f;
					dst[10] = 0.0f;
					dst[11] = 1.0f;
				}
			}

			for (uint32_t index : meshData.indices)
			{
				packedIndexData.push_back(vertexBase + index);
			}

			result.shadowPackedMeshes.push_back(ShadowPackedMesh{
				.meshIndex = meshIndex,
				.drawRecordIndex = UINT32_MAX,
				.indexCount = static_cast<uint32_t>(meshData.indices.size()),
				.firstIndex = firstIndex,
				.vertexOffset = 0,
				.boundsSphere = meshRecord != nullptr
					                ? glm::vec4(meshRecord->worldBoundsCenter, meshRecord->worldBoundsRadius)
					                : glm::vec4(0.0f),
				.drawData = meshRecord != nullptr ? buildShadowDrawUniforms(*meshRecord) : shaderio::DrawUniforms{},
			});
		}

		if (result.shadowPackedMeshes.empty())
		{
			return;
		}
		partitionShadowPackedMeshes(result.shadowPackedMeshes);

		const std::span<const std::byte> packedVertexBytes(reinterpret_cast<const std::byte*>(packedVertexData.data()),
		                                                   packedVertexData.size());
		const std::span<const std::byte> packedIndexBytes(reinterpret_cast<const std::byte*>(packedIndexData.data()),
		                                                  packedIndexData.size() * sizeof(uint32_t));

		result.shadowPackedVertexBuffer =
			createShadowPackedUploadBuffer(cmd, packedVertexBytes, rhi::BufferUsageFlags::vertex,
			                               "ShadowPackedVertexBuffer");
		result.shadowPackedIndexBuffer =
			createShadowPackedUploadBuffer(cmd, packedIndexBytes, rhi::BufferUsageFlags::index,
			                               "ShadowPackedIndexBuffer");
	}

	void RenderDevice::rebuildShadowPackedBuffers(const SceneAsset& asset, SceneUploadResult& result,
	                                              rhi::CommandBuffer& cmd)
	{
		if (!result.shadowPackedVertexBuffer.buffer.isNull() || !result.shadowPackedIndexBuffer.buffer.isNull())
		{
			waitForAllFrameSlots();
		}
		destroyUploadBufferRecord(m_device.device.get(), result.shadowPackedVertexBuffer);
		destroyUploadBufferRecord(m_device.device.get(), result.shadowPackedIndexBuffer);
		result.shadowPackedMeshes.clear();

		if (result.shadowCasterDrawIndices.empty() && result.shadowCasterIndices.empty())
		{
			return;
		}

		std::vector<uint8_t> packedVertexData;
		std::vector<uint32_t> packedIndexData;

		const auto appendPackedMesh = [&](size_t meshIndex,
		                                  uint32_t drawRecordIndex,
		                                  const glm::vec4& boundsSphere,
		                                  const shaderio::DrawUniforms& drawData)
		{
			if (meshIndex >= asset.meshes.size())
			{
				return;
			}

			const SceneMesh& mesh = asset.meshes[meshIndex];
			const size_t vertexByteOffset = mesh.vertexOffset;
			const size_t vertexByteSize = static_cast<size_t>(mesh.vertexCount) * 48u;
			const size_t indexByteOffset = mesh.indexOffset;
			const size_t indexByteSize = static_cast<size_t>(mesh.indexCount) * sizeof(uint32_t);
			if (vertexByteOffset + vertexByteSize > asset.vertexPayload.size()
				|| indexByteOffset + indexByteSize > asset.indexPayload.size())
			{
				return;
			}

			const uint32_t vertexBase = static_cast<uint32_t>(packedVertexData.size() / 48u);
			const uint32_t firstIndex = static_cast<uint32_t>(packedIndexData.size());
			packedVertexData.insert(packedVertexData.end(),
			                        asset.vertexPayload.begin() + static_cast<ptrdiff_t>(vertexByteOffset),
			                        asset.vertexPayload.begin() + static_cast<ptrdiff_t>(vertexByteOffset +
				                        vertexByteSize));

			const uint32_t* sourceIndices = reinterpret_cast<const uint32_t*>(asset.indexPayload.data() +
				indexByteOffset);
			for (uint32_t index = 0; index < mesh.indexCount; ++index)
			{
				packedIndexData.push_back(vertexBase + sourceIndices[index]);
			}

			result.shadowPackedMeshes.push_back(ShadowPackedMesh{
				.meshIndex = meshIndex,
				.drawRecordIndex = drawRecordIndex,
				.indexCount = mesh.indexCount,
				.firstIndex = firstIndex,
				.vertexOffset = 0,
				.boundsSphere = boundsSphere,
				.drawData = drawData,
			});
		};

		if (!result.shadowCasterDrawIndices.empty())
		{
			for (const size_t drawRecordIndex : result.shadowCasterDrawIndices)
			{
				if (drawRecordIndex >= result.drawRecords.size() || drawRecordIndex > UINT32_MAX)
				{
					continue;
				}

				const SceneUploadResult::SceneDrawRecord& drawRecord = result.drawRecords[drawRecordIndex];
				if (drawRecord.meshIndex >= result.meshes.size())
				{
					continue;
				}

				const MeshRecord* meshRecord = nullptr;
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
				meshRecord = tryGetSceneTransactionMesh(drawRecord.meshHandle);
#endif
				if (meshRecord == nullptr)
				{
					meshRecord = m_meshPool.tryGet(drawRecord.meshHandle);
				}
				if (meshRecord == nullptr)
				{
					continue;
				}

				const glm::vec4 boundsSphere = drawRecord.boundsSphere.w > 0.0f
					                               ? drawRecord.boundsSphere
					                               : computeBoundsSphere(*meshRecord, drawRecord.worldTransform);
				shaderio::DrawUniforms shadowDrawData = buildShadowDrawUniforms(*meshRecord, drawRecord);
				if (!drawRecord.materialHandle.isNull())
				{
					const MaterialTextureIndices matTex =
						getMaterialTextureIndices(drawRecord.materialHandle, &result);
					shadowDrawData.baseColorTextureIndex = matTex.baseColor;
					shadowDrawData.baseColorFactor = getMaterialBaseColorFactor(drawRecord.materialHandle);
				}
				appendPackedMesh(
					drawRecord.meshIndex,
					static_cast<uint32_t>(drawRecordIndex),
					boundsSphere, shadowDrawData);
			}
		}
		else
		{
			for (const size_t meshIndex : result.shadowCasterIndices)
			{
				if (meshIndex >= result.meshes.size())
				{
					continue;
				}

				const MeshRecord* meshRecord = m_meshPool.tryGet(result.meshes[meshIndex]);
				if (meshRecord == nullptr)
				{
					continue;
				}

				appendPackedMesh(meshIndex,
				                 UINT32_MAX,
				                 glm::vec4(meshRecord->worldBoundsCenter, meshRecord->worldBoundsRadius),
				                 buildShadowDrawUniforms(*meshRecord));
			}
		}

		if (result.shadowPackedMeshes.empty())
		{
			return;
		}
		partitionShadowPackedMeshes(result.shadowPackedMeshes);

		const std::span<const std::byte> packedVertexBytes(reinterpret_cast<const std::byte*>(packedVertexData.data()),
		                                                   packedVertexData.size());
		const std::span<const std::byte> packedIndexBytes(reinterpret_cast<const std::byte*>(packedIndexData.data()),
		                                                  packedIndexData.size() * sizeof(uint32_t));

		result.shadowPackedVertexBuffer =
			createShadowPackedUploadBuffer(cmd, packedVertexBytes, rhi::BufferUsageFlags::vertex,
			                               "SceneShadowPackedVertexBuffer");
		result.shadowPackedIndexBuffer =
			createShadowPackedUploadBuffer(cmd, packedIndexBytes, rhi::BufferUsageFlags::index,
			                               "SceneShadowPackedIndexBuffer");
	}

	void RenderDevice::destroyGltfResources(const GltfUploadResult& result)
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.DestroyGltfResources");
		const uint32_t gltfTextureBaseIndex = getGltfTextureBaseIndex();

		destroyUploadBufferRecord(m_device.device.get(), result.shadowPackedVertexBuffer);
		destroyUploadBufferRecord(m_device.device.get(), result.shadowPackedIndexBuffer);

		// Destroy meshes
		for (MeshHandle handle : result.meshes)
		{
			m_meshPool.destroyMesh(handle);
		}

		// Destroy materials
		for (MaterialHandle handle : result.materials)
		{
			m_materials.materialPool.destroy(handle);
		}

		// Destroy textures
		for (size_t textureIndex = 0; textureIndex < result.textures.size(); ++textureIndex)
		{
			invalidateBindlessTexture(gltfTextureBaseIndex + static_cast<uint32_t>(textureIndex));
			TextureHandle handle = result.textures[textureIndex];
			const MaterialResources::TextureColdData* cold = tryGetTextureCold(handle);
			if (cold != nullptr)
			{
				if (!cold->ownedTextureView.isNull())
				{
					m_device.device->destroyTextureView(cold->ownedTextureView);
				}
				if (!cold->ownedTexture.isNull())
				{
					m_device.device->destroyTexture(cold->ownedTexture);
				}
			}
			m_materials.texturePool.destroy(handle);
		}
	}

	void RenderDevice::updateMeshTransform(MeshHandle handle, const glm::mat4& transform)
	{
		m_meshPool.updateTransform(handle, transform);
	}

	uint32_t RenderDevice::getFrameResourceCount() const
	{
		return static_cast<uint32_t>(m_perFrame.frameUserData.size());
	}

	rhi::ArgumentTableHandle RenderDevice::getGraphicsMaterialArgumentTable() const
	{
		return getCurrentMaterialArgumentTable();
	}

	bool RenderDevice::getIBLEnvironmentLoaded() const
	{
		return m_device.iblEnvironmentLoaded;
	}

	bool RenderDevice::getIBLUsingFallback() const
	{
		return m_device.iblUsingFallback;
	}

	rhi::TextureFormat RenderDevice::getIBLEnvironmentFormat() const
	{
		return m_device.iblEnvironmentFormat;
	}

	rhi::Extent2D RenderDevice::getIBLEnvironmentExtent() const
	{
		return m_device.iblEnvironmentExtent;
	}

	uint32_t RenderDevice::getIBLEnvironmentMipCount() const
	{
		return m_device.iblEnvironmentMipCount;
	}

	uint64_t RenderDevice::getIBLEnvironmentEstimatedBytes() const
	{
		return m_device.iblEnvironmentEstimatedBytes;
	}

	const std::string& RenderDevice::getIBLEnvironmentPath() const
	{
		return m_device.iblEnvironmentPath;
	}

	const std::string& RenderDevice::getIBLEnvironmentStatus() const
	{
		return m_device.iblEnvironmentStatus;
	}

	void RenderDevice::updateLightCoarseCullingResources(uint32_t frameIndex,
	                                                     const shaderio::LightCoarseCullingUniforms& uniforms)
	{
		m_lightResources.updatePointLights(frameIndex, m_testPointLights);
		m_lightResources.updateSpotLights(frameIndex, m_testSpotLights);
		m_lightResources.updateCoarseCullingUniforms(frameIndex, uniforms);
	}

	rhi::GpuPtr RenderDevice::getGPUCullingObjectBufferAddress(uint32_t frameIndex) const
	{
		if (frameIndex >= m_perFrame.frameUserData.size())
		{
			return {};
		}
		const PerFrameResources::FrameUserData& frameUserData = m_perFrame.frameUserData[frameIndex];
		if (frameUserData.useExternalGPUCullingObjectBuffer)
		{
			return frameUserData.externalGPUCullingObjectBufferAddress;
		}
		return m_device.device->getBufferGpuAddress(frameUserData.gpuCullingObjectBuffer);
	}

	rhi::GpuPtr RenderDevice::getGPUCullingResultBufferAddress(uint32_t frameIndex) const
	{
		if (frameIndex >= m_perFrame.frameUserData.size())
		{
			return {};
		}
		return m_device.device->getBufferGpuAddress(m_perFrame.frameUserData[frameIndex].gpuCullingResultBuffer);
	}
	uint32_t RenderDevice::getGPUCullingObjectCount(uint32_t frameIndex) const
	{
		if (frameIndex >= m_perFrame.frameUserData.size())
		{
			return 0;
		}
		return m_perFrame.frameUserData[frameIndex].gpuCullingObjectCount;
	}

	uint32_t RenderDevice::getCurrentFrameIndexHint() const
	{
		if (m_perFrame.frameScheduler.frameCount() == 0)
		{
			return 0;
		}
		return m_perFrame.frameScheduler.currentFrameIndex();
	}
	rhi::BufferHandle RenderDevice::getGPUCullingIndirectBufferRHIHandle(uint32_t frameIndex) const
	{
		if (frameIndex >= m_perFrame.frameUserData.size()) return {};
		return m_perFrame.frameUserData[frameIndex].gpuCullingIndirectBufferRHI;
	}

	rhi::BufferHandle RenderDevice::getGPUCullingDrawCountBufferRHIHandle(uint32_t frameIndex) const
	{
		if (frameIndex >= m_perFrame.frameUserData.size()) return {};
		return m_perFrame.frameUserData[frameIndex].gpuCullingDrawCountBufferRHI;
	}

	rhi::BufferHandle RenderDevice::getGPUCullingStatsBufferRHIHandle(uint32_t frameIndex) const
	{
		if (frameIndex >= m_perFrame.frameUserData.size()) return {};
		return m_perFrame.frameUserData[frameIndex].gpuCullingStatsBufferRHI;
	}

	rhi::BufferHandle RenderDevice::getGPUCullingResultBufferRHIHandle(uint32_t frameIndex) const
	{
		if (frameIndex >= m_perFrame.frameUserData.size()) return {};
		return m_perFrame.frameUserData[frameIndex].gpuCullingResultBufferRHI;
	}

	rhi::BufferHandle RenderDevice::getGPUCullingStatsStagingHandle(uint32_t frameIndex) const
	{
		if (frameIndex >= m_perFrame.frameUserData.size()) return {};
		return m_perFrame.frameUserData[frameIndex].gpuCullingStatsStaging;
	}

	rhi::BufferHandle RenderDevice::getGPUCullingDrawCountStagingHandle(uint32_t frameIndex) const
	{
		if (frameIndex >= m_perFrame.frameUserData.size()) return {};
		return m_perFrame.frameUserData[frameIndex].gpuCullingDrawCountStaging;
	}

	rhi::BufferHandle RenderDevice::getGPUCullingResultStagingHandle(uint32_t frameIndex) const
	{
		if (frameIndex >= m_perFrame.frameUserData.size()) return {};
		return m_perFrame.frameUserData[frameIndex].gpuCullingResultStaging;
	}

	uint32_t RenderDevice::getGPUCullingResultCount(uint32_t frameIndex) const
	{
		if (frameIndex >= m_perFrame.frameUserData.size()) return 0u;
		return static_cast<uint32_t>(m_perFrame.frameUserData[frameIndex].gpuCullingResults.size());
	}

	rhi::BufferHandle RenderDevice::getPreviousGPUCullingIndirectBufferRHIHandle(uint32_t currentFrameIndex) const
	{
		const uint32_t frameCount = static_cast<uint32_t>(m_perFrame.frameUserData.size());
		if (frameCount == 0 || currentFrameIndex >= frameCount || m_perFrame.frameCounter <= 1) return {};
		const uint32_t previousFrameIndex = (currentFrameIndex + frameCount - 1u) % frameCount;
		return m_perFrame.frameUserData[previousFrameIndex].gpuCullingIndirectBufferRHI;
	}

	rhi::BufferHandle RenderDevice::getPreviousGPUCullingDrawCountBufferRHIHandle(uint32_t currentFrameIndex) const
	{
		const uint32_t frameCount = static_cast<uint32_t>(m_perFrame.frameUserData.size());
		if (frameCount == 0 || currentFrameIndex >= frameCount || m_perFrame.frameCounter <= 1) return {};
		const uint32_t previousFrameIndex = (currentFrameIndex + frameCount - 1u) % frameCount;
		return m_perFrame.frameUserData[previousFrameIndex].gpuCullingDrawCountBufferRHI;
	}

	rhi::BufferHandle RenderDevice::getGPUDrivenPersistentIndirectStreamBufferRHIHandle(uint32_t frameIndex) const
	{
		if (frameIndex >= m_perFrame.frameUserData.size()) return {};
		return m_perFrame.frameUserData[frameIndex].gpuDrivenPersistentIndirectStreamBufferRHI;
	}

	rhi::BufferHandle RenderDevice::getPreviousGPUDrivenPersistentIndirectStreamBufferRHIHandle(
		uint32_t currentFrameIndex) const
	{
		const uint32_t frameCount = static_cast<uint32_t>(m_perFrame.frameUserData.size());
		if (frameCount == 0 || currentFrameIndex >= frameCount || m_perFrame.frameCounter <= 1) return {};
		const uint32_t previousFrameIndex = (currentFrameIndex + frameCount - 1u) % frameCount;
		return m_perFrame.frameUserData[previousFrameIndex].gpuDrivenPersistentIndirectStreamBufferRHI;
	}

	rhi::BufferHandle RenderDevice::getShadowCullingIndirectBufferRHIHandle(uint32_t frameIndex) const
	{
		if (frameIndex >= m_perFrame.frameUserData.size()) return {};
		return m_perFrame.frameUserData[frameIndex].shadowCullingIndirectBufferRHI;
	}

	uint32_t RenderDevice::getPreviousGPUCullingObjectCount(uint32_t currentFrameIndex,
	                                                        const GltfUploadResult* gltfModel) const
	{
		const uint32_t frameCount = static_cast<uint32_t>(m_perFrame.frameUserData.size());
		if (frameCount == 0 || currentFrameIndex >= frameCount || m_perFrame.frameCounter <= 1)
		{
			return 0;
		}

		const uint32_t previousFrameIndex = (currentFrameIndex + frameCount - 1u) % frameCount;
		const PerFrameResources::FrameUserData& previousFrame = m_perFrame.frameUserData[previousFrameIndex];
		if (previousFrame.useExternalGPUCullingObjectBuffer)
		{
			return previousFrame.gpuCullingObjectCount;
		}
		if (gltfModel == nullptr)
		{
			return 0;
		}
		if (previousFrame.gpuCullingSourceModel != gltfModel)
		{
			return 0;
		}

		return previousFrame.gpuCullingObjectCount;
	}

	rhi::ArgumentTableHandle RenderDevice::getCameraArgumentTable(uint32_t frameIndex) const
	{
		if (frameIndex < m_perFrame.frameUserData.size())
		{
			return m_perFrame.frameUserData[frameIndex].cameraArgumentTable;
		}
		return {};
	}

	rhi::ArgumentTableHandle RenderDevice::getDrawArgumentTable(uint32_t frameIndex) const
	{
		if (frameIndex < m_perFrame.frameUserData.size())
		{
			return m_perFrame.frameUserData[frameIndex].drawArgumentTable;
		}
		return {};
	}

	rhi::ArgumentTableHandle RenderDevice::getMDIDrawArgumentTable(uint32_t frameIndex) const
	{
		if (frameIndex < m_perFrame.frameUserData.size())
		{
			return m_perFrame.frameUserData[frameIndex].mdiDrawArgumentTable;
		}
		return {};
	}

	rhi::BufferHandle RenderDevice::getGBufferMdiDrawDataBufferRHIHandle(uint32_t frameIndex) const
	{
		if (frameIndex >= m_perFrame.frameUserData.size())
		{
			return {};
		}
		return m_perFrame.frameUserData[frameIndex].gbufferMdiDrawDataBufferRHI;
	}

	rhi::ArgumentTableHandle RenderDevice::getGBufferMDIDrawArgumentTable(uint32_t frameIndex) const
	{
		if (frameIndex < m_perFrame.frameUserData.size())
		{
			return m_perFrame.frameUserData[frameIndex].gbufferMdiDrawArgumentTable;
		}
		return {};
	}

	rhi::ArgumentTableHandle RenderDevice::getDepthMDIDrawArgumentTable(uint32_t frameIndex) const
	{
		if (frameIndex < m_perFrame.frameUserData.size())
		{
			return m_perFrame.frameUserData[frameIndex].depthMdiDrawArgumentTable;
		}
		return {};
	}

	rhi::ArgumentTableHandle RenderDevice::getCSMShadowMDIDrawArgumentTable(
		uint32_t frameIndex, uint32_t cascadeIndex) const
	{
		if (frameIndex < m_perFrame.frameUserData.size() && cascadeIndex < shaderio::LCascadeCount)
		{
			return m_perFrame.frameUserData[frameIndex].csmShadowMdiDrawArgumentTables[cascadeIndex];
		}
		return {};
	}

	void RenderDevice::uploadMDIDrawData(uint32_t frameIndex, std::span<const shaderio::DrawUniforms> drawData)
	{
		if (frameIndex >= m_perFrame.frameUserData.size() || drawData.empty())
		{
			return;
		}

		PerFrameResources::FrameUserData& frameUserData = m_perFrame.frameUserData[frameIndex];
		ensureMdiDrawDataBuffer(frameUserData, static_cast<uint32_t>(drawData.size()));
		if (frameUserData.mdiDrawDataBuffer.isNull())
		{
			return;
		}

		writeHostVisibleBuffer(*m_device.device, frameUserData.mdiDrawDataBuffer, drawData.data(),
		                       sizeof(shaderio::DrawUniforms) * drawData.size());
	}

	void RenderDevice::uploadMDIDrawDataRange(uint32_t frameIndex, uint32_t firstDrawIndex,
	                                          std::span<const shaderio::DrawUniforms> drawData)
	{
		if (frameIndex >= m_perFrame.frameUserData.size() || drawData.empty())
		{
			return;
		}

		PerFrameResources::FrameUserData& frameUserData = m_perFrame.frameUserData[frameIndex];
		ensureMdiDrawDataBuffer(frameUserData, firstDrawIndex + static_cast<uint32_t>(drawData.size()));
		if (frameUserData.mdiDrawDataBuffer.isNull())
		{
			return;
		}

		writeHostVisibleBufferRange(*m_device.device,
		                            frameUserData.mdiDrawDataBuffer,
		                            static_cast<uint64_t>(firstDrawIndex) * sizeof(shaderio::DrawUniforms),
		                            drawData.data(),
		                            sizeof(shaderio::DrawUniforms) * drawData.size());
	}

	void RenderDevice::uploadGBufferMDIDrawData(uint32_t frameIndex, std::span<const shaderio::DrawUniforms> drawData)
	{
		if (frameIndex >= m_perFrame.frameUserData.size() || drawData.empty())
		{
			return;
		}

		PerFrameResources::FrameUserData& frameUserData = m_perFrame.frameUserData[frameIndex];
		ensureGBufferMdiDrawDataBuffer(frameUserData, static_cast<uint32_t>(drawData.size()));
		if (frameUserData.gbufferMdiDrawDataBuffer.isNull())
		{
			return;
		}

		writeHostVisibleBuffer(*m_device.device, frameUserData.gbufferMdiDrawDataBuffer, drawData.data(),
		                       sizeof(shaderio::DrawUniforms) * drawData.size());
	}

	void RenderDevice::uploadGBufferMDIDrawDataRange(uint32_t frameIndex,
	                                                 uint32_t firstDrawIndex,
	                                                 std::span<const shaderio::DrawUniforms> drawData)
	{
		if (frameIndex >= m_perFrame.frameUserData.size() || drawData.empty())
		{
			return;
		}

		PerFrameResources::FrameUserData& frameUserData = m_perFrame.frameUserData[frameIndex];
		ensureGBufferMdiDrawDataBuffer(frameUserData, firstDrawIndex + static_cast<uint32_t>(drawData.size()));
		if (frameUserData.gbufferMdiDrawDataBuffer.isNull())
		{
			return;
		}

		writeHostVisibleBufferRange(*m_device.device,
		                            frameUserData.gbufferMdiDrawDataBuffer,
		                            static_cast<uint64_t>(firstDrawIndex) * sizeof(shaderio::DrawUniforms),
		                            drawData.data(),
		                            sizeof(shaderio::DrawUniforms) * drawData.size());
	}

	void RenderDevice::uploadDepthMDIDrawData(uint32_t frameIndex, std::span<const shaderio::DrawUniforms> drawData)
	{
		if (frameIndex >= m_perFrame.frameUserData.size() || drawData.empty())
		{
			return;
		}

		PerFrameResources::FrameUserData& frameUserData = m_perFrame.frameUserData[frameIndex];
		ensureDepthMdiDrawDataBuffer(frameUserData, static_cast<uint32_t>(drawData.size()));
		if (frameUserData.depthMdiDrawDataBuffer.isNull())
		{
			return;
		}

		writeHostVisibleBuffer(*m_device.device, frameUserData.depthMdiDrawDataBuffer, drawData.data(),
		                       sizeof(shaderio::DrawUniforms) * drawData.size());
	}

	void RenderDevice::uploadDepthMDIDrawDataRange(uint32_t frameIndex,
	                                               uint32_t firstDrawIndex,
	                                               std::span<const shaderio::DrawUniforms> drawData)
	{
		if (frameIndex >= m_perFrame.frameUserData.size() || drawData.empty())
		{
			return;
		}

		PerFrameResources::FrameUserData& frameUserData = m_perFrame.frameUserData[frameIndex];
		ensureDepthMdiDrawDataBuffer(frameUserData, firstDrawIndex + static_cast<uint32_t>(drawData.size()));
		if (frameUserData.depthMdiDrawDataBuffer.isNull())
		{
			return;
		}

		writeHostVisibleBufferRange(*m_device.device,
		                            frameUserData.depthMdiDrawDataBuffer,
		                            static_cast<uint64_t>(firstDrawIndex) * sizeof(shaderio::DrawUniforms),
		                            drawData.data(),
		                            sizeof(shaderio::DrawUniforms) * drawData.size());
	}

	void RenderDevice::ensureGPUDrivenPersistentIndirectStream(uint32_t frameIndex, uint32_t requiredDrawCount)
	{
		if (frameIndex >= m_perFrame.frameUserData.size())
		{
			return;
		}

		PerFrameResources::FrameUserData& frameUserData = m_perFrame.frameUserData[frameIndex];
		ensureGPUDrivenPersistentIndirectStreamBuffer(frameUserData, requiredDrawCount);
	}

	rhi::ArgumentTableHandle RenderDevice::getGlobalBindlessGroup() const
	{
		return getCurrentMaterialArgumentTable();
	}

	rhi::BufferHandle RenderDevice::getCurrentTransientBufferHandle() const
	{
		uint32_t frameIndex = 0;
		if (m_perFrame.frameScheduler.frameCount() != 0)
		{
			frameIndex = m_perFrame.frameScheduler.currentFrameIndex();
		}
		if (frameIndex >= m_perFrame.frameUserData.size())
		{
			return {};
		}
		return m_perFrame.frameUserData[frameIndex].transientBufferRHI;
	}

	rhi::BufferHandle RenderDevice::getTransientBufferHandle(uint32_t frameIndex) const
	{
		if (frameIndex >= m_perFrame.frameUserData.size())
		{
			return {};
		}
		return m_perFrame.frameUserData[frameIndex].transientBufferRHI;
	}

	glm::vec4 RenderDevice::getMaterialBaseColorFactor(MaterialHandle handle) const
	{
		const MaterialResources::MaterialRecord* material = tryGetMaterial(handle);
		if (material)
		{
			return material->baseColorFactor;
		}
		return glm::vec4(1.0f);
	}

	int32_t RenderDevice::getMaterialBaseColorTextureIndex(MaterialHandle materialHandle,
	                                                       const GltfUploadResult* gltfModel) const
	{
		if (!gltfModel)
		{
			return -1;
		}

		const MaterialResources::MaterialRecord* material = tryGetMaterial(materialHandle);
		if (!material || material->baseColorTexture.isNull())
		{
			return -1;
		}

		// Find texture index in gltfModel->textures
		uint32_t gltfTextureBaseIndex = getGltfTextureBaseIndex();
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		if (loadPublishedSceneTransactionResources() != nullptr)
		{
			gltfTextureBaseIndex = 0u;
		}
#endif
		for (size_t i = 0; i < gltfModel->textures.size(); ++i)
		{
			if (gltfModel->textures[i] == material->baseColorTexture)
			{
				return static_cast<int32_t>(gltfTextureBaseIndex + i);
			}
		}

		return -1;
	}

	RenderDevice::MaterialTextureIndices RenderDevice::getMaterialTextureIndices(
		MaterialHandle materialHandle, const GltfUploadResult* gltfModel) const
	{
		MaterialTextureIndices result;

		if (!gltfModel)
		{
			return result;
		}

		const MaterialResources::MaterialRecord* material = tryGetMaterial(materialHandle);
		if (!material)
		{
			return result;
		}

		// Fill PBR factors
		result.metallicFactor = material->metallicFactor;
		result.roughnessFactor = material->roughnessFactor;
		result.normalScale = material->normalScale;
		result.occlusionStrength = material->occlusionStrength;
		result.emissiveFactor = material->emissiveFactor;

		uint32_t gltfTextureBaseIndex = getGltfTextureBaseIndex();
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		if (loadPublishedSceneTransactionResources() != nullptr)
		{
			gltfTextureBaseIndex = 0u;
		}
#endif

		// Helper to find texture index
		auto findTextureIndex = [&](TextureHandle handle) -> int32_t
		{
			if (handle.isNull())
			{
				return -1;
			}
			for (size_t i = 0; i < gltfModel->textures.size(); ++i)
			{
				if (gltfModel->textures[i] == handle)
				{
					return static_cast<int32_t>(gltfTextureBaseIndex + i);
				}
			}
			return -1;
		};

		result.baseColor = findTextureIndex(material->baseColorTexture);
		result.normal = findTextureIndex(material->normalTexture);
		result.metallicRoughness = findTextureIndex(material->metallicRoughnessTexture);
		result.occlusion = findTextureIndex(material->occlusionTexture);
		result.emissive = findTextureIndex(material->emissiveTexture);

		// Fill alpha properties
		result.alphaMode = material->alphaMode;
		result.alphaCutoff = material->alphaCutoff;

		return result;
	}

	void RenderDevice::updateBindlessTexture(uint32_t index, TextureHandle textureHandle)
	{
		const MaterialResources::TextureHotData* textureHot = tryGetTextureHot(textureHandle);
		if (!textureHot || textureHot->runtimeKind != MaterialResources::TextureRuntimeKind::materialSampled)
		{
			return;
		}

		// Wave 8: cache the adopted view handle; the shared materialSamplerHandle pairs with it
		// through combinedImageSampler ArgumentWrites in syncMaterialArgumentTable.
		if (index < m_materials.materialDescriptorViews.size())
		{
			m_materials.materialDescriptorViews[index] = textureHot->sampledViewHandle;
			m_materials.materialDescriptorValid[index] = 1;
			++m_materials.materialDescriptorGeneration;
		}
	}

	void RenderDevice::invalidateBindlessTexture(uint32_t index)
	{
		if (index >= m_materials.materialDescriptorViews.size() || index >= m_materials.materialDescriptorValid.size())
		{
			return;
		}

		m_materials.materialDescriptorViews[index] = {};
		if (m_materials.materialDescriptorValid[index] != 0)
		{
			m_materials.materialDescriptorValid[index] = 0;
			++m_materials.materialDescriptorGeneration;
		}
	}
} // namespace demo
