#include "GPUDrivenRenderer.h"
#include "RendererPipelines.h"
#include "scene/RenderDeviceSceneResources.h"
#include "../loader/GltfLoader.h"
#include "../common/ProfilerMarkers.h"
#include "ArgumentTables.h"
#include "BatchUploadContext.h"
#include "ClipSpaceConvention.h"
#include "EmbeddedShaderLibrary.h"
#include "MeshSDFQuality.h"
#include "UploadUtils.h"
#include "../loader/Ktx2Loader.h"
#include "../loader/SDFLoader.h"
#include "../scene/SceneUploadPlan.h"

#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
#include "../scene/SceneUploadPlanner.h"
#include "../scene/TransformSystem.h"
#include <mgif/scene_editor/SceneChangeCanonicalizer.h>
#endif

#include "_autogen/ao_denoise.slang.h"
#include "_autogen/clustered_light_cull.slang.h"
#include "_autogen/gtao.slang.h"
#include "_autogen/pt_debug_quad.slang.h"
#if DEMO_HAS_RTGI_KERNEL
#include "_autogen/rtgi_trace.metallib.h"
#include "_autogen/rt_reflection_trace.metallib.h"
#if defined(DEMO_HAS_INTRO_INDIRECT_KERNEL) && DEMO_HAS_INTRO_INDIRECT_KERNEL
#include "_autogen/intro_indirect_pt.metallib.h"
#endif
#endif
#if defined(DEMO_HAS_INTRO_REFERENCE_KERNEL) && DEMO_HAS_INTRO_REFERENCE_KERNEL
#include "_autogen/intro_reference_pt.metallib.h"
#endif
#include "_autogen/shader.bitonic_sort.slang.h"
#include "_autogen/shader.light_gpu_driven.slang.h"
#include "_autogen/shader.transparent_visibility_patch.slang.h"
#include "_autogen/shader.visibility_sort_keygen.slang.h"
#include "_autogen/ssr_denoise.slang.h"
#include "_autogen/ssr_trace.slang.h"
#if !defined(__ANDROID__)
#ifdef USE_SLANG
#include "_autogen/editor_highlight.slang.h"
#include "_autogen/editor_overlay.slang.h"
#include "_autogen/editor_picking.slang.h"
#endif
#endif
#ifdef DEMO_HAS_DXC_FINAL_SPIRV
#include "_autogen/shader.light.final.dxc.spv.h"
#endif

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <filesystem>
#include <limits>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <unordered_map>
#include <utility>

namespace demo
{
	namespace
	{
		[[nodiscard]] uint64_t nextEditorRendererIdentityValue() noexcept
		{
			static std::atomic<uint64_t> next{1u};
			uint64_t value = next.load(std::memory_order_relaxed);
			while (value != 0u && value != std::numeric_limits<uint64_t>::max())
			{
				if (next.compare_exchange_weak(
					value, value + 1u, std::memory_order_relaxed))
				{
					return value;
				}
			}
			return 0u;
		}

		constexpr bool kEnableExperimentalMeshletPath = true;
		constexpr bool kEnableShippingVisibilitySort = true;
		constexpr uint32_t kDebugCullSegmentCount = 24u;
		constexpr uint32_t kLightCoarseCullingThreadCount = 64u;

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
		constexpr uint32_t kVisibilitySortCategoryMask = 0xc0000000u;
		constexpr uint32_t kVisibilitySortKeyMask = 0x3fffffffu;
		constexpr uint32_t kVisibilitySortCategoryOpaque = 0x00000000u;
		constexpr uint32_t kVisibilitySortCategoryAlpha = 0x40000000u;
		constexpr uint32_t kVisibilitySortCategoryTransparent = 0x80000000u;
		constexpr uint32_t kMobileMaxTransparentDraws = 2048u;
		constexpr float kGPUDrivenHiZDepthEpsilon = 2.0e-3f;
		constexpr float kGPUDrivenHiZConservativeRadiusScale = 1.1f;
		constexpr float kGPUDrivenHiZConservativeRadiusBias = 0.1f;
		constexpr float kGPUDrivenHiZNearRejectEpsilon = 1.0e-4f;
		constexpr float kGPUDrivenHiZLargeObjectFootprintThreshold = 192.0f;
		constexpr float kGPUDrivenHiZFastCameraFallbackDistance = 8.0f;
		constexpr uint32_t kGPUDrivenLightPassTextureCount = kPackedGBufferTargetCount + 30u;
		constexpr uint32_t kGPUDrivenLightPassDepthTextureIndex = kPackedGBufferTargetCount;
		constexpr uint32_t kGPUDrivenLightPassSceneColorHdrIndex = kPackedGBufferTargetCount + 1u;
		constexpr uint32_t kGPUDrivenLightPassBloomHalfIndex = kPackedGBufferTargetCount + 2u;
		constexpr uint32_t kGPUDrivenLightPassBloomQuarterIndex = kPackedGBufferTargetCount + 3u;
		constexpr uint32_t kGPUDrivenLightPassVelocityIndex = kPackedGBufferTargetCount + 4u;
		constexpr uint32_t kGPUDrivenLightPassHistoryReadIndex = kPackedGBufferTargetCount + 5u;
		constexpr uint32_t kGPUDrivenLightPassHistoryWriteIndex = kPackedGBufferTargetCount + 6u;
		constexpr uint32_t kGPUDrivenLightPassIBLEnvironmentIndex = kPackedGBufferTargetCount + 7u;
		constexpr uint32_t kGPUDrivenLightPassAOIndex = kPackedGBufferTargetCount + 8u;
		constexpr uint32_t kGPUDrivenLightPassSSRIndex = kPackedGBufferTargetCount + 9u;
		constexpr uint32_t kGPUDrivenLightPassBloomEighthIndex = kPackedGBufferTargetCount + 10u;
		constexpr uint32_t kGPUDrivenLightPassBloomSixteenthIndex = kPackedGBufferTargetCount + 11u;
		constexpr uint32_t kGPUDrivenLightPassBloomThirtySecondIndex = kPackedGBufferTargetCount + 12u;
		constexpr uint32_t kGPUDrivenLightPassBloomUpsampleSixteenthIndex = kPackedGBufferTargetCount + 13u;
		constexpr uint32_t kGPUDrivenLightPassBloomUpsampleEighthIndex = kPackedGBufferTargetCount + 14u;
		constexpr uint32_t kGPUDrivenLightPassBloomUpsampleQuarterIndex = kPackedGBufferTargetCount + 15u;
		constexpr uint32_t kGPUDrivenLightPassBloomOutputIndex = kPackedGBufferTargetCount + 16u;
		constexpr uint32_t kGPUDrivenLightPassColorGradingLutIndex = kPackedGBufferTargetCount + 17u;
		// DDGI (Wave D3-1): probe atlas SRVs for the lighting SampleProbe path
		// (shader.light.slang kDDGIIrradianceAtlasIndex / kDDGIDepthAtlasIndex).
		constexpr uint32_t kGPUDrivenLightPassDDGIIrradianceIndex = kPackedGBufferTargetCount + 18u;
		constexpr uint32_t kGPUDrivenLightPassDDGIDepthIndex = kPackedGBufferTargetCount + 19u;
		constexpr uint32_t kGPUDrivenLightPassFlaxProbesDataIndex = kPackedGBufferTargetCount + 20u;
		constexpr uint32_t kGPUDrivenLightPassFlaxProbesDistanceIndex = kPackedGBufferTargetCount + 21u;
		constexpr uint32_t kGPUDrivenLightPassFlaxProbesIrradianceIndex = kPackedGBufferTargetCount + 22u;
		constexpr uint32_t kGPUDrivenLightPassRTGIIrradianceIndex = kPackedGBufferTargetCount + 23u;
		constexpr uint32_t kGPUDrivenLightPassRTReflectionIndex = kPackedGBufferTargetCount + 24u;
		// T6.3 RTGI debug views: raw diffuse / raw reflection / temporal history.
		constexpr uint32_t kGPUDrivenLightPassRTGIDiffuseRawIndex = kPackedGBufferTargetCount + 25u;
		constexpr uint32_t kGPUDrivenLightPassRTReflectionRawIndex = kPackedGBufferTargetCount + 26u;
		constexpr uint32_t kGPUDrivenLightPassRTGIHistoryIndex = kPackedGBufferTargetCount + 27u;
		// Phase 3C: 2.B Stochastic RT Direct Lighting (demodulated diffuse + GGX specular).
		constexpr uint32_t kGPUDrivenLightPassRTDirectDiffuseIndex = kPackedGBufferTargetCount + 28u;
		constexpr uint32_t kGPUDrivenLightPassRTDirectSpecularIndex = kPackedGBufferTargetCount + 29u;
		static_assert(kGPUDrivenLightPassTextureCount == shaderio::LLightingTextureCapacity,
		              "Metal lighting texture array must match the RHI lighting table");
		constexpr rhi::TextureFormat kGPUDrivenAOFormat          = rhi::TextureFormat::r16Sfloat;
		constexpr rhi::TextureFormat kGPUDrivenSSRFormat         = rhi::TextureFormat::rgba16Sfloat;
		constexpr rhi::TextureFormat kGPUDrivenShadowAtlasFormat = rhi::TextureFormat::d32Sfloat;

		// Visibility-patch synchronization contract:
		// 1. Every prefix producer is followed by compute-write -> compute-read
		//    visibility before the next scan/final dispatch consumes its output.
		//    The compute execution dependency also orders the alternating
		//    write-after-read side of the ping-pong pair.
		// 2. Reusing the pair for another category requires an explicit
		//    compute-read -> compute-write dependency before mode 0 overwrites A.
		// 3. Final indirect/count output remains compute-write -> draw-indirect-read.
		void recordVisibilityPatchScanReadAfterWriteBarrier(rhi::CommandBuffer& cmdBuffer)
		{
			cmdBuffer.barrier(rhi::StageFlags::compute,
			                  rhi::StageFlags::compute,
			                  rhi::HazardFlags::bufferWrites);
		}

		void recordVisibilityPatchPrefixReuseWriteAfterReadBarrier(rhi::CommandBuffer& cmdBuffer)
		{
			cmdBuffer.barrier(rhi::StageFlags::compute,
			                  rhi::StageFlags::compute,
			                  rhi::HazardFlags::readBeforeWrite);
		}

		void recordVisibilityPatchIndirectReadBarrier(rhi::CommandBuffer& cmdBuffer)
		{
			cmdBuffer.barrier(rhi::StageFlags::compute,
			                  rhi::StageFlags::commandInput,
			                  rhi::HazardFlags::drawArguments | rhi::HazardFlags::bufferWrites);
		}

		uint64_t estimateImageBytes(rhi::Extent2D extent, uint32_t bytesPerPixel)
		{
			return static_cast<uint64_t>(extent.width) * static_cast<uint64_t>(extent.height) * bytesPerPixel;
		}

		[[nodiscard]] uint32_t textureUploadMipExtent(uint32_t extent, uint32_t mip) noexcept
		{
			return mip >= 32u ? 1u : std::max(extent >> mip, 1u);
		}

#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		[[nodiscard]] editor::SceneDigest concreteProjectionIdentityDigest(
			editor::StableSceneId id,
			uint64_t runtimeIndex)
		{
			std::vector<uint8_t> bytes;
			bytes.reserve(25u);
			const auto append = [&bytes](uint64_t value, unsigned count)
			{
				for (unsigned index = 0u; index < count; ++index)
				{
					bytes.push_back(static_cast<uint8_t>(value & 0xffu));
					value >>= 8u;
				}
			};
			append(static_cast<uint8_t>(id.kind), 1u);
			append(id.authority.value, 8u);
			append(id.slot, 4u);
			append(id.generation, 4u);
			append(runtimeIndex, 8u);
			return editor::SceneChangeCanonicalizer::computeSha256(bytes);
		}
#endif

		constexpr const char* kGPUDrivenDefaultIBLEnvironmentPath = "resources/environment/lilienstein_4k.ktx2";

		uint32_t bytesPerPixelForFormat(rhi::TextureFormat format)
		{
			switch (format)
			{
			case rhi::TextureFormat::bgra8Unorm:
			case rhi::TextureFormat::rgba8Unorm:
			case rhi::TextureFormat::rgba8Srgb:
			case rhi::TextureFormat::r11g11b10Ufloat:
				return 4u;
			case rhi::TextureFormat::rg16Sfloat:
				return 4u;
			case rhi::TextureFormat::rgba16Sfloat:
				return 8u;
			default:
				return 0u;
			}
		}

		uint64_t estimateTextureBytes(rhi::Extent2D extent, rhi::TextureFormat format)
		{
			return static_cast<uint64_t>(extent.width) * static_cast<uint64_t>(extent.height)
				* static_cast<uint64_t>(bytesPerPixelForFormat(format));
		}


		const char* formatDisplayName(rhi::TextureFormat format)
		{
			switch (format)
			{
			case rhi::TextureFormat::bgra8Unorm:
				return "B8G8R8A8_UNORM";
			case rhi::TextureFormat::rgba8Unorm:
				return "R8G8B8A8_UNORM";
			case rhi::TextureFormat::rgba8Srgb:
				return "R8G8B8A8_SRGB";
			case rhi::TextureFormat::rgba16Sfloat:
				return "R16G16B16A16_SFLOAT";
			case rhi::TextureFormat::r11g11b10Ufloat:
				return "B10G11R11_UFLOAT";
			case rhi::TextureFormat::rg16Sfloat:
				return "R16G16_SFLOAT";
			case rhi::TextureFormat::undefined:
				return "Undefined";
			default:
				return "Other";
			}
		}

		glm::vec3 safeNormalize(const glm::vec3& value, const glm::vec3& fallback)
		{
			const float length = glm::length(value);
			return length > 1.0e-5f ? value / length : fallback;
		}

		glm::mat4 resolveSceneLightTransform(const SceneLight& light,
		                                     std::span<const SceneNode> sceneNodes,
		                                     std::span<const GltfNodeData> gltfNodes)
		{
			if (light.nodeIndex >= 0)
			{
				const size_t nodeIndex = static_cast<size_t>(light.nodeIndex);
				if (nodeIndex < sceneNodes.size())
				{
					return sceneNodes[nodeIndex].worldTransform;
				}
				if (nodeIndex < gltfNodes.size())
				{
					return gltfNodes[nodeIndex].worldTransform;
				}
			}
			return glm::mat4(1.0f);
		}

		glm::vec3 sceneLightTravelDirection(const glm::mat4& transform)
		{
			return safeNormalize(glm::vec3(transform * glm::vec4(0.0f, 0.0f, -1.0f, 0.0f)),
			                     glm::vec3(-0.45f, -0.8f, -0.25f));
		}

		float sceneLightEffectiveRange(const SceneLight& light, const GPUDrivenSceneView& sceneView)
		{
			if (light.range > 0.0f)
			{
				return light.range;
			}
			if (sceneView.sceneBoundsValid)
			{
				return std::max(glm::length(sceneView.sceneBoundsMax - sceneView.sceneBoundsMin) * 1.25f, 4.0f);
			}
			return 32.0f;
		}

		float halton(uint64_t index, uint32_t base)
		{
			float result = 0.0f;
			float fraction = 1.0f / static_cast<float>(base);
			while (index > 0)
			{
				result += static_cast<float>(index % base) * fraction;
				index /= base;
				fraction /= static_cast<float>(base);
			}
			return result;
		}

		uint32_t buildGPUDrivenFlags(const MeshRecord& mesh)
		{
			uint32_t flags = shaderio::LGPUCullFlagFrustumCulling | shaderio::LGPUCullFlagOcclusionCulling;
			if (mesh.alphaMode == shaderio::LAlphaBlend)
			{
				flags = shaderio::LGPUCullFlagFrustumCulling | shaderio::LGPUCullFlagTransparent;
			}
			else if (mesh.alphaMode == shaderio::LAlphaMask)
			{
				flags |= shaderio::LGPUCullFlagAlphaMask;
			}
			return flags;
		}

		uint32_t buildMeshletGPUDrivenFlags(const MeshRecord& mesh)
		{
			uint32_t flags = shaderio::LGPUCullFlagFrustumCulling | shaderio::LGPUCullFlagOcclusionCulling;
			if (mesh.alphaMode == shaderio::LAlphaBlend)
			{
				flags = shaderio::LGPUCullFlagFrustumCulling | shaderio::LGPUCullFlagTransparent;
			}
			else if (mesh.alphaMode == shaderio::LAlphaMask)
			{
				flags |= shaderio::LGPUCullFlagAlphaMask;
			}
			return flags;
		}

		glm::vec4 transformBoundsSphere(const glm::mat4& transform, const glm::vec4& localSphere)
		{
			const glm::vec3 worldCenter = glm::vec3(transform * glm::vec4(glm::vec3(localSphere), 1.0f));
			const float scaleX = glm::length(glm::vec3(transform[0]));
			const float scaleY = glm::length(glm::vec3(transform[1]));
			const float scaleZ = glm::length(glm::vec3(transform[2]));
			const float maxScale = std::max(scaleX, std::max(scaleY, scaleZ));
			return glm::vec4(worldCenter, std::max(localSphere.w * maxScale, 0.0f));
		}

		glm::vec4 computeTransformedBoundsSphere(const MeshRecord& meshRecord, const glm::mat4& transform)
		{
			const glm::vec3 localMin = meshRecord.localBoundsMin;
			const glm::vec3 localMax = meshRecord.localBoundsMax;
			const glm::vec3 corners[8] = {
				{localMin.x, localMin.y, localMin.z},
				{localMax.x, localMin.y, localMin.z},
				{localMin.x, localMax.y, localMin.z},
				{localMax.x, localMax.y, localMin.z},
				{localMin.x, localMin.y, localMax.z},
				{localMax.x, localMin.y, localMax.z},
				{localMin.x, localMax.y, localMax.z},
				{localMax.x, localMax.y, localMax.z},
			};

			glm::vec3 worldMin = glm::vec3(transform * glm::vec4(corners[0], 1.0f));
			glm::vec3 worldMax = worldMin;
			for (uint32_t i = 1; i < 8; ++i)
			{
				const glm::vec3 worldCorner = glm::vec3(transform * glm::vec4(corners[i], 1.0f));
				worldMin = glm::min(worldMin, worldCorner);
				worldMax = glm::max(worldMax, worldCorner);
			}

			const glm::vec3 center = (worldMin + worldMax) * 0.5f;
			const float radius = glm::length(worldMax - center);
			return glm::vec4(center, radius);
		}

		void includeBoundsSphere(glm::vec3& boundsMin, glm::vec3& boundsMax, bool& boundsValid, const glm::vec4& sphere)
		{
			if (sphere.w <= 0.0f)
			{
				return;
			}

			const glm::vec3 center = glm::vec3(sphere);
			const glm::vec3 extent(sphere.w);
			const glm::vec3 sphereMin = center - extent;
			const glm::vec3 sphereMax = center + extent;
			boundsMin = boundsValid ? glm::min(boundsMin, sphereMin) : sphereMin;
			boundsMax = boundsValid ? glm::max(boundsMax, sphereMax) : sphereMax;
			boundsValid = true;
		}

		void includeMeshBounds(glm::vec3& boundsMin, glm::vec3& boundsMax, bool& boundsValid, const MeshRecord& mesh)
		{
			boundsMin = boundsValid ? glm::min(boundsMin, mesh.worldBoundsMin) : mesh.worldBoundsMin;
			boundsMax = boundsValid ? glm::max(boundsMax, mesh.worldBoundsMax) : mesh.worldBoundsMax;
			boundsValid = true;
		}

		uint32_t nextPowerOfTwo(uint32_t value)
		{
			if (value <= 1u)
			{
				return 1u;
			}

			--value;
			value |= value >> 1u;
			value |= value >> 2u;
			value |= value >> 4u;
			value |= value >> 8u;
			value |= value >> 16u;
			return value + 1u;
		}

		uint32_t computeBitonicSortPassCount(uint32_t visibleCount)
		{
			uint32_t passes = 0;
			for (uint32_t width = 2; width <= std::max(visibleCount, 1u); width <<= 1u)
			{
				for (uint32_t stride = width >> 1u; stride > 0; stride >>= 1u)
				{
					++passes;
				}
			}
			return passes;
		}

		uint32_t encodeSortableFloatKey(float value)
		{
			uint32_t bits = 0u;
			static_assert(sizeof(bits) == sizeof(value));
			std::memcpy(&bits, &value, sizeof(bits));
			return bits;
		}

		uint32_t encodeVisibilitySortKey(uint32_t categoryValue, uint32_t subKey)
		{
			return categoryValue | (subKey & kVisibilitySortKeyMask);
		}

		constexpr uint32_t kMaxReasonableGPUDrivenObjectCount = 1u << 20;

#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		enum class TransactionTexturePlanError : uint8_t
		{
			none = 0,
			payloadRange,
			payloadKind,
			rawMetadata,
			ktxDecode,
			ktxMipRange,
			unsupportedFormat,
			footprint,
		};

		struct TransactionTexturePlanValidation
		{
			TransactionTexturePlanError error{TransactionTexturePlanError::none};
			TextureUploadValidationError footprintError{TextureUploadValidationError::none};
			uint32_t textureIndex{0u};
			std::string detail;

			[[nodiscard]] bool valid() const noexcept
			{
				return error == TransactionTexturePlanError::none;
			}
		};

		[[nodiscard]] const char* transactionTexturePlanErrorName(TransactionTexturePlanError error) noexcept
		{
			switch (error)
			{
			case TransactionTexturePlanError::none:              return "none";
			case TransactionTexturePlanError::payloadRange:      return "payload-range";
			case TransactionTexturePlanError::payloadKind:       return "payload-kind";
			case TransactionTexturePlanError::rawMetadata:       return "raw-metadata";
			case TransactionTexturePlanError::ktxDecode:         return "ktx-decode";
			case TransactionTexturePlanError::ktxMipRange:       return "ktx-mip-range";
			case TransactionTexturePlanError::unsupportedFormat: return "unsupported-format";
			case TransactionTexturePlanError::footprint:         return "footprint";
			default:                                             return "unknown";
			}
		}

		[[nodiscard]] std::string transactionTexturePlanErrorMessage(
			const TransactionTexturePlanValidation& validation)
		{
			std::string message = "transaction texture upload validation failed: texture=" +
				std::to_string(validation.textureIndex) + " code=" +
				transactionTexturePlanErrorName(validation.error);
			if (validation.footprintError != TextureUploadValidationError::none)
			{
				message += " footprint=";
				message += textureUploadValidationErrorName(validation.footprintError);
			}
			if (!validation.detail.empty())
			{
				message += " detail=";
				message += validation.detail;
			}
			return message;
		}

		[[nodiscard]] TransactionTexturePlanValidation validateTransactionTextureUploadPlans(
			const SceneAsset& asset,
			const SceneUploadPlan& plan,
			const rhi::Device* device)
		{
			for (const TextureUploadPlan& texturePlan : plan.textures)
			{
				TransactionTexturePlanValidation failure{};
				failure.textureIndex = texturePlan.textureIndex;
				if (texturePlan.textureIndex >= asset.textures.size())
				{
					failure.error = TransactionTexturePlanError::payloadRange;
					failure.detail = "texture index exceeds the candidate asset";
					return failure;
				}
				const SceneTexture& texture = asset.textures[texturePlan.textureIndex];
				const uint64_t payloadCapacity = static_cast<uint64_t>(asset.texturePayload.size());
				if (texturePlan.payloadByteSize == 0u ||
					texturePlan.payloadSrcOffset > payloadCapacity ||
					texturePlan.payloadByteSize > payloadCapacity - texturePlan.payloadSrcOffset ||
					texture.payloadOffset > payloadCapacity ||
					texture.payloadSize > payloadCapacity - texture.payloadOffset ||
					texturePlan.payloadSrcOffset != texture.payloadOffset ||
					texturePlan.payloadByteSize != texture.payloadSize)
				{
					failure.error = TransactionTexturePlanError::payloadRange;
					failure.detail = "plan and asset payload ranges are not the same bounded slice";
					return failure;
				}

				const bool isKtx = texturePlan.payloadKind == TexturePayloadKind::Ktx2Container;
				if (isKtx != texture.isKtx2)
				{
					failure.error = TransactionTexturePlanError::payloadKind;
					failure.detail = "plan payload kind differs from the candidate asset";
					return failure;
				}
				const uint8_t* payload = asset.texturePayload.data() + texturePlan.payloadSrcOffset;
				const size_t payloadSize = static_cast<size_t>(texturePlan.payloadByteSize);
				if (!isKtx)
				{
					if ((texturePlan.format != rhi::TextureFormat::rgba8Unorm &&
						 texturePlan.format != rhi::TextureFormat::rgba8Srgb) ||
						texturePlan.format != texture.format ||
						texturePlan.width != texture.width || texturePlan.height != texture.height ||
						texturePlan.mipLevels != 1u || texture.mipLevels != 1u)
					{
						failure.error = TransactionTexturePlanError::rawMetadata;
						failure.detail = "raw payload must describe one RGBA8 mip";
						return failure;
					}
					const rhi::TextureDesc desc{
						.dimension = rhi::TextureDimension::e2D,
						.format = texturePlan.format,
						.extent = {texturePlan.width, texturePlan.height, 1u},
						.mipLevels = 1u,
						.arrayLayers = 1u,
					};
					const rhi::BufferTextureCopyDesc region{
						.aspect = rhi::TextureAspect::color,
						.layerCount = 1u,
						.width = texturePlan.width,
						.height = texturePlan.height,
						.depth = 1u,
					};
					const TextureUploadValidationResult footprint = validateTextureUploadRegion(
						desc, region, 0u, texturePlan.payloadByteSize, texturePlan.payloadByteSize);
					if (!footprint.valid() || footprint.requiredBytes != texturePlan.payloadByteSize)
					{
						failure.error = TransactionTexturePlanError::footprint;
						failure.footprintError = footprint.error;
						failure.detail = "raw bytes are not the exact decoded RGBA8 footprint";
						return failure;
					}
					continue;
				}

				Ktx2Loader loader;
				Ktx2Loader::Ktx2Texture ktx;
				const Ktx2ContainerValidationResult containerValidation =
					validateKtx2ContainerRanges(std::span<const uint8_t>{payload, payloadSize});
				if (!containerValidation.valid())
				{
					failure.error = TransactionTexturePlanError::ktxMipRange;
					failure.detail = std::string("container-") +
						ktx2ContainerValidationErrorName(containerValidation.error);
					return failure;
				}
				if (!loader.loadFromMemory(payload, payloadSize, ktx))
				{
					failure.error = TransactionTexturePlanError::ktxDecode;
					failure.detail = loader.getLastError();
					return failure;
				}
				if (device != nullptr && !device->isFormatSupported(
						ktx.format, rhi::FormatFeatureFlag::sampledImage))
				{
					failure.error = TransactionTexturePlanError::unsupportedFormat;
					failure.detail = "decoded KTX format is not sampleable";
					return failure;
				}
				const rhi::TextureDesc desc{
					.dimension = rhi::TextureDimension::e2D,
					.format = ktx.format,
					.extent = {ktx.width, ktx.height, 1u},
					.mipLevels = std::max(ktx.mipLevels, 1u),
					.arrayLayers = 1u,
				};
				const uint64_t decodedBytes = static_cast<uint64_t>(ktx.data.size());
				if (ktx.mipOffsets.size() < desc.mipLevels || ktx.mipSizes.size() < desc.mipLevels)
				{
					failure.error = TransactionTexturePlanError::ktxMipRange;
					failure.detail = "decoded KTX mip tables are incomplete";
					return failure;
				}
				for (uint32_t mip = 0u; mip < desc.mipLevels; ++mip)
				{
					const uint64_t offset = ktx.mipOffsets[mip];
					const uint64_t declaredBytes = ktx.mipSizes[mip];
					if (declaredBytes == 0u || offset > decodedBytes || declaredBytes > decodedBytes - offset)
					{
						failure.error = TransactionTexturePlanError::ktxMipRange;
						failure.detail = "decoded KTX mip range exceeds its staging payload";
						return failure;
					}
					const rhi::BufferTextureCopyDesc region{
						.bufferOffset = offset,
						.aspect = rhi::TextureAspect::color,
						.mipLevel = mip,
						.layerCount = 1u,
						.width = textureUploadMipExtent(desc.extent.width, mip),
						.height = textureUploadMipExtent(desc.extent.height, mip),
						.depth = 1u,
					};
					const TextureUploadValidationResult footprint = validateTextureUploadRegion(
						desc, region, 0u, decodedBytes, decodedBytes);
					if (!footprint.valid() || footprint.requiredBytes > declaredBytes)
					{
						failure.error = TransactionTexturePlanError::footprint;
						failure.footprintError = footprint.error;
						failure.detail = "decoded KTX mip is smaller than its exact block footprint";
						return failure;
					}
				}
			}
			return {};
		}
#endif

		[[nodiscard]] rhi::TextureAspect sceneDepthAspect(rhi::TextureFormat format)
		{
			switch (format)
			{
			case rhi::TextureFormat::d24UnormS8:
			case rhi::TextureFormat::d32SfloatS8:
				return rhi::TextureAspect::depthStencil;
			default:
				return rhi::TextureAspect::depth;
			}
		}
	} // namespace

#if !defined(__ANDROID__)
	class GPUDrivenEditorOccurrencePass final : public RenderPassNode
	{
	public:
		explicit GPUDrivenEditorOccurrencePass(GPUDrivenRenderer& renderer) noexcept
			: m_renderer(&renderer)
		{
		}

		[[nodiscard]] const char* getName() const override
		{
			return "GPUDrivenEditorOccurrence";
		}

		[[nodiscard]] HandleSlice<PassResourceDependency>
		getDependencies() const override
		{
			static const std::array dependencies{
				PassResourceDependency::buffer(
					kPassVertexBufferHandle, ResourceAccess::read,
					rhi::StageFlags::vertexShader, rhi::HazardFlags::bufferWrites).required(false),
			};
			return {dependencies.data(),
			        static_cast<uint32_t>(dependencies.size())};
		}

		void execute(const PassContext& context) const override
		{
			if (m_renderer != nullptr)
			{
				m_renderer->executeEditorOccurrencePass(context);
			}
		}

	private:
		GPUDrivenRenderer* m_renderer{nullptr};
	};

	class GPUDrivenEditorHighlightPass final : public RenderPassNode
	{
	public:
		explicit GPUDrivenEditorHighlightPass(GPUDrivenRenderer& renderer) noexcept
			: m_renderer(&renderer)
		{
		}

		[[nodiscard]] const char* getName() const override
		{
			return "GPUDrivenEditorHighlight";
		}

		[[nodiscard]] HandleSlice<PassResourceDependency>
		getDependencies() const override
		{
				static const std::array dependencies{
					PassResourceDependency::texture(
						kPassOutputHandle, ResourceAccess::readWrite,
						rhi::StageFlags::rasterColorOut,
						rhi::HazardFlags::textureWrites,
						rhi::ResourceState::ColorAttachment).required(),
			};
			return {dependencies.data(),
			        static_cast<uint32_t>(dependencies.size())};
		}

		void execute(const PassContext& context) const override
		{
			if (m_renderer != nullptr)
			{
				m_renderer->executeEditorHighlightPass(context);
			}
		}

	private:
		GPUDrivenRenderer* m_renderer{nullptr};
	};
#endif

#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
	class GPUDrivenSceneTransactionBridge final : public editor::SceneTransactionBackend
	{
	public:
		explicit GPUDrivenSceneTransactionBridge(GPUDrivenRenderer& owner)
			: m_owner(owner)
		{
			m_nextConcreteHandleIndices.fill(1u);
		}

		~GPUDrivenSceneTransactionBridge() override
		{
			(void)destroyResourceSet(m_candidateConcrete != nullptr
				? m_candidateConcrete->resources
				: nullptr);
			(void)destroyResourceSet(m_activeConcrete != nullptr
				? m_activeConcrete->resources
				: nullptr);
			for (RetirementRecord& retirement : m_retirements)
			{
				(void)destroyResourceSet(retirement.resources);
			}
			for (auto& [_, retirement] : m_retirementReservations)
			{
				(void)destroyResourceSet(retirement.resources);
			}
			while (!m_resourceOwners.empty())
			{
				const uint64_t diagnosticId = m_resourceOwners.begin()->first;
				const std::shared_ptr<ResourceSet> resources =
					m_resourceOwners.begin()->second;
				if (resources != nullptr && !resources->destroyed)
				{
					(void)destroyResourceSet(resources);
				}
				m_resourceOwners.erase(diagnosticId);
			}
			m_owner.m_renderer.m_sceneTransactionResources.store(
				nullptr, std::memory_order_release);
			m_owner.m_sceneTransactionRendererState.store(
				nullptr, std::memory_order_release);
			m_owner.m_renderer.m_sceneTransactionPublishedGeneration.store(
				0u, std::memory_order_release);
		}

		RendererSceneTransactionInitializationResult initialize(
			RendererSceneTransactionInitialState initialState) noexcept
		{
			const std::lock_guard lock(m_mutex);
			RendererSceneTransactionInitializationResult result;
			const editor::RendererTargetFence& fence = initialState.publication.fence;
			if (m_publisher != nullptr)
			{
				result.error = editor::SceneApplyError::InvalidState;
				result.message = "scene transaction publisher is already initialized";
				return result;
			}
			if (fence.backend != m_owner.m_renderer.sceneTransactionBackend())
			{
				result.error = editor::SceneApplyError::RendererMismatch;
				result.message = "initial scene fence backend differs from renderer backend";
				return result;
			}
			std::string ownerError;
			if (!validateProjectionOwner(initialState.ownerCapability,
				initialState.activeAsset, initialState.publication.mapping,
				ownerError))
			{
				result.error = editor::SceneApplyError::StaleObjectGeneration;
				result.message = ownerError.empty()
					? "initial projection owner capability is invalid"
					: std::move(ownerError);
				return result;
			}
			if (!uploadPlanHeaderMatchesFence(initialState.activePlan.header, fence))
			{
				result.error = editor::SceneApplyError::MappingMismatch;
				result.message = "initial upload plan envelope differs from renderer fence";
				return result;
			}
			const SceneUploadPlanValidationResult planValidation =
				SceneUploadPlanner::validate(
					makeSceneAssetView(initialState.activeAsset),
					initialState.activePlan);
			if (!planValidation.valid)
			{
				result.error = editor::SceneApplyError::InvalidPayload;
				result.message = planValidation.error;
				return result;
			}

			try
			{
				ConcreteAuthorityBuild concreteAuthority = buildConcreteAuthority(
					initialState.activeAsset,
					initialState.publication.mapping,
					{},
					m_nextConcreteHandleIndices);
				if (!concreteAuthority.valid())
				{
					result.error = editor::SceneApplyError::StaleObjectGeneration;
					result.message = std::move(concreteAuthority.error);
					return result;
				}
				const rhi::Device* validationDevice =
					m_owner.m_renderer.sceneTransactionDeviceInitialized()
						? &m_owner.m_renderer.getRHIDevice()
						: nullptr;
				const TransactionTexturePlanValidation textureValidation =
					validateTransactionTextureUploadPlans(
						initialState.activeAsset, initialState.activePlan, validationDevice);
				if (!textureValidation.valid())
				{
					result.error = editor::SceneApplyError::InvalidPayload;
					result.message = transactionTexturePlanErrorMessage(textureValidation);
					return result;
				}
				std::shared_ptr<ConcreteGeneration> concrete = buildConcreteGeneration(
					initialState.activeAsset,
					initialState.activePlan,
					initialState.publication.mapping,
					std::move(concreteAuthority.records),
					concreteAuthority.nextHandleIndices);
				concrete->generation = initialState.publication.generation;
				concrete->descriptorGeneration =
					initialState.publication.descriptorGeneration;
				if (m_owner.m_renderer.sceneTransactionDeviceInitialized() &&
					!initialState.publication.resources.empty())
				{
					auto resources = std::make_shared<ResourceSet>();
					resources->device = &m_owner.m_renderer.getRHIDevice();
					resources->deviceRecords = concrete->deviceRecords;
					resources->deviceRecords->frameUse =
						std::make_shared<RenderDevice::SceneTransactionResources::FrameUseState>();
					resources->lastUseTokens =
						initialState.publication.lastUseSubmissionTokens;
					if (rhi::Queue* graphics = resources->device->getQueue(
							rhi::QueueClass::graphics))
					{
						resources->deviceRecords->frameUse->queue = graphics->identity();
					}
					resources->owned.reserve(initialState.publication.resources.size());
					for (const editor::SceneJournalResource& resource :
					     initialState.publication.resources)
					{
						resources->owned.push_back(OwnedResource{.journal = resource});
						m_resourceOwners[resource.diagnosticId.value] = resources;
						m_nextResourceDiagnosticId = std::max(
							m_nextResourceDiagnosticId, resource.diagnosticId.value);
					}
					concrete->resources = std::move(resources);
				}
				m_counters = std::make_unique<editor::SceneDeltaCounters>();
				m_publisher = std::make_unique<editor::RendererScenePublisher>(
					std::move(initialState.publication), *this, *m_counters);
				m_activeAsset = std::move(initialState.activeAsset);
				m_activePlan = std::move(initialState.activePlan);
				m_activeOwnerCapability = std::move(initialState.ownerCapability);
				m_activeConcrete = std::move(concrete);
				m_activeConcrete->rendererState->generation =
					m_activeConcrete->generation;
				m_activeConcrete->rendererState->descriptorGeneration =
					m_activeConcrete->descriptorGeneration;
				m_activeConcrete->deviceRecords->publicationGeneration =
					m_activeConcrete->generation;
				m_owner.m_renderer.m_sceneTransactionResources.store(
					m_activeConcrete->deviceRecords, std::memory_order_release);
				m_owner.m_sceneTransactionRendererState.store(
					m_activeConcrete->rendererState, std::memory_order_release);
				m_owner.m_renderer.m_sceneTransactionPublishedGeneration.store(
					m_activeConcrete->generation, std::memory_order_release);
				m_nextConcreteHandleIndices =
					m_activeConcrete->nextConcreteHandleIndices;
				result.initialized = true;
				result.error = editor::SceneApplyError::None;
			}
			catch (const std::bad_alloc&)
			{
				m_publisher.reset();
				m_counters.reset();
				m_activeConcrete.reset();
				result.error = editor::SceneApplyError::AllocationFailure;
				result.message = "scene transaction initialization allocation failed";
			}
			catch (const std::exception& exception)
			{
				m_publisher.reset();
				m_counters.reset();
				m_activeConcrete.reset();
				result.error = editor::SceneApplyError::InvalidState;
				result.message = exception.what();
			}
			return result;
		}

		editor::SceneApplyResult applySceneChanges(
			const editor::ApplySceneChangeRequest& request) noexcept
		{
			const std::lock_guard lock(m_mutex);
			if (m_publisher == nullptr)
			{
				return uninitializedResult(request);
			}
			std::string ownerError;
			if (m_activeConcrete == nullptr ||
				!validateProjectionOwner(m_activeOwnerCapability,
					m_activeConcrete->asset, m_activeConcrete->mapping,
					ownerError) ||
				!request.ownerCapability.sameOwner(m_activeOwnerCapability) ||
				!validateProjectionOwner(request.ownerCapability,
					m_activeConcrete->asset, request.targetMapping, ownerError))
			{
				return reject(request,
					editor::SceneApplyError::StaleObjectGeneration,
					ownerError.empty()
						? "incremental projection owner capability is invalid"
						: std::move(ownerError),
					editor::FullRebuildReason::MappingMismatch);
			}
			const std::optional<std::string> provenanceError =
				validateLiveHandles(request.changes, request.targetMapping);
			if (provenanceError)
			{
				return reject(request, editor::SceneApplyError::StaleObjectGeneration,
					*provenanceError, editor::FullRebuildReason::MappingMismatch);
			}
			if (matchesPublishedCanonicalIdentity(request))
			{
				if (!canonicalBytesMatchPublished(request))
				{
					return identityCollisionResult(request);
				}
				return m_publisher->applySceneChanges(request);
			}
			if (const auto rejection = m_publisher->preflightSceneChanges(request))
			{
				return *rejection;
			}
			const editor::SceneChangeValidation canonical =
				editor::SceneChangeCanonicalizer::validateCanonical(
					request.changes, request.canonicalBytes);
			if (!canonical.valid())
			{
				return m_publisher->applySceneChanges(request);
			}
			const auto& uploads = request.stagePlan.uploads;
			if (m_owner.m_renderer.sceneTransactionDeviceInitialized() &&
				(!request.stagePlan.submissions.empty() ||
				 !request.stagePlan.retireResourceDiagnosticIds.empty() ||
				 request.stagePlan.placeholderResourceCount != 0u ||
				 uploads.geometryUploadCalls != 0u ||
				 uploads.geometryBytesUploaded != 0u ||
				 uploads.geometryRangesUploaded != 0u ||
				 uploads.textureUploadCalls != 0u ||
				 uploads.textureBytesUploaded != 0u ||
				 uploads.textureSubresourcesUploaded != 0u ||
				 uploads.otherUploadCalls != 0u ||
				 uploads.otherBytesUploaded != 0u ||
				 uploads.otherRangesUploaded != 0u))
			{
				return reject(request, editor::SceneApplyError::InvalidPayload,
					"incremental scene edits cannot stage uploads, submissions, or retirements",
					editor::FullRebuildReason::StructuralTopology);
			}
			if (containsStructuralIncrementalWork(request.changes))
			{
				return reject(request, editor::SceneApplyError::InvalidPayload,
					"hierarchy and topology changes require an explicit full snapshot",
					editor::FullRebuildReason::StructuralTopology);
			}
			m_pendingFullSnapshot = false;
			m_pendingOwnerCapability = request.ownerCapability;
			m_pendingSubmissionCount = static_cast<uint32_t>(
				request.stagePlan.submissions.size());
			m_candidatePrepared = false;
			editor::SceneApplyResult result = m_publisher->applySceneChanges(request);
			if (result.disposition == editor::SceneApplyDisposition::AcceptedIncremental)
			{
				commitCandidate(request.changes, request.targetMapping);
			}
			clearCandidate();
			if (result.disposition == editor::SceneApplyDisposition::AcceptedIncremental)
			{
				// Maintenance is deliberately an accepted-transaction boundary. A
				// stale, gap, mapping, handle, or plan rejection must not collect a
				// retirement that happened to complete just before the request.
				(void)drainRetirements();
				result.countersAfter = m_counters->snapshot();
				result.counterDelta = editor::sceneDeltaCounterDelta(
					result.countersBefore, result.countersAfter);
			}
			return result;
		}

		editor::SceneApplyResult applyFullSceneSnapshot(
			const ApplyFullSceneSnapshotRequest& request) noexcept
		{
			const std::lock_guard lock(m_mutex);
			if (m_publisher == nullptr)
			{
				return uninitializedResult(request.transaction);
			}
			std::string ownerError;
			if (m_activeConcrete == nullptr ||
				!validateProjectionOwner(m_activeOwnerCapability,
					m_activeConcrete->asset, m_activeConcrete->mapping,
					ownerError) ||
				!request.ownerCapability.sameOwner(m_activeOwnerCapability) ||
				!request.ownerCapability.sameSeal(
					request.transaction.ownerCapability) ||
				!validateProjectionOwner(request.ownerCapability,
				request.candidateAsset, request.transaction.targetMapping,
				ownerError))
			{
				return reject(request.transaction,
					editor::SceneApplyError::StaleObjectGeneration,
					ownerError.empty()
					? "full-snapshot projection owner capability is invalid"
					: std::move(ownerError),
					editor::FullRebuildReason::MappingMismatch);
			}
			ConcreteAuthorityBuild concreteAuthority;
			try
			{
				concreteAuthority = buildConcreteAuthority(
					request.candidateAsset,
					request.transaction.targetMapping,
					m_activeConcrete != nullptr
						? std::span<const ConcreteLiveHandleRecord>{
							m_activeConcrete->liveHandles}
						: std::span<const ConcreteLiveHandleRecord>{},
					m_nextConcreteHandleIndices);
			}
			catch (const std::bad_alloc&)
			{
				clearCandidate();
				return reject(request.transaction,
					editor::SceneApplyError::AllocationFailure,
					"full snapshot concrete-authority validation allocation failed",
					editor::FullRebuildReason::MappingMismatch);
			}
			if (!concreteAuthority.valid())
			{
				return reject(request.transaction,
					editor::SceneApplyError::StaleObjectGeneration,
					std::move(concreteAuthority.error),
					editor::FullRebuildReason::MappingMismatch);
			}
			if (matchesPublishedCanonicalIdentity(request.transaction))
			{
				if (!canonicalBytesMatchPublished(request.transaction))
				{
					return identityCollisionResult(request.transaction);
				}
				return m_publisher->applyFullSceneSnapshot(request.transaction);
			}
			if (const auto rejection =
					m_publisher->preflightFullSceneSnapshot(request.transaction))
			{
				return *rejection;
			}
			const editor::SceneChangeValidation canonical =
				editor::SceneChangeCanonicalizer::validateCanonical(
					request.transaction.changes,
					request.transaction.canonicalBytes);
			if (!canonical.valid())
			{
				return m_publisher->applyFullSceneSnapshot(request.transaction);
			}
			const editor::RendererTargetFence& targetFence =
				request.transaction.targetMapping.fence();
			if (!uploadPlanHeaderMatchesFence(request.candidatePlan.header,
			                                  targetFence))
			{
				return reject(request.transaction,
					editor::SceneApplyError::MappingMismatch,
					"full snapshot upload plan envelope differs from target mapping",
					editor::FullRebuildReason::MappingMismatch);
			}
			const SceneUploadPlanValidationResult planValidation =
				SceneUploadPlanner::validate(makeSceneAssetView(request.candidateAsset),
				                             request.candidatePlan);
			if (!planValidation.valid)
			{
				return reject(request.transaction,
					editor::SceneApplyError::InvalidPayload,
					planValidation.error,
					request.transaction.changes.fullSnapshot
						? std::optional{request.transaction.changes.fullSnapshot->reason}
						: std::optional<editor::FullRebuildReason>{});
			}
			try
			{
				const rhi::Device* validationDevice =
					m_owner.m_renderer.sceneTransactionDeviceInitialized()
						? &m_owner.m_renderer.getRHIDevice()
						: nullptr;
				const TransactionTexturePlanValidation textureValidation =
					validateTransactionTextureUploadPlans(
						request.candidateAsset, request.candidatePlan, validationDevice);
				if (!textureValidation.valid())
				{
					return reject(request.transaction,
						editor::SceneApplyError::InvalidPayload,
						transactionTexturePlanErrorMessage(textureValidation),
						request.transaction.changes.fullSnapshot
							? std::optional{request.transaction.changes.fullSnapshot->reason}
							: std::optional<editor::FullRebuildReason>{});
				}
			}
			catch (const std::bad_alloc&)
			{
				return reject(request.transaction,
					editor::SceneApplyError::AllocationFailure,
					"transaction texture upload validation allocation failed",
					request.transaction.changes.fullSnapshot
						? std::optional{request.transaction.changes.fullSnapshot->reason}
						: std::optional<editor::FullRebuildReason>{});
			}
			editor::ApplySceneChangeRequest transaction = request.transaction;
			if (m_owner.m_renderer.sceneTransactionDeviceInitialized() &&
				(transaction.stagePlan.uploads.geometryUploadCalls != 0u ||
				 transaction.stagePlan.uploads.geometryBytesUploaded != 0u ||
				 transaction.stagePlan.uploads.geometryRangesUploaded != 0u ||
				 transaction.stagePlan.uploads.textureUploadCalls != 0u ||
				 transaction.stagePlan.uploads.textureBytesUploaded != 0u ||
				 transaction.stagePlan.uploads.textureSubresourcesUploaded != 0u ||
				 transaction.stagePlan.uploads.otherUploadCalls != 0u ||
				 transaction.stagePlan.uploads.otherBytesUploaded != 0u ||
				 transaction.stagePlan.uploads.otherRangesUploaded != 0u))
			{
				return reject(request.transaction,
					editor::SceneApplyError::InvalidPayload,
					"full snapshot upload counters are renderer-owned",
					request.transaction.changes.fullSnapshot
						? std::optional{request.transaction.changes.fullSnapshot->reason}
						: std::optional<editor::FullRebuildReason>{});
			}
			if (m_owner.m_renderer.sceneTransactionDeviceInitialized() &&
				std::any_of(transaction.stagePlan.submissions.begin(),
				            transaction.stagePlan.submissions.end(),
				            [](const editor::SceneQueueSubmissionPlan& submission)
				            {
					            return submission.queueClass != rhi::QueueClass::graphics;
				            }))
			{
				return reject(request.transaction,
					editor::SceneApplyError::InvalidPayload,
					"private scene uploads require graphics queue submissions",
					request.transaction.changes.fullSnapshot
						? std::optional{request.transaction.changes.fullSnapshot->reason}
						: std::optional<editor::FullRebuildReason>{});
			}
			try
			{
				m_pendingConcreteAuthority = std::move(concreteAuthority);
				m_pendingOwnerCapability = request.ownerCapability;
				m_pendingFullAsset = request.candidateAsset;
				m_pendingFullPlan = request.candidatePlan;
				if (m_owner.m_renderer.sceneTransactionDeviceInitialized())
				{
					const bool resourceBearing =
						!request.candidatePlan.meshes.empty() ||
						!request.candidatePlan.textures.empty() ||
						!request.candidatePlan.materials.empty() ||
						!request.candidatePlan.instances.instances.empty();
					if (resourceBearing && transaction.stagePlan.submissions.empty())
					{
						transaction.stagePlan.submissions.push_back(
							editor::SceneQueueSubmissionPlan{
								.queueClass = rhi::QueueClass::graphics,
								.diagnosticId = ++m_nextSubmissionDiagnosticId,
							});
					}
					if (resourceBearing)
					{
						transaction.stagePlan.retireResourceDiagnosticIds.clear();
						for (const editor::SceneJournalResource& activeResource :
						     m_publisher->activeGeneration()->resources())
						{
							transaction.stagePlan.retireResourceDiagnosticIds.push_back(
								activeResource.diagnosticId);
						}
						if (!request.candidatePlan.meshes.empty())
						{
							transaction.stagePlan.uploads.geometryUploadCalls = 1u;
							for (const MeshUploadPlan& mesh : request.candidatePlan.meshes)
							{
								transaction.stagePlan.uploads.geometryBytesUploaded +=
									mesh.vertexByteSize + mesh.indexByteSize;
								transaction.stagePlan.uploads.geometryRangesUploaded += 2u;
							}
						}
						if (!request.candidatePlan.textures.empty())
						{
							transaction.stagePlan.uploads.textureUploadCalls = 1u;
							for (const TextureUploadPlan& texture : request.candidatePlan.textures)
							{
								transaction.stagePlan.uploads.textureBytesUploaded +=
									texture.payloadByteSize;
								transaction.stagePlan.uploads.textureSubresourcesUploaded +=
									std::max(texture.mipLevels, 1u);
							}
						}
					}
				}
			}
			catch (const std::bad_alloc&)
			{
				clearCandidate();
				return reject(request.transaction,
					editor::SceneApplyError::AllocationFailure,
					"full snapshot immutable candidate copy failed",
					request.transaction.changes.fullSnapshot
						? std::optional{request.transaction.changes.fullSnapshot->reason}
						: std::optional<editor::FullRebuildReason>{});
			}
			m_pendingSubmissionCount = static_cast<uint32_t>(
				transaction.stagePlan.submissions.size());
			m_pendingFullSnapshot = true;
			m_candidatePrepared = false;
			editor::SceneApplyResult result =
				m_publisher->applyFullSceneSnapshot(transaction);
			if (result.disposition == editor::SceneApplyDisposition::AcceptedFullSnapshot)
			{
				commitCandidate(transaction.changes,
				                transaction.targetMapping);
			}
			clearCandidate();
			if (result.disposition == editor::SceneApplyDisposition::AcceptedFullSnapshot)
			{
				(void)drainRetirements();
				result.countersAfter = m_counters->snapshot();
				result.counterDelta = editor::sceneDeltaCounterDelta(
					result.countersBefore, result.countersAfter);
			}
			return result;
		}

		RendererSceneStateSnapshot state() const noexcept
		{
			const std::lock_guard lock(m_mutex);
			RendererSceneStateSnapshot result;
			if (m_publisher == nullptr)
			{
				return result;
			}
			const std::shared_ptr<const editor::RendererSceneGeneration> active =
				m_publisher->activeGeneration();
			result.initialized = true;
			result.fence = active->fence();
			result.activeGenerationDigest = active->activeGenerationDigest();
			result.generation = active->generation();
			result.descriptorGeneration = active->descriptorGeneration();
			result.mappingEntryCount = active->mapping().entries().size();
			const SceneAsset& activeAsset = m_activeConcrete != nullptr
				? m_activeConcrete->asset
				: m_activeAsset;
			result.meshCount = activeAsset.meshes.size();
			result.textureCount = activeAsset.textures.size();
			result.materialCount = activeAsset.materials.size();
			result.nodeCount = activeAsset.nodes.size();
			if (m_activeConcrete != nullptr &&
				m_activeConcrete->occurrenceSnapshot != nullptr)
			{
				result.occurrenceGeneration =
					m_activeConcrete->occurrenceSnapshot->generation();
				result.occurrenceCount =
					m_activeConcrete->occurrenceSnapshot->records().size();
			}
			return result;
		}

		editor::SceneDeltaCounterSnapshot counters() const noexcept
		{
			const std::lock_guard lock(m_mutex);
			return m_counters != nullptr
				? m_counters->snapshot()
				: editor::SceneDeltaCounterSnapshot{};
		}

		SceneTransactionConcreteStateSnapshot concreteState() const
		{
			const std::lock_guard lock(m_mutex);
			SceneTransactionConcreteStateSnapshot result;
			if (m_activeConcrete == nullptr)
			{
				return result;
			}
			result.initialized = true;
			result.resourceBearing = m_activeConcrete->resources != nullptr;
			result.generation = m_activeConcrete->generation;
			result.descriptorGeneration = m_activeConcrete->descriptorGeneration;
			result.fence = m_activeConcrete->mapping.fence();
			result.mapping = m_activeConcrete->mapping;
			result.pendingRetiredGenerationCount = m_retirements.size() +
				static_cast<uint64_t>(std::count_if(
					m_retirementReservations.begin(),
					m_retirementReservations.end(),
					[](const auto& entry) { return entry.second.committed; }));
			result.immediatelyDestroyedResourceCount = m_immediatelyDestroyedResourceCount;
			result.eventuallyDestroyedResourceCount = m_eventuallyDestroyedResourceCount;
			result.queueSubmissionCount = m_queueSubmissionCount;
			result.lastSubmissionToken = m_lastSubmissionToken;
			if (m_activeConcrete->resources != nullptr)
			{
				result.resourceCount = m_activeConcrete->resources->owned.size();
			}
			for (const auto& entry : m_activeConcrete->mapping.entries())
			{
				switch (entry.rendererHandle.kind)
				{
				case editor::RendererObjectKind::Geometry:
					result.meshHandles.push_back(entry.rendererHandle);
					break;
				case editor::RendererObjectKind::Texture:
					result.textureHandles.push_back(entry.rendererHandle);
					break;
				case editor::RendererObjectKind::Material:
					result.materialHandles.push_back(entry.rendererHandle);
					break;
				default:
					break;
				}
			}
			for (const ConcreteLiveHandleRecord& record :
			     m_activeConcrete->liveHandles)
			{
				switch (record.handle.kind)
				{
				case editor::RendererObjectKind::SceneObject:
					result.sceneObjectHandles.push_back(record.handle);
					break;
				case editor::RendererObjectKind::Camera:
					result.cameraHandles.push_back(record.handle);
					break;
				case editor::RendererObjectKind::Light:
					result.lightHandles.push_back(record.handle);
					break;
				default:
					break;
				}
			}
			const SceneAsset& asset = m_activeConcrete->asset;
			if (!asset.nodes.empty())
			{
				result.firstNodeWorldTransform = asset.nodes.front().worldTransform;
				result.firstNodeVisibility = asset.nodes.front().effectiveVisible;
			}
			if (!asset.materials.empty()) result.firstMaterial = asset.materials.front();
			if (!asset.primitives.empty())
				result.firstPrimitiveMaterialIndex = asset.primitives.front().materialIndex;
			if (!asset.cameras.empty()) result.firstCamera = asset.cameras.front();
			if (!asset.lights.empty()) result.firstLight = asset.lights.front();
			if (m_activeConcrete->rendererState != nullptr)
			{
				const auto& rendererState = *m_activeConcrete->rendererState;
				result.rendererObjectCount = static_cast<uint32_t>(
					m_activeConcrete->objects.size());
				result.rendererDrawCount = static_cast<uint32_t>(
					rendererState.upload.drawRecords.size());
				result.deferredRegistryUpdateCount = static_cast<uint32_t>(
					rendererState.registryUpdates.size());
				if (!m_activeConcrete->objects.empty())
				{
					const ConcreteObjectRecord& object =
						m_activeConcrete->objects.front();
					result.firstRendererWorldTransform = object.registration.transform;
					result.firstRendererVisibility = object.registration.visible;
					result.firstRendererMaterialIndex =
						object.registration.materialIndex;
				}
				if (!m_activeConcrete->plan.instances.instances.empty())
				{
					result.firstPlanInstanceMaterialIndex =
						m_activeConcrete->plan.instances.instances.front().materialIndex;
				}
				if (!m_activeConcrete->plan.drawCommands.empty())
				{
					result.firstPlanDrawMaterialIndex =
						m_activeConcrete->plan.drawCommands.front().materialIndex;
				}
				result.rendererStateMatchesGeneration =
					rendererState.generation == m_activeConcrete->generation &&
					rendererState.descriptorGeneration ==
						m_activeConcrete->descriptorGeneration;
			}
			return result;
		}

		void setFailurePoint(
			SceneTransactionFailurePoint point,
			uint32_t submissionIndex) noexcept
		{
			const std::lock_guard lock(m_mutex);
			m_failurePoint = point;
			m_failureSubmissionIndex = submissionIndex;
		}

		uint64_t collectGarbage() noexcept
		{
			const std::lock_guard lock(m_mutex);
			if (m_publisher != nullptr && m_publisher->hasPendingOrphanRetirement())
			{
				(void)m_publisher->retryPendingOrphanRetirement();
			}
			return drainRetirements();
		}

		[[nodiscard]] uint64_t visibleGeneration() const noexcept
		{
			return m_owner.m_renderer.m_sceneTransactionPublishedGeneration.load(
				std::memory_order_acquire);
		}

	private:
		struct ConcreteObjectRecord
		{
			editor::StableSceneId sourceId{};
			editor::StableSceneId primitiveSourceId{};
			editor::RendererObjectHandle handle{};
			uint32_t drawRecordIndex{UINT32_MAX};
			GPUSceneRegistrationDesc registration{};
		};

		struct ConcreteLiveHandleRecord
		{
			editor::StableSceneId sourceId{};
			editor::RendererProjectionCoordinate projection{};
			editor::RendererObjectHandle handle{};

			bool operator==(const ConcreteLiveHandleRecord&) const = default;
		};

		struct ConcreteAuthorityBuild
		{
			std::vector<ConcreteLiveHandleRecord> records;
			std::array<uint32_t, 8u> nextHandleIndices{};
			std::string error;

			[[nodiscard]] bool valid() const noexcept { return error.empty(); }
		};

		struct BufferCopy
		{
			rhi::BufferHandle source{};
			uint64_t sourceOffset{0};
			rhi::BufferHandle destination{};
			uint64_t destinationOffset{0};
			uint64_t size{0};
		};

		struct TextureCopy
		{
			rhi::BufferTextureCopyDesc region{};
		};

		struct OwnedResource
		{
			editor::SceneJournalResource journal{};
			bool registryOwned{false};
			bool destroyed{false};
		};

		struct ResourceSet
		{
			rhi::Device* device{nullptr};
			std::shared_ptr<RenderDevice::SceneTransactionResources> deviceRecords;
			std::unique_ptr<GPUSceneRegistry> registry;
			std::vector<OwnedResource> owned;
			std::vector<BufferCopy> bufferCopies;
			std::vector<TextureCopy> textureCopies;
			std::vector<rhi::BufferBarrier> bufferBeginBarriers;
			std::vector<rhi::BufferBarrier> bufferEndBarriers;
			std::vector<rhi::TextureBarrier> textureBeginBarriers;
			std::vector<rhi::TextureBarrier> textureEndBarriers;
			std::unique_ptr<rhi::CommandAllocator> commandAllocator;
			std::vector<std::unique_ptr<rhi::CommandBuffer>> commandBuffers;
			// Indexed by SceneQueueSubmissionPlan ordinal. This survives a
			// successful submit whose reported token is invalid/non-monotonic, so
			// rollback can recover the queue's real last-submitted dependency.
			std::vector<rhi::Queue*> submissionQueues;
			std::vector<std::pair<rhi::QueueIdentity, rhi::Queue*>> submittedQueues;
			std::vector<rhi::SubmissionToken> lastUseTokens;
			bool descriptorsStaged{false};
			bool recorded{false};
			bool destroyed{false};
		};

		struct ConcreteGeneration
		{
			SceneAsset asset;
			SceneUploadPlan plan;
			editor::RendererSceneMappingSnapshot mapping;
			std::shared_ptr<RenderDevice::SceneTransactionResources> deviceRecords;
			std::vector<ConcreteObjectRecord> objects;
			std::vector<ConcreteLiveHandleRecord> liveHandles;
			std::array<uint32_t, 8u> nextConcreteHandleIndices{};
			std::shared_ptr<ResourceSet> resources;
			std::shared_ptr<GPUDrivenRenderer::SceneTransactionRendererState>
				rendererState;
			std::vector<rhi::SubmissionToken> submissionTokens;
			editor::SceneRenderOccurrenceSnapshot occurrenceSnapshot;
			uint64_t generation{0};
			uint64_t descriptorGeneration{0};
		};

		struct RetirementRecord
		{
			std::shared_ptr<ResourceSet> resources;
			std::vector<rhi::SubmissionToken> dependencies;
			bool committed{false};
		};

		[[nodiscard]] bool consumeFailure(
			SceneTransactionFailurePoint point,
			uint32_t submissionIndex = 0u) noexcept
		{
			if (m_failurePoint != point ||
				(point == SceneTransactionFailurePoint::queueSubmission &&
				 m_failureSubmissionIndex != submissionIndex))
			{
				return false;
			}
			m_failurePoint = SceneTransactionFailurePoint::none;
			m_failureSubmissionIndex = 0u;
			return true;
		}

		[[nodiscard]] static rhi::ResourceHandle resourceHandle(
			rhi::BufferHandle handle) noexcept
		{
			return {rhi::ResourceKind::Buffer, handle.index, handle.generation};
		}

		[[nodiscard]] static rhi::ResourceHandle resourceHandle(
			rhi::TextureHandle handle) noexcept
		{
			return {rhi::ResourceKind::Texture, handle.index, handle.generation};
		}

		[[nodiscard]] static rhi::ResourceHandle resourceHandle(
			rhi::TextureViewHandle handle) noexcept
		{
			return {rhi::ResourceKind::TextureView, handle.index, handle.generation};
		}

		[[nodiscard]] static rhi::ResourceHandle resourceHandle(
			rhi::SamplerHandle handle) noexcept
		{
			return {rhi::ResourceKind::Sampler, handle.index, handle.generation};
		}

		[[nodiscard]] static rhi::ResourceHandle resourceHandle(
			rhi::ArgumentLayoutHandle handle) noexcept
		{
			return {rhi::ResourceKind::ArgumentLayout, handle.index, handle.generation};
		}

		[[nodiscard]] static rhi::ResourceHandle resourceHandle(
			rhi::ArgumentTableHandle handle) noexcept
		{
			return {rhi::ResourceKind::ArgumentTable, handle.index, handle.generation};
		}

		void appendOwnedResource(
			ResourceSet& resources,
			rhi::ResourceHandle handle,
			bool registryOwned = false)
		{
			if (!handle.isValid())
			{
				throw std::runtime_error(
					"private scene RHI allocation returned an invalid handle");
			}
			resources.owned.push_back(OwnedResource{
				.journal = {
					.diagnosticId = {++m_nextResourceDiagnosticId},
					.handle = handle,
				},
				.registryOwned = registryOwned,
			});
		}

		[[nodiscard]] static editor::RendererObjectHandle rendererHandleFor(
			const editor::RendererSceneMappingSnapshot& mapping,
			editor::StableSceneId id,
			editor::RendererObjectKind kind) noexcept
		{
			const editor::RendererSceneMappingEntry* entry = mapping.find(id);
			return entry != nullptr && entry->rendererHandle.kind == kind
				? entry->rendererHandle
				: editor::RendererObjectHandle{};
		}

		[[nodiscard]] static bool concreteLiveHandleKind(
			editor::EditorObjectKind sourceKind,
			editor::RendererObjectKind& rendererKind) noexcept
		{
			switch (sourceKind)
			{
			case editor::EditorObjectKind::scene:
			case editor::EditorObjectKind::node:
			case editor::EditorObjectKind::primitive:
				rendererKind = editor::RendererObjectKind::SceneObject;
				return true;
			case editor::EditorObjectKind::camera:
				rendererKind = editor::RendererObjectKind::Camera;
				return true;
			case editor::EditorObjectKind::light:
				rendererKind = editor::RendererObjectKind::Light;
				return true;
			default:
				return false;
			}
		}

		[[nodiscard]] static bool concreteLiveRendererKind(
			editor::RendererObjectKind kind) noexcept
		{
			return kind == editor::RendererObjectKind::SceneObject ||
			       kind == editor::RendererObjectKind::Camera ||
			       kind == editor::RendererObjectKind::Light;
		}

		[[nodiscard]] ConcreteAuthorityBuild buildConcreteAuthority(
			const SceneAsset& asset,
			const editor::RendererSceneMappingSnapshot& mapping,
			std::span<const ConcreteLiveHandleRecord> activeRecords,
			std::array<uint32_t, 8u> nextHandleIndices) const
		{
			ConcreteAuthorityBuild result;
			result.nextHandleIndices = nextHandleIndices;
			const editor::RendererSceneMappingValidation validation = mapping.validate();
			if (!validation.valid())
			{
				result.error = "renderer mapping provenance is invalid: " + validation.message;
				return result;
			}
			const editor::SceneRuntimeMapping* authority =
				mapping.projectionAuthority();
			if (authority == nullptr)
			{
				result.error = "renderer mapping has no trusted projection authority";
				return result;
			}

			result.records.reserve(authority->entries().size());
			for (const editor::SceneRuntimeMappingEntry& source : authority->entries())
			{
				editor::RendererObjectKind expectedKind{};
				if (!concreteLiveHandleKind(source.documentId.kind, expectedKind))
				{
					continue;
				}
				const editor::StableSceneId stable = editor::stableSceneId(source.documentId);
				const uint64_t expectedIdentity =
					editor::SceneRuntimeMapping::deriveProjectionIdentity(source.documentId);
				if (!stable.valid() || expectedIdentity == 0u ||
					expectedIdentity == editor::SceneRuntimeMapping::kInvalidProjectionIdentity ||
					(source.sceneAssetIndex != editor::SceneRuntimeMapping::kInvalidIndex &&
					 (source.projectionIdentity != expectedIdentity ||
					  source.runtimeIndex != expectedIdentity)))
				{
					result.error = "trusted concrete projection identity is not source-derived";
					return result;
				}
				const editor::RendererSceneMappingEntry* candidate = mapping.find(stable);
				if (candidate == nullptr)
				{
					result.error = "concrete projection source has no renderer mapping record";
					return result;
				}
				const uint32_t expectedAssetIndex =
					source.sceneAssetIndex != editor::SceneRuntimeMapping::kInvalidIndex
						? source.sceneAssetIndex
						: stable.slot;
				const editor::RendererProjectionCoordinate expectedProjection{
					.kind = stable.kind,
					.sceneAssetIndex = expectedAssetIndex,
					.runtimeIndex = expectedIdentity,
					.identityDigest = concreteProjectionIdentityDigest(
						stable, expectedIdentity),
				};
				if (candidate->stableId != stable ||
					candidate->projection != expectedProjection ||
					candidate->rendererHandle.kind != expectedKind)
				{
					result.error =
						"concrete handle kind, source, or projection association is stale";
					return result;
				}

				editor::RendererObjectHandle expectedHandle{};
				const auto active = std::find_if(
					activeRecords.begin(), activeRecords.end(),
					[stable](const ConcreteLiveHandleRecord& record)
					{
						return record.sourceId == stable;
					});
				if (active != activeRecords.end())
				{
					if (active->handle.kind != expectedKind ||
						active->handle.rendererGeneration !=
							mapping.fence().renderer.generation ||
						active->handle.deviceGeneration !=
							mapping.fence().device.generation)
					{
						result.error =
							"active concrete handle fence differs from target provenance";
						return result;
					}
					expectedHandle = active->handle;
				}
				else
				{
					const size_t kindIndex = static_cast<size_t>(expectedKind);
					if (kindIndex >= result.nextHandleIndices.size() ||
						result.nextHandleIndices[kindIndex] == 0u ||
						result.nextHandleIndices[kindIndex] ==
							std::numeric_limits<uint32_t>::max())
					{
						result.error = "renderer concrete handle namespace is exhausted";
						return result;
					}
					expectedHandle = {
						.kind = expectedKind,
						.index = result.nextHandleIndices[kindIndex]++,
						.generation =
							m_owner.m_sceneTransactionConcreteObjectGeneration,
						.rendererGeneration = mapping.fence().renderer.generation,
						.deviceGeneration = mapping.fence().device.generation,
					};
				}
				if (candidate->rendererHandle != expectedHandle)
				{
					result.error =
						"concrete handle index or generation differs from renderer authority";
					return result;
				}
				result.records.push_back({stable, expectedProjection, expectedHandle});
			}

			size_t concreteCandidateCount = 0u;
			for (const editor::RendererSceneMappingEntry& entry : mapping.entries())
			{
				editor::RendererObjectKind expectedKind{};
				const bool concreteSource =
					concreteLiveHandleKind(entry.stableId.kind, expectedKind);
				if (concreteSource || concreteLiveRendererKind(entry.rendererHandle.kind))
				{
					++concreteCandidateCount;
					if (!concreteSource || entry.rendererHandle.kind != expectedKind)
					{
						result.error = "renderer mapping contains a forged concrete record";
						return result;
					}
				}
			}
			if (concreteCandidateCount != result.records.size())
			{
				result.error = "renderer concrete mapping is incomplete or ambiguous";
				return result;
			}

			const auto requireEveryAssetCoordinate =
				[&](editor::EditorObjectKind kind, size_t count) -> bool
				{
					for (size_t index = 0u; index < count; ++index)
					{
						if (index > std::numeric_limits<uint32_t>::max())
						{
							result.error = "concrete SceneAsset coordinate exceeds renderer limits";
							return false;
						}
						const std::optional<editor::EditorObjectId> owner =
							authority->documentIdAt(kind, static_cast<uint32_t>(index));
						if (!owner || owner->kind != kind)
						{
							result.error =
								"concrete SceneAsset coordinate has no unique trusted source";
							return false;
						}
						const uint64_t identity =
							editor::SceneRuntimeMapping::deriveProjectionIdentity(*owner);
						const editor::RendererSceneMappingEntry* rendererEntry =
							mapping.find(editor::stableSceneId(*owner));
						if (rendererEntry == nullptr || rendererEntry->stableId.kind != kind)
						{
							result.error =
								"trusted concrete source has no unique renderer record";
							return false;
						}
						if (kind == editor::EditorObjectKind::node &&
							asset.nodes[index].runtimeIdentity != identity)
						{
							result.error = "node asset identity differs from its trusted source";
							return false;
						}
						if (kind == editor::EditorObjectKind::primitive &&
							asset.primitives[index].runtimeIdentity != identity)
						{
							result.error =
								"primitive asset identity differs from its trusted source";
							return false;
						}
						if (kind == editor::EditorObjectKind::camera &&
							(asset.cameras[index].sourceCameraIndex ==
								std::numeric_limits<uint32_t>::max() ||
							 asset.cameras[index].runtimeIdentity != identity))
						{
							result.error =
								"camera asset identity differs from its trusted source";
							return false;
						}
						if (kind == editor::EditorObjectKind::light &&
							(asset.lights[index].sourceLightIndex ==
								std::numeric_limits<uint32_t>::max() ||
							 asset.lights[index].runtimeIdentity != identity))
						{
							result.error =
								"light asset identity differs from its trusted source";
							return false;
						}
					}
					return true;
				};
			if (!requireEveryAssetCoordinate(
					editor::EditorObjectKind::node, asset.nodes.size()) ||
				!requireEveryAssetCoordinate(
					editor::EditorObjectKind::primitive, asset.primitives.size()) ||
				!requireEveryAssetCoordinate(
					editor::EditorObjectKind::camera, asset.cameras.size()) ||
				!requireEveryAssetCoordinate(
					editor::EditorObjectKind::light, asset.lights.size()))
			{
				return result;
			}
			if (mapping.fence().activeScene &&
				std::none_of(result.records.begin(), result.records.end(),
					[&](const ConcreteLiveHandleRecord& record)
					{
						return record.sourceId == *mapping.fence().activeScene &&
							record.handle.kind == editor::RendererObjectKind::SceneObject;
					}))
			{
				result.error = "active scene has no renderer-owned concrete handle";
			}
			return result;
		}

		[[nodiscard]] static uint32_t firstPrivateHandleIndex(
			const editor::RendererSceneMappingSnapshot& mapping,
			editor::RendererObjectKind kind)
		{
			uint32_t maximum = 0u;
			for (const editor::RendererSceneMappingEntry& entry : mapping.entries())
			{
				if (entry.rendererHandle.kind == kind)
				{
					maximum = std::max(maximum, entry.rendererHandle.index);
				}
			}
			if (maximum == std::numeric_limits<uint32_t>::max())
			{
				throw std::runtime_error("private renderer handle namespace is exhausted");
			}
			return maximum + 1u;
		}

		[[nodiscard]] static uint32_t privateHandleGeneration(
			const editor::RendererSceneMappingSnapshot& mapping,
			editor::RendererObjectKind kind) noexcept
		{
			uint32_t generation = 1u;
			for (const editor::RendererSceneMappingEntry& entry : mapping.entries())
			{
				if (entry.rendererHandle.kind == kind)
				{
					generation = std::max(generation,
					                      entry.rendererHandle.generation);
				}
			}
			return generation;
		}

		[[nodiscard]] static editor::RendererObjectHandle allocatePrivateHandle(
			const editor::RendererSceneMappingSnapshot& mapping,
			editor::RendererObjectKind kind,
			uint32_t generation,
			uint32_t& nextIndex)
		{
			if (nextIndex == 0u ||
				nextIndex == std::numeric_limits<uint32_t>::max())
			{
				throw std::runtime_error("private renderer handle namespace is exhausted");
			}
			const editor::RendererTargetFence& fence = mapping.fence();
			return editor::RendererObjectHandle{
				.kind = kind,
				.index = nextIndex++,
				.generation = generation,
				.rendererGeneration = fence.renderer.generation,
				.deviceGeneration = fence.device.generation,
			};
		}

		[[nodiscard]] static const editor::RendererSceneMappingEntry*
		mappingEntryForProjection(
			const editor::RendererSceneMappingSnapshot& mapping,
			editor::RendererObjectKind rendererKind,
			editor::EditorObjectKind projectionKind,
			uint32_t sceneAssetIndex) noexcept
		{
			for (const editor::RendererSceneMappingEntry& entry : mapping.entries())
			{
				if (entry.rendererHandle.kind == rendererKind &&
					entry.projection.kind == projectionKind &&
					entry.projection.sceneAssetIndex == sceneAssetIndex)
				{
					return &entry;
				}
			}
			return nullptr;
		}

		[[nodiscard]] static const editor::RendererSceneMappingEntry*
		mappingEntryForTextureCoordinate(
			const editor::RendererSceneMappingSnapshot& mapping,
			editor::SceneTextureSemantic semantic,
			uint32_t sceneAssetIndex) noexcept
		{
			if (const editor::RendererSceneMappingEntry* imageEntry =
					mappingEntryForProjection(
						mapping, editor::RendererObjectKind::Texture,
						editor::EditorObjectKind::image, sceneAssetIndex))
			{
				return imageEntry;
			}
			for (const editor::RendererSceneMappingEntry& entry : mapping.entries())
			{
				if (entry.rendererHandle.kind == editor::RendererObjectKind::Texture &&
					entry.projection.kind == editor::EditorObjectKind::texture &&
					entry.projection.sceneAssetIndexFor(semantic) == sceneAssetIndex)
				{
					return &entry;
				}
			}
			return nullptr;
		}

		[[nodiscard]] std::shared_ptr<ConcreteGeneration> buildConcreteGeneration(
			SceneAsset asset,
			SceneUploadPlan plan,
			const editor::RendererSceneMappingSnapshot& mapping,
			std::vector<ConcreteLiveHandleRecord> liveHandles,
			std::array<uint32_t, 8u> nextHandleIndices) const;
		void applyCpuChanges(
			ConcreteGeneration& generation,
			const editor::SceneChangeSet& changes) const;
		void normalizeOccurrenceIdentities(ConcreteGeneration& generation) const;
		void sealOccurrenceSnapshot(ConcreteGeneration& generation) const;
		void rebuildRendererState(ConcreteGeneration& generation) const;
		[[nodiscard]] rhi::RHIResult prepareRendererStateForPublication() noexcept;
		[[nodiscard]] rhi::RHIResult allocateCandidateResources(
			std::vector<editor::SceneJournalResource>& createdResources) noexcept;
		[[nodiscard]] rhi::RHIResult destroyResourceSet(
			const std::shared_ptr<ResourceSet>& resources) noexcept;
		[[nodiscard]] std::shared_ptr<ResourceSet> resourceSetFor(
			std::span<const editor::SceneJournalResource> resources) const noexcept;
		[[nodiscard]] bool retirementComplete(
			const RetirementRecord& retirement) const noexcept;
		uint64_t drainRetirements() noexcept;

		bool matchesPublishedCanonicalIdentity(
			const editor::ApplySceneChangeRequest& request) const noexcept
		{
			return m_publisher->activeGeneration()->canonicalIdentity() ==
			       request.canonicalIdentity;
		}

		bool canonicalBytesMatchPublished(
			const editor::ApplySceneChangeRequest& request) const noexcept
		{
			const auto active = m_publisher->activeGeneration();
			return std::equal(active->canonicalBytes().begin(),
			                  active->canonicalBytes().end(),
			                  request.canonicalBytes.begin(),
			                  request.canonicalBytes.end());
		}

		editor::SceneApplyResult identityCollisionResult(
			const editor::ApplySceneChangeRequest& request) const noexcept
		{
			editor::SceneApplyResult result;
			result.disposition = editor::SceneApplyDisposition::Rejected;
			result.error = editor::SceneApplyError::InvalidState;
			result.message = "canonical identity was reused with different bytes";
			result.rhiResult = rhi::RHIResult::ok();
			result.canonicalIdentity = request.canonicalIdentity;
			result.canonicalDigest = request.changes.header.canonicalChangeSetDigest;
			result.oldFence = m_publisher->activeGeneration()->fence();
			result.countersBefore = m_counters->snapshot();
			result.countersAfter = result.countersBefore;
			return result;
		}

		[[nodiscard]] static bool validateProjectionOwner(
			const editor::SceneProjectionOwnerCapability& capability,
			const SceneAsset& asset,
			const editor::RendererSceneMappingSnapshot& mapping,
			std::string& error) noexcept
		{
			const editor::SceneRuntimeMapping* authority =
				mapping.projectionAuthority();
			if (authority == nullptr)
			{
				error = "renderer mapping has no projection-owner authority";
				return false;
			}
			if (!capability.validate(asset, *authority, &error))
			{
				if (error.empty())
					error = "renderer projection-owner capability rejected the request";
				return false;
			}
			error.clear();
			return true;
		}

		static bool uploadPlanHeaderMatchesFence(
			const SceneUploadPlanHeader& header,
			const editor::RendererTargetFence& fence) noexcept
		{
			return header.valid() &&
				header.authority == fence.authority &&
				header.documentRevision == fence.appliedDocumentRevision &&
				header.activeScene == fence.activeScene &&
				header.sceneActivationEpoch == fence.sceneActivationEpoch &&
				header.rootExternalStateSerial == fence.rootExternalStateSerial &&
				header.projectionDigest == fence.projectionDigest &&
				header.mappingEpoch == fence.mappingEpoch;
		}

		static bool containsStructuralIncrementalWork(
			const editor::SceneChangeSet& changes) noexcept
		{
			return changes.header.domain != editor::SceneChangeDomain::FullSnapshot &&
				std::any_of(changes.canonicalChanges.begin(),
				            changes.canonicalChanges.end(),
				            [](const editor::SceneFieldChange& change)
				            {
					            return change.changeClass == editor::SceneChangeClass::Hierarchy ||
					                   change.changeClass == editor::SceneChangeClass::Topology ||
					                   change.changeClass == editor::SceneChangeClass::FullRebuild;
				            });
		}

		static glm::mat4 transformMatrix(
			const editor::SceneNodeTransformValue& transform) noexcept
		{
			if (const auto* matrix =
					std::get_if<editor::SceneMatrixValue>(&transform.value))
			{
				glm::mat4 result(1.0f);
				for (size_t column = 0; column < 4u; ++column)
				{
					for (size_t row = 0; row < 4u; ++row)
					{
						result[column][row] = static_cast<float>(
							matrix->columnMajor[column * 4u + row]);
					}
				}
				return result;
			}
			const auto& trs = std::get<editor::SceneTrsValue>(transform.value);
			const glm::vec3 translation(
				static_cast<float>(trs.translation[0]),
				static_cast<float>(trs.translation[1]),
				static_cast<float>(trs.translation[2]));
			const glm::quat rotation(
				static_cast<float>(trs.rotation[3]),
				static_cast<float>(trs.rotation[0]),
				static_cast<float>(trs.rotation[1]),
				static_cast<float>(trs.rotation[2]));
			const glm::vec3 scale(
				static_cast<float>(trs.scale[0]),
				static_cast<float>(trs.scale[1]),
				static_cast<float>(trs.scale[2]));
			return glm::translate(glm::mat4(1.0f), translation) *
			       glm::mat4_cast(rotation) * glm::scale(glm::mat4(1.0f), scale);
		}

		std::optional<std::string> validateLiveHandles(
			const editor::SceneChangeSet& changes,
			const editor::RendererSceneMappingSnapshot& mapping) const
		{
			if (m_activeConcrete == nullptr)
			{
				return "active concrete scene generation is missing";
			}
			const editor::SceneRuntimeMapping* activeAuthority =
				m_activeConcrete->mapping.projectionAuthority();
			const editor::SceneRuntimeMapping* targetAuthority =
				mapping.projectionAuthority();
			if (activeAuthority == nullptr || targetAuthority == nullptr ||
				activeAuthority->entries() != targetAuthority->entries() ||
				activeAuthority->aliases() != targetAuthority->aliases())
			{
				return "incremental projection provenance differs from the active authority";
			}
			try
			{
				const ConcreteAuthorityBuild authority = buildConcreteAuthority(
					m_activeConcrete->asset, mapping,
					m_activeConcrete->liveHandles,
					m_nextConcreteHandleIndices);
				if (!authority.valid())
				{
					return authority.error;
				}
				if (authority.records != m_activeConcrete->liveHandles ||
					authority.nextHandleIndices != m_nextConcreteHandleIndices)
				{
					return "incremental concrete authority differs from the active generation";
				}
			}
			catch (const std::bad_alloc&)
			{
				return "incremental concrete-authority validation allocation failed";
			}
			const auto staleMessage = [](editor::RendererObjectKind kind) noexcept
			{
				switch (kind)
				{
				case editor::RendererObjectKind::SceneObject:
					return "scene object handle generation is stale";
				case editor::RendererObjectKind::Camera:
					return "camera handle generation is stale";
				case editor::RendererObjectKind::Light:
					return "light handle generation is stale";
				default:
					return "concrete live handle association is stale";
				}
			};
			const auto findLiveRecord =
				[&](editor::StableSceneId sourceId)
			{
					return std::find_if(
						m_activeConcrete->liveHandles.begin(),
						m_activeConcrete->liveHandles.end(),
						[&](const ConcreteLiveHandleRecord& record)
						{
							return record.sourceId == sourceId;
						});
				};

			// Incremental edits cannot replace concrete identity. Compare the entire
			// generation-bearing scene-object/camera/light mapping in both directions,
			// including unchanged entries, before a candidate or backend call exists.
			size_t concreteEntryCount = 0u;
			for (const editor::RendererSceneMappingEntry& entry : mapping.entries())
			{
				editor::RendererObjectKind expectedKind{};
				const bool concreteSource = concreteLiveHandleKind(
					entry.stableId.kind, expectedKind);
				if (!concreteSource &&
					!concreteLiveRendererKind(entry.rendererHandle.kind))
				{
					continue;
				}
				++concreteEntryCount;
				const auto live = findLiveRecord(entry.stableId);
				if (!concreteSource || live == m_activeConcrete->liveHandles.end() ||
					entry.rendererHandle.kind != expectedKind ||
					live->handle != entry.rendererHandle ||
					live->projection != entry.projection)
				{
					return staleMessage(concreteSource
						? expectedKind : entry.rendererHandle.kind);
				}
			}
			if (concreteEntryCount != m_activeConcrete->liveHandles.size())
			{
				return "concrete live handle mapping is incomplete";
			}

			for (const editor::SceneFieldChange& change : changes.canonicalChanges)
			{
				const editor::RendererSceneMappingEntry* entry = mapping.find(change.target);
				if (entry == nullptr)
				{
					return "target stable ID has no renderer mapping entry";
				}
				const editor::RendererObjectHandle handle = entry->rendererHandle;
				const auto liveRecord = findLiveRecord(change.target);
				const bool sceneRootTransform =
					change.field == editor::SceneField::SceneRootTransform;
				if ((!sceneRootTransform &&
					 (change.changeClass == editor::SceneChangeClass::Transform ||
					  change.changeClass == editor::SceneChangeClass::Visibility)) ||
					(change.changeClass == editor::SceneChangeClass::MaterialBinding &&
					 handle.kind == editor::RendererObjectKind::SceneObject))
				{
					const bool concreteObject = std::any_of(
						m_activeConcrete->objects.begin(),
						m_activeConcrete->objects.end(),
						[&](const ConcreteObjectRecord& object)
						{
							return object.sourceId == change.target ||
							       object.primitiveSourceId == change.target;
						});
					const bool exactLiveHandle =
						liveRecord != m_activeConcrete->liveHandles.end() &&
						liveRecord->handle == handle &&
						liveRecord->handle.kind ==
							editor::RendererObjectKind::SceneObject;
					if (!exactLiveHandle || !concreteObject)
					{
						return "scene object handle generation is stale";
					}
				}
				if (sceneRootTransform &&
					(liveRecord == m_activeConcrete->liveHandles.end() ||
					 liveRecord->handle != handle ||
					 handle.kind != editor::RendererObjectKind::SceneObject ||
					 entry->projection.kind != editor::EditorObjectKind::scene))
				{
					return "scene-root transform has no live root handle";
				}
				if (change.changeClass == editor::SceneChangeClass::MaterialParameters ||
					(change.changeClass == editor::SceneChangeClass::MaterialBinding &&
					 handle.kind == editor::RendererObjectKind::Material))
				{
					const MaterialHandle materialHandle{handle.index, handle.generation};
					const bool live = m_activeConcrete->deviceRecords != nullptr &&
						std::any_of(
							m_activeConcrete->deviceRecords->materials.begin(),
							m_activeConcrete->deviceRecords->materials.end(),
							[&](const auto& material)
							{
								return material.handle == materialHandle;
							});
					if (handle.kind != editor::RendererObjectKind::Material || !live)
					{
						return "material handle generation is stale";
					}
				}
				if (change.changeClass == editor::SceneChangeClass::Camera &&
					(liveRecord == m_activeConcrete->liveHandles.end() ||
					 liveRecord->handle != handle ||
					 liveRecord->projection != entry->projection ||
					 handle.kind != editor::RendererObjectKind::Camera ||
					 entry->stableId.kind != editor::EditorObjectKind::camera ||
					 entry->projection.sceneAssetIndex >= m_activeConcrete->asset.cameras.size()))
				{
					return "camera handle generation is stale";
				}
				if (change.changeClass == editor::SceneChangeClass::Light &&
					(liveRecord == m_activeConcrete->liveHandles.end() ||
					 liveRecord->handle != handle ||
					 liveRecord->projection != entry->projection ||
					 handle.kind != editor::RendererObjectKind::Light ||
					 entry->stableId.kind != editor::EditorObjectKind::light ||
					 entry->projection.sceneAssetIndex >= m_activeConcrete->asset.lights.size()))
				{
					return "light handle generation is stale";
				}
			}
			return std::nullopt;
		}

		editor::SceneApplyResult uninitializedResult(
			const editor::ApplySceneChangeRequest& request) const noexcept
		{
			editor::SceneApplyResult result;
			result.disposition = editor::SceneApplyDisposition::Rejected;
			result.error = editor::SceneApplyError::InvalidState;
			result.message = "scene transaction publisher is not initialized";
			result.canonicalIdentity = request.canonicalIdentity;
			result.canonicalDigest = request.changes.header.canonicalChangeSetDigest;
			result.rhiResult = rhi::RHIResult::ok();
			return result;
		}

		editor::SceneApplyResult reject(
			const editor::ApplySceneChangeRequest& request,
			editor::SceneApplyError error,
			std::string message,
			std::optional<editor::FullRebuildReason> reason) noexcept
		{
			editor::SceneApplyResult result;
			const editor::SceneDeltaCounterSnapshot before = m_counters->snapshot();
			result.disposition = editor::SceneApplyDisposition::Rejected;
			result.error = error;
			result.message = std::move(message);
			result.rhiResult = rhi::RHIResult::ok();
			result.canonicalIdentity = request.canonicalIdentity;
			result.canonicalDigest = request.changes.header.canonicalChangeSetDigest;
			result.oldFence = m_publisher->activeGeneration()->fence();
			result.countersBefore = before;
			result.countersAfter = before;
			result.requestedFullSnapshotReason = reason;
			return result;
		}

		void clearCandidate() noexcept
		{
			m_candidatePrepared = false;
			m_pendingFullSnapshot = false;
			m_pendingSubmissionCount = 0u;
			m_candidateAsset = {};
			m_candidatePlan = {};
			m_pendingFullAsset = {};
			m_pendingFullPlan = {};
			m_pendingConcreteAuthority.reset();
			m_pendingOwnerCapability = {};
			m_candidateConcrete.reset();
		}

		void commitCandidate(
			const editor::SceneChangeSet&,
			const editor::RendererSceneMappingSnapshot&) noexcept
		{
			if (!m_candidatePrepared || m_candidateConcrete == nullptr)
			{
				return;
			}
			m_activeAsset = std::move(m_candidateAsset);
			m_activePlan = std::move(m_candidatePlan);
			if (m_pendingOwnerCapability.valid())
				m_activeOwnerCapability = m_pendingOwnerCapability;
			const std::shared_ptr<const editor::RendererSceneGeneration> published =
				m_publisher->activeGeneration();
			m_candidateConcrete->generation = published->generation();
			m_candidateConcrete->descriptorGeneration =
				published->descriptorGeneration();
			m_candidateConcrete->deviceRecords->descriptorGeneration =
				published->descriptorGeneration();
			m_candidateConcrete->deviceRecords->publicationGeneration =
				published->generation();
			m_candidateConcrete->rendererState->generation = published->generation();
			m_candidateConcrete->rendererState->descriptorGeneration =
				published->descriptorGeneration();
			m_nextConcreteHandleIndices =
				m_candidateConcrete->nextConcreteHandleIndices;
			if (m_candidateConcrete->resources != nullptr)
			{
				m_candidateConcrete->resources->deviceRecords =
					m_candidateConcrete->deviceRecords;
			}
			m_activeConcrete.swap(m_candidateConcrete);
			m_owner.m_renderer.m_sceneTransactionResources.store(
				m_activeConcrete->deviceRecords, std::memory_order_release);
			m_owner.m_sceneTransactionRendererState.store(
				m_activeConcrete->rendererState, std::memory_order_release);
			m_owner.m_renderer.m_sceneTransactionPublishedGeneration.store(
				m_activeConcrete->generation, std::memory_order_release);
		}

		rhi::RHIResult stageCpuGeneration(
			const editor::SceneChangeSet& changes,
			const editor::RendererSceneMappingSnapshot& targetMapping) noexcept override
		{
			if (consumeFailure(SceneTransactionFailurePoint::cpuStaging))
			{
				return rhi::RHIResult::fail(
					rhi::RHIErrorCode::outOfMemory,
					"injected scene CPU candidate staging failure");
			}
			try
			{
				if (m_pendingFullSnapshot)
				{
					if (!m_pendingConcreteAuthority)
					{
						return rhi::RHIResult::fail(
							rhi::RHIErrorCode::invalidState,
							"full snapshot has no prevalidated concrete authority");
					}
					ConcreteAuthorityBuild authority =
						std::move(*m_pendingConcreteAuthority);
					m_pendingConcreteAuthority.reset();
					m_candidateConcrete = buildConcreteGeneration(
						m_pendingFullAsset,
						m_pendingFullPlan,
						targetMapping,
						std::move(authority.records),
						authority.nextHandleIndices);
				}
				else
				{
					if (m_activeConcrete == nullptr)
					{
						return rhi::RHIResult::fail(
							rhi::RHIErrorCode::invalidState,
							"active concrete scene generation is missing");
					}
					m_candidateConcrete = std::make_shared<ConcreteGeneration>(*m_activeConcrete);
					m_candidateConcrete->mapping = targetMapping;
					m_candidateConcrete->resources = m_activeConcrete->resources;
					if (m_activeConcrete->rendererState != nullptr)
					{
						m_candidateConcrete->rendererState =
							std::make_shared<GPUDrivenRenderer::SceneTransactionRendererState>(
								*m_activeConcrete->rendererState);
					}
					if (m_activeConcrete->deviceRecords != nullptr)
					{
						m_candidateConcrete->deviceRecords =
							std::make_shared<RenderDevice::SceneTransactionResources>(
								*m_activeConcrete->deviceRecords);
					}
					m_candidateConcrete->asset.documentRevision =
						targetMapping.fence().appliedDocumentRevision;
					m_candidateConcrete->plan.header = SceneUploadPlanHeader{
						.authority = targetMapping.fence().authority,
						.documentRevision = targetMapping.fence().appliedDocumentRevision,
						.activeScene = targetMapping.fence().activeScene,
						.sceneActivationEpoch = targetMapping.fence().sceneActivationEpoch,
						.rootExternalStateSerial = targetMapping.fence().rootExternalStateSerial,
						.projectionDigest = targetMapping.fence().projectionDigest,
						.mappingEpoch = targetMapping.fence().mappingEpoch,
					};
				}
				applyCpuChanges(*m_candidateConcrete, changes);
				const rhi::RHIResult prepared = prepareRendererStateForPublication();
				if (!prepared.succeeded()) return prepared;
				m_candidateAsset = m_candidateConcrete->asset;
				m_candidatePlan = m_candidateConcrete->plan;
				m_candidatePrepared = true;
				return rhi::RHIResult::ok();
			}
			catch (const std::bad_alloc&)
			{
				return rhi::RHIResult::fail(
					rhi::RHIErrorCode::outOfMemory,
					"scene CPU candidate allocation failed");
			}
			catch (...)
			{
				return rhi::RHIResult::fail(
					rhi::RHIErrorCode::invalidState,
					"scene CPU candidate staging failed");
			}
		}

		rhi::RHIResult allocateSceneResources(
			const editor::SceneChangeSet&,
			std::vector<editor::SceneJournalResource>& createdResources) noexcept override
		{
			return allocateCandidateResources(createdResources);
		}

		rhi::RHIResult stageSceneDescriptors(
			const editor::SceneChangeSet&,
			std::span<const editor::SceneJournalResource>) noexcept override
		{
			if (!m_pendingFullSnapshot)
			{
				return rhi::RHIResult::ok();
			}
			if (consumeFailure(SceneTransactionFailurePoint::descriptorStaging))
			{
				return rhi::RHIResult::fail(
					rhi::RHIErrorCode::invalidState,
					"injected private descriptor staging failure");
			}
			if (m_candidateConcrete == nullptr ||
				m_candidateConcrete->resources == nullptr)
			{
				return rhi::RHIResult::ok();
			}
			try
			{
				ResourceSet& resources = *m_candidateConcrete->resources;
				auto& records = *resources.deviceRecords;
				// Metal binds the texture array and one shared sampler separately; the
				// material layout this table reuses is declared that way, and Metal
				// rejects a write whose type does not match its binding. Mirror the
				// branch above that chose the layout: the split layout is installed
				// only on Metal and only when the renderer material table exists.
				const bool useSeparateSamplerBinding =
					resources.device->getBackendInfo().type == rhi::BackendType::metal &&
					!m_owner.m_renderer.getGraphicsMaterialArgumentTable().isNull();
				std::vector<rhi::ArgumentWrite> writes;
				writes.reserve(records.textures.size() + 1u);
				for (uint32_t index = 0u; index < records.textures.size(); ++index)
				{
					writes.push_back(rhi::ArgumentWrite{
						.binding = 0u,
						.arrayElement = index,
						.type = useSeparateSamplerBinding
							? rhi::ArgumentType::sampledTexture
							: rhi::ArgumentType::combinedImageSampler,
						.textureView = records.textures[index].record.hot.sampledViewHandle,
						.sampler = useSeparateSamplerBinding
							? rhi::SamplerHandle{}
							: records.sampler,
					});
				}
				if (useSeparateSamplerBinding)
				{
					writes.push_back(rhi::ArgumentWrite{
						.binding = shaderio::LBindSharedTextureSampler,
						.type = rhi::ArgumentType::sampler,
						.sampler = records.sampler,
					});
				}
				if (!writes.empty())
				{
					resources.device->updateArgumentTable(records.descriptorTable, writes);
				}
				resources.descriptorsStaged = true;
				return rhi::RHIResult::ok();
			}
			catch (const std::bad_alloc&)
			{
				return rhi::RHIResult::fail(
					rhi::RHIErrorCode::outOfMemory,
					"private descriptor write allocation failed");
			}
			catch (const std::exception& exception)
			{
				return rhi::RHIResult::fail(
					rhi::RHIErrorCode::invalidState, exception.what());
			}
		}

		rhi::RHIResult recordSceneGeneration(
			const editor::SceneChangeSet&,
			std::span<const editor::SceneJournalResource>) noexcept override
		{
			if (!m_pendingFullSnapshot)
			{
				return rhi::RHIResult::ok();
			}
			if (consumeFailure(SceneTransactionFailurePoint::commandRecording))
			{
				return rhi::RHIResult::fail(
					rhi::RHIErrorCode::invalidState,
					"injected private scene recording failure");
			}
			if (m_candidateConcrete == nullptr ||
				m_candidateConcrete->resources == nullptr)
			{
				return rhi::RHIResult::ok();
			}
			try
			{
				ResourceSet& resources = *m_candidateConcrete->resources;
				resources.commandAllocator =
					resources.device->createCommandAllocator(rhi::QueueClass::graphics);
				if (resources.commandAllocator == nullptr)
				{
					return rhi::RHIResult::fail(
						rhi::RHIErrorCode::unsupported,
						"graphics command allocator is unavailable");
				}
				const uint32_t commandBufferCount = std::max(m_pendingSubmissionCount, 1u);
				resources.commandBuffers.reserve(commandBufferCount);
				for (uint32_t index = 0u; index < commandBufferCount; ++index)
				{
					auto commandBuffer = resources.commandAllocator->createCommandBuffer();
					if (commandBuffer == nullptr)
					{
						return rhi::RHIResult::fail(
							rhi::RHIErrorCode::unsupported,
							"graphics command buffer is unavailable");
					}
					commandBuffer->begin(*resources.commandAllocator);
					if (index == 0u)
					{
						if (!resources.bufferBeginBarriers.empty())
						{
							commandBuffer->resourceBarrier({}, resources.bufferBeginBarriers);
						}
						if (!resources.textureBeginBarriers.empty())
						{
							commandBuffer->resourceBarrier(resources.textureBeginBarriers, {});
						}
						if (!resources.bufferCopies.empty() || !resources.textureCopies.empty())
						{
							rhi::ComputeEncoder* copy = commandBuffer->beginComputePass();
							if (copy == nullptr)
							{
								return rhi::RHIResult::fail(
									rhi::RHIErrorCode::unsupported,
									"transfer encoder is unavailable");
							}
							for (const BufferCopy& operation : resources.bufferCopies)
							{
								copy->copyBuffer(operation.source, operation.sourceOffset,
								                 operation.destination, operation.destinationOffset,
								                 operation.size);
							}
							for (const TextureCopy& operation : resources.textureCopies)
							{
								copy->copyBufferToTexture(operation.region);
							}
							commandBuffer->endEncoding();
						}
						if (!resources.bufferEndBarriers.empty())
						{
							commandBuffer->resourceBarrier({}, resources.bufferEndBarriers);
						}
						if (resources.registry != nullptr)
						{
							resources.registry->recordInitialUpload(*commandBuffer);
						}
						if (!resources.textureEndBarriers.empty())
						{
							commandBuffer->resourceBarrier(resources.textureEndBarriers, {});
						}
					}
					commandBuffer->end();
					resources.commandBuffers.push_back(std::move(commandBuffer));
				}
				resources.recorded = true;
				return rhi::RHIResult::ok();
			}
			catch (const std::bad_alloc&)
			{
				return rhi::RHIResult::fail(
					rhi::RHIErrorCode::outOfMemory,
					"private scene command allocation failed");
			}
			catch (const std::exception& exception)
			{
				static thread_local std::string recordingError;
				recordingError = "private scene command recording failed: ";
				recordingError += exception.what();
				return rhi::RHIResult::fail(rhi::RHIErrorCode::invalidState,
				                           recordingError.c_str());
			}
		}

		rhi::Result<rhi::SubmissionToken> submitSceneGeneration(
			const editor::SceneQueueSubmissionPlan& submission,
			uint32_t submissionIndex) noexcept override
		{
			if (consumeFailure(SceneTransactionFailurePoint::queueSubmission,
			                   submissionIndex))
			{
				return rhi::Result<rhi::SubmissionToken>::fail(
					rhi::RHIErrorCode::deviceLost,
					"injected private scene queue submission failure");
			}
			if (m_candidateConcrete == nullptr ||
				m_candidateConcrete->resources == nullptr)
			{
				return rhi::Result<rhi::SubmissionToken>::fail(
					rhi::RHIErrorCode::invalidState,
					"scene submission has no private recorded resource generation");
			}
			try
			{
				ResourceSet& resources = *m_candidateConcrete->resources;
				if (!resources.recorded || submissionIndex >= resources.commandBuffers.size())
				{
					return rhi::Result<rhi::SubmissionToken>::fail(
						rhi::RHIErrorCode::invalidState,
						"scene submission index has no executable command buffer");
				}
				rhi::Queue* queue = resources.device->getQueue(submission.queueClass);
				if (queue == nullptr)
				{
					return rhi::Result<rhi::SubmissionToken>::fail(
						rhi::RHIErrorCode::unsupported,
						"requested scene submission queue is unavailable");
				}
				if (resources.submissionQueues.size() <= submissionIndex)
				{
					resources.submissionQueues.resize(
						static_cast<size_t>(submissionIndex) + 1u, nullptr);
				}
				resources.submissionQueues[submissionIndex] = queue;
				rhi::CommandBuffer* commandBuffer =
					resources.commandBuffers[submissionIndex].get();
				const std::array<rhi::CommandBuffer*, 1> commands{{commandBuffer}};
				const rhi::SubmissionToken token = queue->submit(rhi::SubmitBatch{
					.commandBuffers = commands,
					.debugLabel = "MGIF.SceneTransaction.PrivateGeneration",
				});
				++m_queueSubmissionCount;
				if (!token.isValid() || token.queue != queue->identity())
				{
					// Work may already be queued. Report success verbatim so the
					// publisher takes its after-submit rollback path and asks this
					// backend to recover the actual fence dependency.
					m_lastSubmissionToken = token;
					return rhi::Result<rhi::SubmissionToken>::ok(token);
				}
				if (submissionIndex == 0u && resources.registry != nullptr)
					resources.registry->commitUpdates();
				resources.submittedQueues.emplace_back(token.queue, queue);
				const auto existingToken = std::find_if(
					resources.lastUseTokens.begin(), resources.lastUseTokens.end(),
					[token](rhi::SubmissionToken candidate)
					{
						return candidate.queue == token.queue;
					});
				if (existingToken == resources.lastUseTokens.end())
				{
					resources.lastUseTokens.push_back(token);
				}
				else if (existingToken->value < token.value)
				{
					*existingToken = token;
				}
				m_candidateConcrete->submissionTokens.push_back(token);
				m_lastSubmissionToken = token;
				return rhi::Result<rhi::SubmissionToken>::ok(token);
			}
			catch (const std::exception& exception)
			{
				return rhi::Result<rhi::SubmissionToken>::fail(
					rhi::RHIErrorCode::deviceLost, exception.what());
			}
		}

		rhi::RHIResult validateBeforePublication(
			const editor::RendererSceneMappingSnapshot& targetMapping) noexcept override
		{
			if (m_failurePoint == SceneTransactionFailurePoint::retirementEnqueue)
			{
				return rhi::RHIResult::fail(
					rhi::RHIErrorCode::invalidState,
					"injected post-submit failure before orphan retirement enqueue");
			}
			if (consumeFailure(SceneTransactionFailurePoint::prePublication))
			{
				return rhi::RHIResult::fail(
					rhi::RHIErrorCode::invalidState,
					"injected private scene prepublication failure");
			}
			const rhi::RHIResult rendererState = prepareRendererStateForPublication();
			if (!rendererState.succeeded()) return rendererState;
			return m_candidatePrepared &&
			       uploadPlanHeaderMatchesFence(m_candidatePlan.header,
			                                    targetMapping.fence())
				? rhi::RHIResult::ok()
				: rhi::RHIResult::fail(
					rhi::RHIErrorCode::invalidState,
					"scene CPU candidate does not match target mapping");
		}

		rhi::Result<editor::SceneRetirementReservation> reserveSceneRetirement(
			std::span<const editor::SceneJournalResource> resources,
			std::span<const rhi::SubmissionToken> dependencies) noexcept override
		{
			if (consumeFailure(SceneTransactionFailurePoint::retirementReservation))
			{
				return rhi::Result<editor::SceneRetirementReservation>::fail(
					rhi::RHIErrorCode::outOfMemory,
					"injected superseded scene retirement reservation failure");
			}
			if (m_nextRetirementReservation ==
				std::numeric_limits<uint64_t>::max())
			{
				return rhi::Result<editor::SceneRetirementReservation>::fail(
					rhi::RHIErrorCode::invalidState,
					"scene retirement reservation identity overflow");
			}
			try
			{
				std::shared_ptr<ResourceSet> resourceSet = resourceSetFor(resources);
				if (resourceSet == nullptr)
				{
					return rhi::Result<editor::SceneRetirementReservation>::fail(
						rhi::RHIErrorCode::invalidHandle,
						"superseded resources do not belong to one private generation");
				}
				// Retirement must be fenced by the complete, duplicate-free token
				// frontier that belongs to this private generation. Checking only
				// that every expected token appears would allow an extra or duplicate
				// dependency to hide a missing frontier entry.
				const auto exactSubmissionFrontier = [&]() noexcept
				{
					if (dependencies.size() != resourceSet->lastUseTokens.size())
					{
						return false;
					}
					return std::all_of(
						resourceSet->lastUseTokens.begin(),
						resourceSet->lastUseTokens.end(),
						[dependencies](rhi::SubmissionToken expected)
						{
							return expected.isValid() &&
							       std::count(dependencies.begin(), dependencies.end(), expected) == 1;
						});
				}();
				if (!exactSubmissionFrontier)
				{
					return rhi::Result<editor::SceneRetirementReservation>::fail(
						rhi::RHIErrorCode::invalidState,
						"superseded generation lost its exact submission token");
				}
				const uint64_t reservationId = ++m_nextRetirementReservation;
				m_retirementReservations.emplace(
					reservationId,
					RetirementRecord{
						.resources = std::move(resourceSet),
						.dependencies = std::vector<rhi::SubmissionToken>(
							dependencies.begin(), dependencies.end()),
					});
				return rhi::Result<editor::SceneRetirementReservation>::ok(
					editor::SceneRetirementReservation{reservationId});
			}
			catch (const std::bad_alloc&)
			{
				return rhi::Result<editor::SceneRetirementReservation>::fail(
					rhi::RHIErrorCode::outOfMemory,
					"scene retirement reservation allocation failed");
			}
		}

		void commitSceneRetirement(
			editor::SceneRetirementReservation reservation) noexcept override
		{
			const auto found = m_retirementReservations.find(reservation.value);
			if (found != m_retirementReservations.end())
			{
				found->second.committed = true;
			}
		}

		void cancelSceneRetirement(
			editor::SceneRetirementReservation reservation) noexcept override
		{
			m_retirementReservations.erase(reservation.value);
		}

		rhi::RHIResult destroyUnpublishedResources(
			std::span<const editor::SceneJournalResource> resources) noexcept override
		{
			if (resources.empty())
			{
				return rhi::RHIResult::ok();
			}
			std::shared_ptr<ResourceSet> resourceSet = resourceSetFor(resources);
			if (resourceSet == nullptr)
			{
				return rhi::RHIResult::fail(
					rhi::RHIErrorCode::invalidHandle,
					"unpublished resources do not belong to one private generation");
			}
			const rhi::RHIResult destroyed = destroyResourceSet(resourceSet);
			if (destroyed.succeeded())
			{
				m_immediatelyDestroyedResourceCount += resources.size();
			}
			return destroyed;
		}

		rhi::RHIResult enqueueResourceRetirement(
			std::span<const editor::SceneJournalResource> resources,
			std::span<const rhi::SubmissionToken> dependencies) noexcept override
		{
			if (resources.empty())
			{
				return rhi::RHIResult::ok();
			}
			if (consumeFailure(SceneTransactionFailurePoint::retirementEnqueue))
			{
				return rhi::RHIResult::fail(
					rhi::RHIErrorCode::outOfMemory,
					"injected orphan resource retirement enqueue failure");
			}
			try
			{
				std::shared_ptr<ResourceSet> resourceSet = resourceSetFor(resources);
				if (resourceSet == nullptr || dependencies.empty() ||
					std::any_of(dependencies.begin(), dependencies.end(),
					            [](rhi::SubmissionToken token) { return !token.isValid(); }))
				{
					return rhi::RHIResult::fail(
						rhi::RHIErrorCode::invalidHandle,
						"orphan retirement requires one owned generation and exact tokens");
				}
				const auto exactSubmissionFrontier = [&]() noexcept
				{
					if (dependencies.size() != resourceSet->lastUseTokens.size())
					{
						return false;
					}
					return std::all_of(
						resourceSet->lastUseTokens.begin(),
						resourceSet->lastUseTokens.end(),
						[dependencies](rhi::SubmissionToken expected)
						{
							return expected.isValid() &&
							       std::count(dependencies.begin(), dependencies.end(), expected) == 1;
						});
				}();
				if (!exactSubmissionFrontier)
				{
					return rhi::RHIResult::fail(
						rhi::RHIErrorCode::invalidState,
						"orphan generation lost its exact submission token");
				}
				m_retirements.push_back(RetirementRecord{
					.resources = std::move(resourceSet),
					.dependencies = std::vector<rhi::SubmissionToken>(
						dependencies.begin(), dependencies.end()),
					.committed = true,
				});
				return rhi::RHIResult::ok();
			}
			catch (const std::bad_alloc&)
			{
				return rhi::RHIResult::fail(
					rhi::RHIErrorCode::outOfMemory,
					"orphan retirement queue allocation failed");
			}
		}

		rhi::Result<rhi::SubmissionToken> recoverSubmissionDependency(
			std::span<const editor::SceneJournalResource> resources,
			std::uint32_t submissionIndex,
			rhi::SubmissionToken reportedToken) noexcept override
		{
			try
			{
				const std::shared_ptr<ResourceSet> resourceSet =
					resourceSetFor(resources);
				if (resourceSet == nullptr || resourceSet->device == nullptr)
				{
					return rhi::Result<rhi::SubmissionToken>::fail(
						rhi::RHIErrorCode::invalidHandle,
						"submitted orphan has no owned device resource set");
				}
				rhi::Queue* queue =
					submissionIndex < resourceSet->submissionQueues.size()
						? resourceSet->submissionQueues[submissionIndex]
						: nullptr;
				if (queue == nullptr && reportedToken.queue.isValid())
				{
					for (const auto& [identity, candidate] :
						 resourceSet->submittedQueues)
					{
						if (identity == reportedToken.queue)
						{
							queue = candidate;
							break;
						}
					}
				}
				if (queue == nullptr)
				{
					return rhi::Result<rhi::SubmissionToken>::fail(
						rhi::RHIErrorCode::invalidState,
						"submitted orphan queue identity could not be recovered");
				}
				const rhi::SubmissionToken recovered = queue->lastSubmittedToken();
				if (!recovered.isValid() || recovered.queue != queue->identity())
				{
					return rhi::Result<rhi::SubmissionToken>::fail(
						rhi::RHIErrorCode::invalidState,
						"queue did not expose a valid recovered submission token");
				}
				const auto submittedQueue = std::find_if(
					resourceSet->submittedQueues.begin(),
					resourceSet->submittedQueues.end(),
					[&](const auto& candidate)
					{
						return candidate.first == recovered.queue;
					});
				if (submittedQueue == resourceSet->submittedQueues.end())
				{
					resourceSet->submittedQueues.emplace_back(recovered.queue, queue);
				}
				const auto existingToken = std::find_if(
					resourceSet->lastUseTokens.begin(),
					resourceSet->lastUseTokens.end(),
					[&](rhi::SubmissionToken candidate)
					{
						return candidate.queue == recovered.queue;
					});
				if (existingToken == resourceSet->lastUseTokens.end())
				{
					resourceSet->lastUseTokens.push_back(recovered);
				}
				else if (existingToken->value < recovered.value)
				{
					*existingToken = recovered;
				}
				m_lastSubmissionToken = recovered;
				return rhi::Result<rhi::SubmissionToken>::ok(recovered);
			}
			catch (const std::exception& exception)
			{
				return rhi::Result<rhi::SubmissionToken>::fail(
					rhi::RHIErrorCode::deviceLost, exception.what());
			}
		}

		GPUDrivenRenderer& m_owner;
		mutable std::mutex m_mutex;
		std::unique_ptr<editor::SceneDeltaCounters> m_counters;
		std::unique_ptr<editor::RendererScenePublisher> m_publisher;
		SceneAsset m_activeAsset;
		SceneUploadPlan m_activePlan;
		editor::SceneProjectionOwnerCapability m_activeOwnerCapability;
		SceneAsset m_candidateAsset;
		SceneUploadPlan m_candidatePlan;
		SceneAsset m_pendingFullAsset;
		SceneUploadPlan m_pendingFullPlan;
		std::shared_ptr<ConcreteGeneration> m_activeConcrete;
		std::shared_ptr<ConcreteGeneration> m_candidateConcrete;
		std::optional<ConcreteAuthorityBuild> m_pendingConcreteAuthority;
		editor::SceneProjectionOwnerCapability m_pendingOwnerCapability;
		std::array<uint32_t, 8u> m_nextConcreteHandleIndices{};
		std::unordered_map<uint64_t, RetirementRecord> m_retirementReservations;
		std::vector<RetirementRecord> m_retirements;
		// The diagnostic journal is also the durable owner while a submitted
		// orphan is waiting for a failed retirement enqueue to be retried.
		std::unordered_map<uint64_t, std::shared_ptr<ResourceSet>> m_resourceOwners;
		bool m_pendingFullSnapshot{false};
		bool m_candidatePrepared{false};
		uint64_t m_nextRetirementReservation{0};
		uint64_t m_nextResourceDiagnosticId{0};
		uint64_t m_nextSubmissionDiagnosticId{0};
		uint32_t m_pendingSubmissionCount{0u};
		uint64_t m_immediatelyDestroyedResourceCount{0};
		uint64_t m_eventuallyDestroyedResourceCount{0};
		uint64_t m_queueSubmissionCount{0};
		rhi::SubmissionToken m_lastSubmissionToken{};
		SceneTransactionFailurePoint m_failurePoint{SceneTransactionFailurePoint::none};
		uint32_t m_failureSubmissionIndex{0u};
	};

	std::shared_ptr<GPUDrivenSceneTransactionBridge::ConcreteGeneration>
	GPUDrivenSceneTransactionBridge::buildConcreteGeneration(
		SceneAsset asset,
		SceneUploadPlan plan,
		const editor::RendererSceneMappingSnapshot& mapping,
		std::vector<ConcreteLiveHandleRecord> liveHandles,
		std::array<uint32_t, 8u> nextHandleIndices) const
	{
		auto generation = std::make_shared<ConcreteGeneration>();
		generation->asset = std::move(asset);
		generation->plan = std::move(plan);
		generation->mapping = mapping;
		generation->liveHandles = std::move(liveHandles);
		generation->nextConcreteHandleIndices = nextHandleIndices;
		generation->deviceRecords =
			std::make_shared<RenderDevice::SceneTransactionResources>();

		auto& deviceRecords = *generation->deviceRecords;
		deviceRecords.meshes.reserve(generation->plan.meshes.size());
		uint32_t nextGeometryHandle = firstPrivateHandleIndex(
			mapping, editor::RendererObjectKind::Geometry);
		const uint32_t geometryHandleGeneration = privateHandleGeneration(
			mapping, editor::RendererObjectKind::Geometry);
		for (const MeshUploadPlan& mesh : generation->plan.meshes)
		{
			const editor::RendererObjectHandle handle = allocatePrivateHandle(
				mapping, editor::RendererObjectKind::Geometry,
				geometryHandleGeneration, nextGeometryHandle);
			MeshRecord record{};
			record.vertexCount = mesh.vertexCount;
			record.indexCount = mesh.indexCount;
			record.vertexStride = mesh.vertexStride;
			record.firstIndex = 0u;
			record.vertexOffset = 0;
			record.localBoundsMin = mesh.localBoundsMin;
			record.localBoundsMax = mesh.localBoundsMax;
			if (mesh.meshIndex < generation->asset.meshes.size())
			{
				const SceneMesh& assetMesh = generation->asset.meshes[mesh.meshIndex];
				record.transform = assetMesh.exportTransform;
				record.materialIndex = static_cast<int32_t>(assetMesh.materialIndex);
				record.alphaMode = assetMesh.alphaMode;
				record.alphaCutoff = assetMesh.alphaCutoff;
				const glm::vec4 bounds = computeTransformedBoundsSphere(
					record, record.transform);
				record.worldBoundsCenter = glm::vec3(bounds);
				record.worldBoundsRadius = bounds.w;
				record.worldBoundsMin = record.worldBoundsCenter - glm::vec3(bounds.w);
				record.worldBoundsMax = record.worldBoundsCenter + glm::vec3(bounds.w);
			}
			deviceRecords.meshes.push_back({
				.handle = {handle.index, handle.generation},
				.record = record,
			});
			deviceRecords.meshIndexByHandle.emplace(
				(static_cast<uint64_t>(handle.generation) << 32u) |
					static_cast<uint64_t>(handle.index),
				deviceRecords.meshes.size() - 1u);
		}

		deviceRecords.textures.reserve(generation->plan.textures.size());
		for (const TextureUploadPlan& texture : generation->plan.textures)
		{
			const editor::RendererObjectHandle handle = rendererHandleFor(
				mapping, texture.sourceId, editor::RendererObjectKind::Texture);
			if (!handle.valid())
			{
				throw std::runtime_error("texture upload plan has no concrete texture handle");
			}
			deviceRecords.textures.push_back({
				.handle = {handle.index, handle.generation},
			});
		}

		// Texture and image IDs can project to one SceneAsset texture. Preserve both
		// generation-safe handles as aliases of the same eventual RHI view.
		for (const editor::RendererSceneMappingEntry& entry : mapping.entries())
		{
			if (entry.rendererHandle.kind != editor::RendererObjectKind::Texture ||
				(entry.stableId.kind != editor::EditorObjectKind::texture &&
				 entry.stableId.kind != editor::EditorObjectKind::image))
			{
				continue;
			}
			const TextureHandle handle{
				entry.rendererHandle.index, entry.rendererHandle.generation};
			if (std::none_of(deviceRecords.textures.begin(), deviceRecords.textures.end(),
			                 [&](const auto& candidate) { return candidate.handle == handle; }))
			{
				deviceRecords.textures.push_back({.handle = handle});
			}
		}

		deviceRecords.materials.reserve(generation->plan.materials.size());
		for (const MaterialCreatePlan& material : generation->plan.materials)
		{
			const editor::RendererObjectHandle handle = rendererHandleFor(
				mapping, material.sourceId, editor::RendererObjectKind::Material);
			if (!handle.valid())
			{
				throw std::runtime_error("material upload plan has no concrete material handle");
			}
			MaterialResources::MaterialRecord record{};
			const auto textureHandleAt = [&](int32_t textureIndex,
			                                 editor::SceneTextureSemantic semantic)
				-> TextureHandle
			{
				if (textureIndex < 0 ||
					static_cast<size_t>(textureIndex) >= generation->asset.textures.size())
				{
					return {};
				}
				const editor::RendererSceneMappingEntry* textureEntry =
					mappingEntryForTextureCoordinate(
						mapping, semantic,
						static_cast<uint32_t>(textureIndex));
				return textureEntry != nullptr
					? TextureHandle{textureEntry->rendererHandle.index,
					                textureEntry->rendererHandle.generation}
					: TextureHandle{};
			};
			record.baseColorTexture = textureHandleAt(
				material.baseColorTexture, editor::SceneTextureSemantic::BaseColor);
			record.sampledTexture = record.baseColorTexture;
			record.normalTexture = textureHandleAt(
				material.normalTexture, editor::SceneTextureSemantic::Normal);
			record.metallicRoughnessTexture =
				textureHandleAt(material.metallicRoughnessTexture,
				                editor::SceneTextureSemantic::MetallicRoughness);
			record.occlusionTexture = textureHandleAt(
				material.occlusionTexture, editor::SceneTextureSemantic::Occlusion);
			record.emissiveTexture = textureHandleAt(
				material.emissiveTexture, editor::SceneTextureSemantic::Emissive);
			record.baseColorFactor = material.baseColorFactor;
			record.metallicFactor = material.metallicFactor;
			record.roughnessFactor = material.roughnessFactor;
			record.normalScale = material.normalScale;
			record.occlusionStrength = material.occlusionStrength;
			record.emissiveFactor = material.emissiveFactor;
			record.alphaMode = material.alphaMode;
			record.alphaCutoff = material.alphaCutoff;
			record.doubleSided = material.doubleSided;
			record.descriptorIndex = material.materialIndex;
			deviceRecords.materials.push_back({
				.handle = {handle.index, handle.generation},
				.record = record,
			});
		}

		generation->rendererState =
			std::make_shared<GPUDrivenRenderer::SceneTransactionRendererState>();
		rebuildRendererState(*generation);
		return generation;
	}

	void GPUDrivenSceneTransactionBridge::rebuildRendererState(
		ConcreteGeneration& generation) const
	{
		normalizeOccurrenceIdentities(generation);
		if (generation.rendererState == nullptr)
		{
			generation.rendererState =
				std::make_shared<GPUDrivenRenderer::SceneTransactionRendererState>();
		}
		auto& state = *generation.rendererState;
		state.deviceResources = generation.deviceRecords;
		state.upload = {};
		state.opaqueDrawIndices.clear();
		state.alphaTestDrawIndices.clear();
		state.transparentDrawIndices.clear();
		generation.objects.clear();

		state.upload.meshes.assign(generation.asset.meshes.size(), kNullMeshHandle);
		for (size_t planIndex = 0u;
		     planIndex < generation.plan.meshes.size(); ++planIndex)
		{
			const MeshUploadPlan& mesh = generation.plan.meshes[planIndex];
			if (mesh.meshIndex >= state.upload.meshes.size()) continue;
			if (generation.deviceRecords == nullptr ||
				planIndex >= generation.deviceRecords->meshes.size())
			{
				throw std::runtime_error(
					"candidate mesh upload has no private geometry record");
			}
			state.upload.meshes[mesh.meshIndex] =
				generation.deviceRecords->meshes[planIndex].handle;
		}
		state.upload.textures.assign(generation.asset.textures.size(), kNullTextureHandle);
		for (const TextureUploadPlan& texture : generation.plan.textures)
		{
			if (texture.textureIndex >= state.upload.textures.size()) continue;
			const editor::RendererObjectHandle handle = rendererHandleFor(
				generation.mapping, texture.sourceId, editor::RendererObjectKind::Texture);
			state.upload.textures[texture.textureIndex] = {handle.index, handle.generation};
		}
		state.upload.materials.assign(generation.asset.materials.size(), kNullMaterialHandle);
		for (const MaterialCreatePlan& material : generation.plan.materials)
		{
			if (material.materialIndex >= state.upload.materials.size()) continue;
			const editor::RendererObjectHandle handle = rendererHandleFor(
				generation.mapping, material.sourceId, editor::RendererObjectKind::Material);
			state.upload.materials[material.materialIndex] = {handle.index, handle.generation};
		}

		state.upload.instanceToDrawRecord.assign(
			generation.plan.instances.instances.size(), UINT32_MAX);
		state.upload.drawCommandToDrawRecord.assign(
			generation.plan.drawCommands.size(), UINT32_MAX);
		generation.objects.reserve(generation.plan.drawCommands.size());
		state.upload.drawRecords.reserve(generation.plan.drawCommands.size());
		state.upload.drawMeshHandles.reserve(generation.plan.drawCommands.size());
		// The registry is a private concrete namespace. Its generation must never
		// be inferred from caller-supplied mapping handles.
		uint32_t nextSceneObjectHandle = 1u;
		constexpr uint32_t sceneObjectHandleGeneration = 1u;

		for (size_t commandIndex = 0u;
		     commandIndex < generation.plan.drawCommands.size(); ++commandIndex)
		{
			const DrawCommandBuildPlan& draw = generation.plan.drawCommands[commandIndex];
			if (draw.instanceIndex >= generation.plan.instances.instances.size() ||
				draw.meshIndex >= state.upload.meshes.size())
			{
				throw std::runtime_error("candidate draw command references invalid renderer state");
			}
			const SceneDrawInstance& instance =
				generation.plan.instances.instances[draw.instanceIndex];
			const editor::RendererSceneMappingEntry* primitiveEntry =
				generation.mapping.find(draw.sourceId);
			const editor::RendererSceneMappingEntry* nodeEntry =
				generation.mapping.find(draw.nodeSourceId);
			if (primitiveEntry == nullptr || nodeEntry == nullptr ||
				primitiveEntry->rendererHandle.kind !=
					editor::RendererObjectKind::SceneObject ||
				nodeEntry->rendererHandle.kind !=
					editor::RendererObjectKind::SceneObject)
			{
				throw std::runtime_error(
					"candidate draw source has no logical scene-object mapping");
			}
			const editor::RendererObjectHandle objectHandle = allocatePrivateHandle(
				generation.mapping, editor::RendererObjectKind::SceneObject,
				sceneObjectHandleGeneration, nextSceneObjectHandle);

			const MeshHandle meshHandle = state.upload.meshes[draw.meshIndex];
			MaterialHandle materialHandle{};
			if (draw.materialIndex < state.upload.materials.size())
			{
				materialHandle = state.upload.materials[draw.materialIndex];
			}
			glm::vec4 boundsSphere(0.0f);
			for (const InstanceCullRecord& cull : generation.plan.cullRecords)
			{
				if (cull.instanceIndex == draw.instanceIndex)
				{
					boundsSphere = cull.boundingSphere;
					break;
				}
			}
			uint32_t alphaMode = shaderio::LAlphaOpaque;
			float alphaCutoff = 0.5f;
			bool doubleSided = false;
			if (draw.materialIndex < generation.asset.materials.size())
			{
				alphaMode = static_cast<uint32_t>(
					generation.asset.materials[draw.materialIndex].alphaMode);
				alphaCutoff = generation.asset.materials[draw.materialIndex].alphaCutoff;
				doubleSided = generation.asset.materials[draw.materialIndex].doubleSided;
			}
			const uint32_t drawRecordIndex =
				static_cast<uint32_t>(state.upload.drawRecords.size());
			state.upload.drawRecords.push_back({
				.instanceIndex = draw.instanceIndex,
				.meshIndex = draw.meshIndex,
				.materialIndex = draw.materialIndex,
				.meshHandle = meshHandle,
				.materialHandle = materialHandle,
				.worldTransform = instance.worldTransform,
				.boundsSphere = boundsSphere,
				.alphaMode = alphaMode,
				.alphaCutoff = alphaCutoff,
				.doubleSided = doubleSided,
			});
			state.upload.drawMeshHandles.push_back(meshHandle);
			state.upload.instanceToDrawRecord[draw.instanceIndex] = drawRecordIndex;
			state.upload.drawCommandToDrawRecord[commandIndex] = drawRecordIndex;

			GPUSceneRegistrationDesc registration{};
			registration.meshHandle = meshHandle;
			registration.meshIndex = draw.meshIndex;
			registration.materialIndex = draw.materialIndex;
			registration.transform = instance.worldTransform;
			registration.boundsSphere = boundsSphere;
			registration.flags = alphaMode == shaderio::LAlphaBlend
				? shaderio::LGPUCullFlagFrustumCulling |
				  shaderio::LGPUCullFlagTransparent
				: shaderio::LGPUCullFlagFrustumCulling |
				  shaderio::LGPUCullFlagOcclusionCulling |
				  (alphaMode == shaderio::LAlphaMask
					  ? shaderio::LGPUCullFlagAlphaMask : 0u);
			registration.visible = instance.nodeIndex < generation.asset.nodes.size()
				? generation.asset.nodes[instance.nodeIndex].effectiveVisible : true;
			for (const auto& mesh : generation.deviceRecords->meshes)
			{
				if (mesh.handle != meshHandle) continue;
				registration.indexCount = mesh.record.indexCount;
				registration.firstIndex = mesh.record.firstIndex;
				registration.vertexOffset = mesh.record.vertexOffset;
				break;
			}
			// Level offsets stay asset-relative here; packCullObject rebases them with
			// firstIndex + indexCount once the object is packed for the GPU.
			if (draw.meshIndex < generation.asset.meshLodPayloads.size())
			{
				const SceneAsset::MeshLodPayload& lodPayload =
					generation.asset.meshLodPayloads[draw.meshIndex];
				const uint32_t levelCount = std::min(
					static_cast<uint32_t>(lodPayload.levels.size()),
					static_cast<uint32_t>(shaderio::LGPUCullDerivedLodCount));
				registration.lodLevelCount = lodPayload.indexData.empty() ? 0u : levelCount;
				for (uint32_t level = 0u; level < registration.lodLevelCount; ++level)
				{
					registration.lodLevels[level] = GPUSceneRegistrationDesc::LodRange{
						.firstIndex = lodPayload.levels[level].indexOffset,
						.indexCount = lodPayload.levels[level].indexCount,
						.geometricError = lodPayload.levels[level].geometricError,
					};
				}
			}
			generation.objects.push_back({
				.sourceId = draw.nodeSourceId,
				.primitiveSourceId = draw.sourceId,
				.handle = objectHandle,
				.drawRecordIndex = drawRecordIndex,
				.registration = registration,
			});

			if (alphaMode == shaderio::LAlphaBlend)
			{
				state.transparentDrawIndices.push_back(drawRecordIndex);
				state.upload.transparentDrawIndices.push_back(drawRecordIndex);
				state.upload.transparentDrawDistances.push_back(0.0f);
			}
			else if (alphaMode == shaderio::LAlphaMask)
			{
				state.alphaTestDrawIndices.push_back(drawRecordIndex);
				state.upload.alphaTestDrawIndices.push_back(drawRecordIndex);
				state.upload.shadowCasterDrawIndices.push_back(drawRecordIndex);
			}
			else
			{
				state.opaqueDrawIndices.push_back(drawRecordIndex);
				state.upload.opaqueDrawIndices.push_back(drawRecordIndex);
				state.upload.shadowCasterDrawIndices.push_back(drawRecordIndex);
			}
		}
		sealOccurrenceSnapshot(generation);
	}

	void GPUDrivenSceneTransactionBridge::normalizeOccurrenceIdentities(
		ConcreteGeneration& generation) const
	{
		SceneUploadPlan& plan = generation.plan;
		if (!plan.header.activeScene)
		{
			if (!plan.instances.instances.empty())
			{
				throw std::runtime_error(
					"drawable occurrence metadata has no active scene");
			}
			return;
		}

		const editor::StableSceneId activeScene = *plan.header.activeScene;
		for (size_t index = 0u; index < plan.instances.instances.size(); ++index)
		{
			SceneDrawInstance& instance = plan.instances.instances[index];
			instance.sceneSourceId = activeScene;
			instance.instanceOrdinal = 0u;
			for (size_t previous = 0u; previous < index; ++previous)
			{
				const SceneDrawInstance& prior = plan.instances.instances[previous];
				if (prior.sceneSourceId == instance.sceneSourceId &&
					prior.nodeSourceId == instance.nodeSourceId &&
					prior.sourceId == instance.sourceId)
				{
					++instance.instanceOrdinal;
				}
			}
			if (!instance.sourceIdentity().valid())
			{
				throw std::runtime_error(
					"drawable occurrence identity is invalid");
			}
		}

		for (MeshUploadPlan& mesh : plan.meshes)
		{
			const auto instance = std::find_if(
				plan.instances.instances.begin(), plan.instances.instances.end(),
				[&](const SceneDrawInstance& candidate)
				{
					return candidate.primitiveIndex == mesh.primitiveIndex &&
					       candidate.meshIndex == mesh.meshIndex;
				});
			if (instance == plan.instances.instances.end())
			{
				throw std::runtime_error(
					"mesh upload has no drawable occurrence identity");
			}
			mesh.nodeSourceId = instance->nodeSourceId;
			mesh.sceneSourceId = instance->sceneSourceId;
			mesh.instanceOrdinal = instance->instanceOrdinal;
		}
		for (InstanceCullRecord& cull : plan.cullRecords)
		{
			if (cull.instanceIndex >= plan.instances.instances.size())
			{
				throw std::runtime_error(
					"cull record occurrence index is out of bounds");
			}
			const SceneDrawInstance& instance =
				plan.instances.instances[cull.instanceIndex];
			cull.sourceId = instance.sourceId;
			cull.nodeSourceId = instance.nodeSourceId;
			cull.sceneSourceId = instance.sceneSourceId;
			cull.instanceOrdinal = instance.instanceOrdinal;
		}
		for (DrawCommandBuildPlan& draw : plan.drawCommands)
		{
			if (draw.instanceIndex >= plan.instances.instances.size())
			{
				throw std::runtime_error(
					"draw command occurrence index is out of bounds");
			}
			const SceneDrawInstance& instance =
				plan.instances.instances[draw.instanceIndex];
			draw.sourceId = instance.sourceId;
			draw.nodeSourceId = instance.nodeSourceId;
			draw.sceneSourceId = instance.sceneSourceId;
			draw.instanceOrdinal = instance.instanceOrdinal;
		}

		std::vector<bool> usedMeshes(plan.meshes.size(), false);
		for (SceneRequiredResource& resource : plan.requiredResources)
		{
			if (resource.kind != SceneRequiredResourceKind::Mesh)
			{
				resource.nodeSourceId = {};
				resource.sceneSourceId = {};
				resource.instanceOrdinal = 0u;
				continue;
			}
			size_t match = plan.meshes.size();
			for (size_t index = 0u; index < plan.meshes.size(); ++index)
			{
				const MeshUploadPlan& mesh = plan.meshes[index];
				if (!usedMeshes[index] && mesh.sourceId == resource.sourceId &&
					(resource.nodeSourceId == editor::StableSceneId{} ||
					 resource.nodeSourceId == mesh.nodeSourceId))
				{
					match = index;
					break;
				}
			}
			if (match == plan.meshes.size())
			{
				throw std::runtime_error(
					"required mesh resource has no drawable occurrence");
			}
			usedMeshes[match] = true;
			const MeshUploadPlan& mesh = plan.meshes[match];
			resource.nodeSourceId = mesh.nodeSourceId;
			resource.sceneSourceId = mesh.sceneSourceId;
			resource.instanceOrdinal = mesh.instanceOrdinal;
		}
		const SceneUploadPlanValidationResult validation =
			SceneUploadPlanner::validate(
				makeSceneAssetView(generation.asset), generation.plan);
		if (!validation.valid)
		{
			throw std::runtime_error(validation.error.empty()
				? "normalized occurrence upload plan failed validation"
				: validation.error);
		}
	}

	void GPUDrivenSceneTransactionBridge::sealOccurrenceSnapshot(
		ConcreteGeneration& generation) const
	{
		auto& state = *generation.rendererState;
		generation.occurrenceSnapshot.reset();
		state.occurrenceSnapshot.reset();
		for (SceneUploadResult::SceneDrawRecord& record : state.upload.drawRecords)
		{
			record.occurrence = {};
			record.pickToken = {};
		}

		const editor::RendererTargetFence& rendererFence =
			generation.mapping.fence();
		if (!rendererFence.activeScene)
		{
			if (!generation.plan.instances.instances.empty())
			{
				throw std::runtime_error(
					"active renderer scene is absent while draw occurrences exist");
			}
			return;
		}
		const std::optional<editor::SceneId> scene = editor::SceneId::from(
			editor::editorObjectId(*rendererFence.activeScene));
		if (!scene || rendererFence.sceneActivationEpoch ==
			std::numeric_limits<uint64_t>::max())
		{
			throw std::runtime_error(
				"renderer scene fence cannot identify a pickable active scene");
		}
		const uint64_t pickingSceneEpoch =
			rendererFence.sceneActivationEpoch + 1u;
		const uint32_t idGeneration = rendererFence.renderer.generation;

		std::vector<editor::SceneRenderNodeRecord> nodes;
		nodes.reserve(generation.asset.nodes.size());
		std::vector<uint8_t> visited(generation.asset.nodes.size(), 0u);
		struct PendingNode final
		{
			uint32_t index{0u};
			uint32_t depth{0u};
			std::optional<editor::NodeId> parent;
		};
		std::vector<PendingNode> pending;
		pending.reserve(generation.asset.nodes.size());
		for (auto root = generation.asset.rootNodes.rbegin();
		     root != generation.asset.rootNodes.rend(); ++root)
		{
			pending.push_back({*root, 0u, std::nullopt});
		}
		while (!pending.empty())
		{
			const PendingNode current = pending.back();
			pending.pop_back();
			if (current.index >= generation.asset.nodes.size() ||
				visited[current.index] != 0u)
			{
				throw std::runtime_error(
					"renderer occurrence node topology is not a canonical tree");
			}
			const editor::RendererSceneMappingEntry* entry =
				mappingEntryForProjection(
					generation.mapping, editor::RendererObjectKind::SceneObject,
					editor::EditorObjectKind::node, current.index);
			const std::optional<editor::NodeId> node = entry != nullptr
				? editor::NodeId::from(editor::editorObjectId(entry->stableId))
				: std::nullopt;
			if (!node)
			{
				throw std::runtime_error(
					"renderer occurrence node has no stable identity");
			}
			const SceneNode& assetNode = generation.asset.nodes[current.index];
			if ((current.depth == 0u && assetNode.parent >= 0) ||
				(current.depth != 0u &&
				 (assetNode.parent < 0 || !current.parent)))
			{
				throw std::runtime_error(
					"renderer occurrence node parent is not canonical");
			}
			if (assetNode.parent >= 0)
			{
				const uint32_t parentIndex =
					static_cast<uint32_t>(assetNode.parent);
				const editor::RendererSceneMappingEntry* parentEntry =
					mappingEntryForProjection(
						generation.mapping,
						editor::RendererObjectKind::SceneObject,
						editor::EditorObjectKind::node, parentIndex);
				const std::optional<editor::NodeId> declaredParent =
					parentEntry != nullptr
						? editor::NodeId::from(
							editor::editorObjectId(parentEntry->stableId))
						: std::nullopt;
				if (!declaredParent || !current.parent ||
					*declaredParent != *current.parent)
				{
					throw std::runtime_error(
						"renderer occurrence node parent identity is inconsistent");
				}
			}
			visited[current.index] = 1u;
			nodes.push_back({*node, current.parent, current.depth});
			if (current.depth == std::numeric_limits<uint32_t>::max())
			{
				throw std::runtime_error(
					"renderer occurrence node depth capacity is exhausted");
			}
			for (auto child = assetNode.children.rbegin();
			     child != assetNode.children.rend(); ++child)
			{
				pending.push_back({*child, current.depth + 1u, *node});
			}
		}
		if (std::any_of(visited.begin(), visited.end(),
			[](uint8_t value) { return value == 0u; }))
		{
			throw std::runtime_error(
				"renderer occurrence topology omits a projected node");
		}

		if (generation.plan.instances.instances.size() >=
			static_cast<size_t>(std::numeric_limits<uint32_t>::max()))
		{
			throw std::runtime_error(
				"renderer occurrence slot capacity is exhausted");
		}
		std::vector<editor::RenderOccurrenceRecord> records;
		records.reserve(generation.plan.instances.instances.size());
		for (size_t index = 0u;
		     index < generation.plan.instances.instances.size(); ++index)
		{
			const SceneDrawInstance& instance =
				generation.plan.instances.instances[index];
			if (instance.nodeIndex >= visited.size() ||
				visited[instance.nodeIndex] == 0u ||
				instance.primitiveIndex >= generation.asset.primitives.size())
			{
				throw std::runtime_error(
					"drawable occurrence is outside the active scene topology");
			}
			const std::optional<editor::SceneId> instanceScene =
				editor::SceneId::from(editor::editorObjectId(instance.sceneSourceId));
			const std::optional<editor::NodeId> node =
				editor::NodeId::from(editor::editorObjectId(instance.nodeSourceId));
			const std::optional<editor::PrimitiveId> primitive =
				editor::PrimitiveId::from(editor::editorObjectId(instance.sourceId));
			if (!instanceScene || !node || !primitive || *instanceScene != *scene)
			{
				throw std::runtime_error(
					"drawable occurrence stable identity is invalid");
			}
			const ScenePrimitive& assetPrimitive =
				generation.asset.primitives[instance.primitiveIndex];
			const SceneNode& assetNode = generation.asset.nodes[instance.nodeIndex];
			records.push_back({
				.id = {static_cast<uint32_t>(index + 1u), idGeneration},
				.key = {*instanceScene, *node, *primitive,
				        instance.instanceOrdinal},
				.visible = assetPrimitive.effectiveVisible &&
				           assetNode.effectiveVisible,
			});
		}

		const editor::EditorSceneFence occurrenceFence{
			.authority = rendererFence.authority,
			.documentRevision = rendererFence.appliedDocumentRevision,
			.projectionRevision = rendererFence.mappingEpoch,
			.scene = *scene,
			.sceneEpoch = pickingSceneEpoch,
			.deviceGeneration = rendererFence.device.generation,
		};
		editor::SceneRenderOccurrenceMappingCreateResult created =
			editor::SceneRenderOccurrenceMapping::create(
				occurrenceFence, rendererFence.mappingEpoch,
				std::move(nodes), std::move(records));
		if (!created.succeeded())
		{
			throw std::runtime_error(created.message.empty()
				? "renderer occurrence snapshot failed validation"
				: std::string{created.message});
		}
		generation.occurrenceSnapshot = std::move(created.snapshot);
		state.occurrenceSnapshot = generation.occurrenceSnapshot;

		for (size_t commandIndex = 0u;
		     commandIndex < generation.plan.drawCommands.size(); ++commandIndex)
		{
			const DrawCommandBuildPlan& draw =
				generation.plan.drawCommands[commandIndex];
			if (commandIndex >= state.upload.drawCommandToDrawRecord.size())
			{
				throw std::runtime_error(
					"draw occurrence sidecar index is out of bounds");
			}
			const uint32_t drawRecordIndex =
				state.upload.drawCommandToDrawRecord[commandIndex];
			if (drawRecordIndex >= state.upload.drawRecords.size())
			{
				throw std::runtime_error(
					"draw occurrence has no renderer draw record");
			}
			const auto drawScene = editor::SceneId::from(
				editor::editorObjectId(draw.sceneSourceId));
			const auto drawNode = editor::NodeId::from(
				editor::editorObjectId(draw.nodeSourceId));
			const auto drawPrimitive = editor::PrimitiveId::from(
				editor::editorObjectId(draw.sourceId));
			if (!drawScene || !drawNode || !drawPrimitive)
			{
				throw std::runtime_error(
					"draw occurrence sidecar identity is invalid");
			}
			const editor::PrimitiveOccurrenceKey key{
				*drawScene, *drawNode, *drawPrimitive, draw.instanceOrdinal};
			const std::optional<editor::RenderOccurrenceId> occurrence =
				generation.occurrenceSnapshot->occurrence(key);
			if (!occurrence)
			{
				throw std::runtime_error(
					"draw occurrence is absent from the sealed snapshot");
			}
			const std::optional<editor::FramebufferPickToken> token =
				generation.occurrenceSnapshot->framebufferToken(*occurrence);
			if (!token)
			{
				throw std::runtime_error(
					"draw occurrence has no framebuffer token");
			}
			SceneUploadResult::SceneDrawRecord& record =
				state.upload.drawRecords[drawRecordIndex];
			record.occurrence = *occurrence;
			record.pickToken = *token;
		}
	}

	void GPUDrivenSceneTransactionBridge::applyCpuChanges(
		ConcreteGeneration& generation,
		const editor::SceneChangeSet& changes) const
	{
		for (const editor::SceneFieldChange& change : changes.canonicalChanges)
		{
			if (!change.afterValue)
			{
				continue;
			}
			const editor::RendererSceneMappingEntry* entry =
				generation.mapping.find(change.target);
			if (entry == nullptr)
			{
				throw std::runtime_error("candidate change target has no mapping entry");
			}
			const uint32_t index = entry->projection.sceneAssetIndex;
			if (const auto* transform =
					std::get_if<editor::SceneNodeTransformValue>(&*change.afterValue))
			{
				const glm::mat4 matrix = transformMatrix(*transform);
				if (change.field == editor::SceneField::SceneRootTransform)
				{
					generation.asset.sceneRootTransform.matrix = matrix;
				}
				else if (index < generation.asset.nodes.size())
				{
					SceneNode& node = generation.asset.nodes[index];
					if (const auto* trs = std::get_if<editor::SceneTrsValue>(&transform->value))
					{
						node.translation = glm::vec3(
							static_cast<float>(trs->translation[0]),
							static_cast<float>(trs->translation[1]),
							static_cast<float>(trs->translation[2]));
						node.rotation = glm::quat(
							static_cast<float>(trs->rotation[3]),
							static_cast<float>(trs->rotation[0]),
							static_cast<float>(trs->rotation[1]),
							static_cast<float>(trs->rotation[2]));
						node.scale = glm::vec3(
							static_cast<float>(trs->scale[0]),
							static_cast<float>(trs->scale[1]),
							static_cast<float>(trs->scale[2]));
					}
					node.localTransform = matrix;
				}
				std::vector<glm::mat4> worldTransforms =
					TransformSystem::buildWorldTransforms(makeSceneAssetView(generation.asset));
				const auto applyRootTransform =
					[&](const auto& self, uint32_t nodeIndex,
					    const glm::mat4& rootTransform) -> void
					{
						if (nodeIndex >= generation.asset.nodes.size() ||
							nodeIndex >= worldTransforms.size()) return;
						worldTransforms[nodeIndex] =
							rootTransform * worldTransforms[nodeIndex];
						for (uint32_t child : generation.asset.nodes[nodeIndex].children)
						{
							self(self, child, rootTransform);
						}
					};
				for (size_t rootIndex = 0u;
				     rootIndex < generation.asset.rootNodes.size(); ++rootIndex)
				{
					const bool applies =
						rootIndex >= generation.asset.sceneRootTransformApplyToRoot.size() ||
						generation.asset.sceneRootTransformApplyToRoot[rootIndex] != 0u;
					if (applies)
					{
						applyRootTransform(applyRootTransform,
						                   generation.asset.rootNodes[rootIndex],
						                   generation.asset.sceneRootTransform.matrix);
					}
				}
				generation.plan.transforms.worldTransforms = worldTransforms;
				for (uint32_t nodeIndex = 0u;
				     nodeIndex < generation.asset.nodes.size() &&
				     nodeIndex < worldTransforms.size(); ++nodeIndex)
				{
					generation.asset.nodes[nodeIndex].worldTransform =
						worldTransforms[nodeIndex];
				}
				for (SceneDrawInstance& instance : generation.plan.instances.instances)
				{
					if (instance.nodeIndex < worldTransforms.size())
					{
						instance.worldTransform = worldTransforms[instance.nodeIndex];
					}
				}
				generation.plan.cullRecords = TransformSystem::buildCullRecords(
					makeSceneAssetView(generation.asset), generation.plan.instances);
				for (InstanceCullRecord& cull : generation.plan.cullRecords)
				{
					if (cull.instanceIndex < generation.plan.instances.instances.size())
					{
						const SceneDrawInstance& instance =
							generation.plan.instances.instances[cull.instanceIndex];
						cull.sourceId = instance.sourceId;
						cull.nodeSourceId = instance.nodeSourceId;
					}
				}
			}
			else if (const auto* visibility =
					std::get_if<editor::SceneVisibilityValue>(&*change.afterValue))
			{
				if (entry->projection.kind == editor::EditorObjectKind::node &&
					index < generation.asset.nodes.size())
				{
					generation.asset.nodes[index].localVisible = visibility->visible;
					std::vector<uint8_t> resolved(generation.asset.nodes.size(), 0u);
					const auto resolveVisibility = [&](const auto& self, uint32_t nodeIndex) -> bool
					{
						if (nodeIndex >= generation.asset.nodes.size()) return false;
						SceneNode& node = generation.asset.nodes[nodeIndex];
						if (resolved[nodeIndex] != 0u) return node.effectiveVisible;
						const bool parentVisible = node.parent < 0
							? true : self(self, static_cast<uint32_t>(node.parent));
						node.effectiveVisible = parentVisible && node.localVisible;
						resolved[nodeIndex] = 1u;
						return node.effectiveVisible;
					};
					for (uint32_t nodeIndex = 0u;
					     nodeIndex < generation.asset.nodes.size(); ++nodeIndex)
					{
						(void)resolveVisibility(resolveVisibility, nodeIndex);
					}
					for (SceneMesh& mesh : generation.asset.meshes)
					{
						mesh.effectiveVisible = false;
					}
					for (const SceneNode& node : generation.asset.nodes)
					{
						for (uint32_t meshIndex : node.meshRefs)
						{
							if (meshIndex < generation.asset.meshes.size())
							{
								generation.asset.meshes[meshIndex].effectiveVisible =
									generation.asset.meshes[meshIndex].effectiveVisible ||
									node.effectiveVisible;
							}
						}
					}
					for (ScenePrimitive& primitive : generation.asset.primitives)
					{
						primitive.effectiveVisible =
							primitive.localVisible &&
							primitive.nodeIndex < generation.asset.nodes.size() &&
							generation.asset.nodes[primitive.nodeIndex].effectiveVisible;
					}
				}
			}
			else if (const auto* parameters =
					std::get_if<editor::SceneMaterialParametersValue>(&*change.afterValue))
			{
				if (index >= generation.asset.materials.size())
				{
					throw std::runtime_error("material candidate index is out of bounds");
				}
				SceneMaterial& material = generation.asset.materials[index];
				material.baseColorFactor = glm::vec4(
					static_cast<float>(parameters->baseColorFactor[0]),
					static_cast<float>(parameters->baseColorFactor[1]),
					static_cast<float>(parameters->baseColorFactor[2]),
					static_cast<float>(parameters->baseColorFactor[3]));
				material.metallicFactor = static_cast<float>(parameters->metallicFactor);
				material.roughnessFactor = static_cast<float>(parameters->roughnessFactor);
				material.emissiveFactor = glm::vec3(
					static_cast<float>(parameters->emissiveFactor[0]),
					static_cast<float>(parameters->emissiveFactor[1]),
					static_cast<float>(parameters->emissiveFactor[2]));
				material.alphaCutoff = static_cast<float>(parameters->alphaCutoff);
				material.alphaMode = static_cast<int32_t>(parameters->alphaMode);
				material.doubleSided = parameters->doubleSided;
				for (MaterialCreatePlan& candidate : generation.plan.materials)
				{
					if (candidate.materialIndex != index) continue;
					candidate.baseColorFactor = material.baseColorFactor;
					candidate.metallicFactor = material.metallicFactor;
					candidate.roughnessFactor = material.roughnessFactor;
					candidate.emissiveFactor = material.emissiveFactor;
					candidate.alphaCutoff = material.alphaCutoff;
					candidate.alphaMode = material.alphaMode;
					candidate.doubleSided = material.doubleSided;
				}
				for (DrawCommandBuildPlan& draw : generation.plan.drawCommands)
				{
					if (draw.materialIndex != index) continue;
					draw.bucket = material.alphaMode == shaderio::LAlphaBlend
						? SceneDrawBucket::Transparent
						: (material.alphaMode == shaderio::LAlphaMask
							? SceneDrawBucket::AlphaMask : SceneDrawBucket::Opaque);
				}
				if (generation.deviceRecords != nullptr)
				{
					const MaterialHandle handle{
						entry->rendererHandle.index, entry->rendererHandle.generation};
					for (auto& candidate : generation.deviceRecords->materials)
					{
						if (candidate.handle == handle)
						{
							candidate.record.baseColorFactor = material.baseColorFactor;
							candidate.record.metallicFactor = material.metallicFactor;
							candidate.record.roughnessFactor = material.roughnessFactor;
							candidate.record.emissiveFactor = material.emissiveFactor;
							candidate.record.alphaCutoff = material.alphaCutoff;
							candidate.record.alphaMode = material.alphaMode;
							candidate.record.doubleSided = material.doubleSided;
						}
					}
				}
			}
			else if (const auto* binding =
					std::get_if<editor::SceneTextureBindingValue>(&*change.afterValue))
			{
				if (index >= generation.asset.materials.size())
				{
					throw std::runtime_error("texture-binding material index is out of bounds");
				}
				int32_t textureIndex = -1;
				TextureHandle textureHandle{};
				if (binding->texture)
				{
					const auto* textureEntry = generation.mapping.find(*binding->texture);
					if (textureEntry == nullptr ||
						textureEntry->rendererHandle.kind != editor::RendererObjectKind::Texture ||
						textureEntry->projection.kind != editor::EditorObjectKind::texture)
					{
						throw std::runtime_error("texture binding references no live texture handle");
					}
					const uint32_t selectedCoordinate =
						textureEntry->projection.sceneAssetIndexFor(binding->semantic);
					if (selectedCoordinate >= generation.asset.textures.size() ||
						selectedCoordinate >
							static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
					{
						throw std::runtime_error(
							"semantic texture coordinate is out of bounds");
					}
					textureIndex = static_cast<int32_t>(selectedCoordinate);
					const editor::RendererSceneMappingEntry* imageEntry =
						mappingEntryForProjection(
							generation.mapping, editor::RendererObjectKind::Texture,
							editor::EditorObjectKind::image,
							selectedCoordinate);
					const editor::RendererObjectHandle& selectedHandle =
						imageEntry != nullptr ? imageEntry->rendererHandle
						                      : textureEntry->rendererHandle;
					textureHandle = {selectedHandle.index, selectedHandle.generation};
				}
				SceneMaterial& material = generation.asset.materials[index];
				MaterialCreatePlan* materialPlan = nullptr;
				for (MaterialCreatePlan& candidate : generation.plan.materials)
				{
					if (candidate.materialIndex == index)
					{
						materialPlan = &candidate;
						break;
					}
				}
				DescriptorUpdatePlan* descriptorPlan = nullptr;
				for (DescriptorUpdatePlan& candidate : generation.plan.descriptorUpdates)
				{
					if (candidate.materialIndex == index)
					{
						descriptorPlan = &candidate;
						break;
					}
				}
				for (auto& candidate : generation.deviceRecords->materials)
				{
					if (candidate.handle.index != entry->rendererHandle.index ||
						candidate.handle.generation != entry->rendererHandle.generation)
					{
						continue;
					}
					switch (binding->semantic)
					{
					case editor::SceneTextureSemantic::BaseColor:
						material.baseColorTexture = textureIndex;
						if (materialPlan != nullptr) materialPlan->baseColorTexture = textureIndex;
						if (descriptorPlan != nullptr) descriptorPlan->textureIndices[0] = textureIndex;
						candidate.record.baseColorTexture = textureHandle;
						candidate.record.sampledTexture = textureHandle;
						break;
					case editor::SceneTextureSemantic::MetallicRoughness:
						material.metallicRoughnessTexture = textureIndex;
						if (materialPlan != nullptr) materialPlan->metallicRoughnessTexture = textureIndex;
						if (descriptorPlan != nullptr) descriptorPlan->textureIndices[2] = textureIndex;
						candidate.record.metallicRoughnessTexture = textureHandle;
						break;
					case editor::SceneTextureSemantic::Normal:
						material.normalTexture = textureIndex;
						if (materialPlan != nullptr) materialPlan->normalTexture = textureIndex;
						if (descriptorPlan != nullptr) descriptorPlan->textureIndices[1] = textureIndex;
						candidate.record.normalTexture = textureHandle;
						break;
					case editor::SceneTextureSemantic::Occlusion:
						material.occlusionTexture = textureIndex;
						if (materialPlan != nullptr) materialPlan->occlusionTexture = textureIndex;
						if (descriptorPlan != nullptr) descriptorPlan->textureIndices[3] = textureIndex;
						candidate.record.occlusionTexture = textureHandle;
						break;
					case editor::SceneTextureSemantic::Emissive:
						material.emissiveTexture = textureIndex;
						if (materialPlan != nullptr) materialPlan->emissiveTexture = textureIndex;
						if (descriptorPlan != nullptr) descriptorPlan->textureIndices[4] = textureIndex;
						candidate.record.emissiveTexture = textureHandle;
						break;
					}
				}
			}
			else if (const auto* binding =
					std::get_if<editor::ScenePrimitiveMaterialBindingValue>(&*change.afterValue))
			{
				if (index >= generation.asset.primitives.size())
				{
					throw std::runtime_error("primitive binding index is out of bounds");
				}
				int32_t materialIndex = -1;
				if (binding->material)
				{
					const auto* materialEntry = generation.mapping.find(*binding->material);
					if (materialEntry == nullptr ||
						materialEntry->rendererHandle.kind != editor::RendererObjectKind::Material)
					{
						throw std::runtime_error("primitive binding references no live material handle");
					}
					materialIndex = static_cast<int32_t>(materialEntry->projection.sceneAssetIndex);
				}
				bool updatedOccurrence = false;
				for (SceneDrawInstance& instance : generation.plan.instances.instances)
				{
					if (instance.sourceId != change.target)
					{
						continue;
					}
					if (instance.primitiveIndex >= generation.asset.primitives.size())
					{
						throw std::runtime_error(
							"primitive binding occurrence index is out of bounds");
					}
					updatedOccurrence = true;
					generation.asset.primitives[instance.primitiveIndex].materialIndex =
						materialIndex;
					instance.materialIndex = materialIndex >= 0
						? static_cast<uint32_t>(materialIndex) : UINT32_MAX;
					for (DrawCommandBuildPlan& draw : generation.plan.drawCommands)
					{
						if (draw.instanceIndex != instance.instanceIndex) continue;
						draw.materialIndex = instance.materialIndex;
						if (materialIndex >= 0 &&
							static_cast<size_t>(materialIndex) < generation.asset.materials.size())
						{
							const int32_t alphaMode = generation.asset.materials[
								static_cast<size_t>(materialIndex)].alphaMode;
							draw.bucket = alphaMode == shaderio::LAlphaBlend
								? SceneDrawBucket::Transparent
								: (alphaMode == shaderio::LAlphaMask
									? SceneDrawBucket::AlphaMask : SceneDrawBucket::Opaque);
						}
					}
				}
				if (!updatedOccurrence)
				{
					generation.asset.primitives[index].materialIndex = materialIndex;
				}
			}
			else if (const auto* camera =
					std::get_if<editor::SceneCameraValue>(&*change.afterValue))
			{
				if (index >= generation.asset.cameras.size())
				{
					throw std::runtime_error("camera candidate index is out of bounds");
				}
				SceneCamera& runtime = generation.asset.cameras[index];
				runtime.type = camera->projection == editor::SceneCameraProjection::Perspective
					? demo::SceneCameraType::perspective
					: demo::SceneCameraType::orthographic;
				runtime.verticalFieldOfViewRadians = static_cast<float>(camera->yfov);
				runtime.nearPlane = static_cast<float>(camera->znear);
				runtime.farPlane = static_cast<float>(camera->zfar);
				runtime.aspectRatio = static_cast<float>(camera->aspectRatio);
				runtime.horizontalMagnification = static_cast<float>(camera->xmag);
				runtime.verticalMagnification = static_cast<float>(camera->ymag);
			}
			else if (const auto* light =
					std::get_if<editor::SceneLightValue>(&*change.afterValue))
			{
				if (index >= generation.asset.lights.size())
				{
					throw std::runtime_error("light candidate index is out of bounds");
				}
				SceneLight& runtime = generation.asset.lights[index];
				switch (light->type)
				{
				case editor::SceneLightType::Directional:
					runtime.type = demo::SceneLightType::directional;
					break;
				case editor::SceneLightType::Point:
					runtime.type = demo::SceneLightType::point;
					break;
				case editor::SceneLightType::Spot:
					runtime.type = demo::SceneLightType::spot;
					break;
				}
				runtime.color = glm::vec3(
					static_cast<float>(light->color[0]),
					static_cast<float>(light->color[1]),
					static_cast<float>(light->color[2]));
				runtime.intensity = static_cast<float>(light->intensity);
				runtime.range = static_cast<float>(light->range);
				runtime.innerConeAngle = static_cast<float>(light->innerConeAngle);
				runtime.outerConeAngle = static_cast<float>(light->outerConeAngle);
			}
			else if (const auto* attachment =
					std::get_if<editor::SceneObjectAttachmentValue>(&*change.afterValue))
			{
				const bool cameraAttachment =
					change.field == editor::SceneField::CameraAttachment;
				const bool lightAttachment =
					change.field == editor::SceneField::LightAttachment;
				if (!cameraAttachment && !lightAttachment)
				{
					continue;
				}

				int32_t nodeIndex = -1;
				if (attachment->node)
				{
					const editor::RendererSceneMappingEntry* nodeEntry =
						generation.mapping.find(*attachment->node);
					if (nodeEntry == nullptr ||
						nodeEntry->projection.kind != editor::EditorObjectKind::node ||
						nodeEntry->projection.sceneAssetIndex >= generation.asset.nodes.size() ||
						nodeEntry->projection.sceneAssetIndex >
							static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
					{
						throw std::runtime_error(
							"attachment candidate node has no valid projection coordinate");
					}
					nodeIndex = static_cast<int32_t>(
						nodeEntry->projection.sceneAssetIndex);
				}

				if (cameraAttachment)
				{
					if (index >= generation.asset.cameras.size())
					{
						throw std::runtime_error("camera candidate index is out of bounds");
					}
					generation.asset.cameras[index].nodeIndex = nodeIndex;
				}
				else
				{
					if (index >= generation.asset.lights.size())
					{
						throw std::runtime_error("light candidate index is out of bounds");
					}
					generation.asset.lights[index].nodeIndex = nodeIndex;
				}
			}
		}
		rebuildRendererState(generation);
	}

	rhi::RHIResult
	GPUDrivenSceneTransactionBridge::prepareRendererStateForPublication() noexcept
	{
		if (m_candidateConcrete == nullptr)
		{
			return rhi::RHIResult::fail(
				rhi::RHIErrorCode::invalidState,
				"scene candidate has no private renderer state");
		}
		try
		{
			rebuildRendererState(*m_candidateConcrete);
			auto& state = *m_candidateConcrete->rendererState;
			state.generation = m_candidateConcrete->generation;
			state.descriptorGeneration =
				m_candidateConcrete->descriptorGeneration;
			state.objectBufferAddress = {};
			state.cullBufferAddress = {};
			state.objectBuffer = {};
			state.cullBuffer = {};
			state.registry = nullptr;
			state.overlayObjects.clear();
			state.registryUpdates.clear();
			if (m_candidateConcrete->resources != nullptr &&
				m_candidateConcrete->resources->registry != nullptr)
			{
				GPUSceneRegistry& registry =
					*m_candidateConcrete->resources->registry;
				state.registry = &registry;
				for (const ConcreteObjectRecord& object :
				     m_candidateConcrete->objects)
				{
					if (!registry.isLiveObject({
						object.handle.index, object.handle.generation}))
					{
						return rhi::RHIResult::fail(
							rhi::RHIErrorCode::invalidHandle,
							"candidate renderer state references a stale registry handle");
					}
				}
				state.objectBufferAddress = registry.getBufferAddress();
				state.cullBufferAddress = registry.getCullBufferAddress();
				state.objectBuffer = registry.getBufferHandle();
				state.cullBuffer = registry.getCullBufferHandle();
			}
			// The snapshot owns the asset, so the renderer can rebuild the global meshlet
			// buffers when this generation becomes current. Without these the cluster draw
			// path never engages and every draw stays object-level.
			state.meshletSourceAsset = &m_candidateConcrete->asset;
			state.meshletObjectTransforms.reserve(m_candidateConcrete->objects.size());
			for (const ConcreteObjectRecord& object : m_candidateConcrete->objects)
			{
				state.meshletObjectTransforms.push_back(object.registration.transform);
			}
			state.meshletsRequested =
				m_candidateConcrete->asset.meshletPayloads.size() == m_candidateConcrete->asset.meshes.size()
				&& !m_candidateConcrete->asset.meshletPayloads.empty();
			state.overlayObjects.reserve(m_candidateConcrete->objects.size());
			if (!m_pendingFullSnapshot)
			{
				state.registryUpdates.reserve(m_candidateConcrete->objects.size());
			}
			for (const ConcreteObjectRecord& object :
			     m_candidateConcrete->objects)
			{
				state.overlayObjects.push_back(shaderio::GPUCullObject{
					.sphereCenterRadius = object.registration.boundsSphere,
					.indexCount = object.registration.visible
						? object.registration.indexCount : 0u,
					.firstIndex = object.registration.firstIndex,
					.vertexOffset = object.registration.vertexOffset,
					.flags = object.registration.flags,
				});
				if (std::getenv("MGIP_PUBLISH_TRACE") != nullptr
				    && state.overlayObjects.size() <= 4u)
				{
					const shaderio::GPUCullObject& o = state.overlayObjects.back();
					const glm::mat4& xf = object.registration.transform;
					LOGI("[PublishTrace] object[%zu] xform row0=(%.2f,%.2f,%.2f,%.2f) "
					     "row1=(%.2f,%.2f,%.2f,%.2f) row2=(%.2f,%.2f,%.2f,%.2f) row3=(%.2f,%.2f,%.2f,%.2f)",
					     state.overlayObjects.size() - 1u,
					     xf[0][0], xf[0][1], xf[0][2], xf[0][3],
					     xf[1][0], xf[1][1], xf[1][2], xf[1][3],
					     xf[2][0], xf[2][1], xf[2][2], xf[2][3],
					     xf[3][0], xf[3][1], xf[3][2], xf[3][3]);
					LOGI("[PublishTrace] object[%zu] visible=%d indexCount=%u firstIndex=%u vertexOffset=%d "
					     "sphere=(%.2f,%.2f,%.2f) r=%.2f flags=%u",
					     state.overlayObjects.size() - 1u, object.registration.visible ? 1 : 0,
					     o.indexCount, o.firstIndex, o.vertexOffset,
					     o.sphereCenterRadius.x, o.sphereCenterRadius.y, o.sphereCenterRadius.z,
					     o.sphereCenterRadius.w, o.flags);
				}
				if (!m_pendingFullSnapshot)
				{
					state.registryUpdates.push_back({
						.handle = {object.handle.index, object.handle.generation},
						.transform = object.registration.transform,
						.boundsSphere = object.registration.boundsSphere,
						.visible = object.registration.visible,
						.materialIndex = object.registration.materialIndex,
						.flags = object.registration.flags,
					});
				}
			}
			return rhi::RHIResult::ok();
		}
		catch (const std::bad_alloc&)
		{
			return rhi::RHIResult::fail(
				rhi::RHIErrorCode::outOfMemory,
				"private renderer-state publication allocation failed");
		}
		catch (const std::exception& exception)
		{
			return rhi::RHIResult::fail(
				rhi::RHIErrorCode::invalidState, exception.what());
		}
	}

	rhi::RHIResult GPUDrivenSceneTransactionBridge::allocateCandidateResources(
		std::vector<editor::SceneJournalResource>& createdResources) noexcept
	{
		createdResources.clear();
		if (!m_pendingFullSnapshot || m_candidateConcrete == nullptr ||
			!m_owner.m_renderer.sceneTransactionDeviceInitialized())
		{
			return rhi::RHIResult::ok();
		}

		try
		{
			const TransactionTexturePlanValidation textureValidation =
				validateTransactionTextureUploadPlans(
					m_candidateConcrete->asset,
					m_candidateConcrete->plan,
					&m_owner.m_renderer.getRHIDevice());
			if (!textureValidation.valid())
			{
				return rhi::RHIResult::fail(
					rhi::RHIErrorCode::invalidArgument,
					"private texture upload footprint changed after preflight");
			}
			auto resources = std::make_shared<ResourceSet>();
			resources->device = &m_owner.m_renderer.getRHIDevice();
			resources->deviceRecords = m_candidateConcrete->deviceRecords;
			resources->deviceRecords->frameUse =
				std::make_shared<RenderDevice::SceneTransactionResources::FrameUseState>();
			if (rhi::Queue* graphics = resources->device->getQueue(
					rhi::QueueClass::graphics))
			{
				resources->deviceRecords->frameUse->queue = graphics->identity();
			}
			m_candidateConcrete->resources = resources;
			const auto publishOwned = [&]()
			{
				createdResources.clear();
				createdResources.reserve(resources->owned.size());
				for (const OwnedResource& owned : resources->owned)
				{
					createdResources.push_back(owned.journal);
					m_resourceOwners[owned.journal.diagnosticId.value] = resources;
				}
			};

			if (consumeFailure(SceneTransactionFailurePoint::resourceAllocation))
			{
				const rhi::BufferHandle probe = resources->device->createBuffer(rhi::BufferDesc{
					.size = 16u,
					.usage = rhi::BufferUsageFlags::transferSrc,
					.memoryUsage = rhi::MemoryUsage::cpuToGpu,
					.debugName = "SceneTransaction.injectedAllocationProbe",
				});
				appendOwnedResource(*resources, resourceHandle(probe));
				publishOwned();
				return rhi::RHIResult::fail(
					rhi::RHIErrorCode::outOfMemory,
					"injected private scene allocation failure after one resource");
			}

			for (size_t meshIndex = 0u;
			     meshIndex < m_candidateConcrete->plan.meshes.size(); ++meshIndex)
			{
				const MeshUploadPlan& mesh = m_candidateConcrete->plan.meshes[meshIndex];
				if (mesh.vertexByteSize == 0u || mesh.indexByteSize == 0u)
				{
					continue;
				}
				const rhi::BufferHandle vertex = resources->device->createBuffer(rhi::BufferDesc{
					.size = mesh.vertexByteSize,
					.usage = rhi::BufferUsageFlags::vertex |
					         rhi::BufferUsageFlags::transferSrc |
					         rhi::BufferUsageFlags::transferDst |
					         rhi::BufferUsageFlags::shaderDeviceAddress,
					.memoryUsage = rhi::MemoryUsage::gpuOnly,
					.allowGpuAddress = true,
					.debugName = "SceneTransaction.meshVertex",
				});
				appendOwnedResource(*resources, resourceHandle(vertex));
				const rhi::BufferHandle index = resources->device->createBuffer(rhi::BufferDesc{
					.size = mesh.indexByteSize,
					.usage = rhi::BufferUsageFlags::index |
					         rhi::BufferUsageFlags::transferSrc |
					         rhi::BufferUsageFlags::transferDst,
					.memoryUsage = rhi::MemoryUsage::gpuOnly,
					.debugName = "SceneTransaction.meshIndex",
				});
				appendOwnedResource(*resources, resourceHandle(index));

				const uint64_t stagingBytes = mesh.vertexByteSize + mesh.indexByteSize;
				const rhi::BufferHandle staging = resources->device->createBuffer(rhi::BufferDesc{
					.size = stagingBytes,
					.usage = rhi::BufferUsageFlags::transferSrc,
					.memoryUsage = rhi::MemoryUsage::cpuToGpu,
					.debugName = "SceneTransaction.meshStaging",
				});
				appendOwnedResource(*resources, resourceHandle(staging));
				void* mapped = resources->device->mapBuffer(staging);
				if (mapped == nullptr)
				{
					publishOwned();
					return rhi::RHIResult::fail(
						rhi::RHIErrorCode::outOfMemory,
						"private mesh staging buffer could not be mapped");
				}
				std::memcpy(mapped,
				            m_candidateConcrete->asset.vertexPayload.data() + mesh.vertexSrcOffset,
				            static_cast<size_t>(mesh.vertexByteSize));
				std::memcpy(static_cast<std::byte*>(mapped) + mesh.vertexByteSize,
				            m_candidateConcrete->asset.indexPayload.data() + mesh.indexSrcOffset,
				            static_cast<size_t>(mesh.indexByteSize));
				resources->device->unmapBuffer(staging);
				resources->bufferCopies.push_back({staging, 0u, vertex, 0u, mesh.vertexByteSize});
				resources->bufferCopies.push_back(
					{staging, mesh.vertexByteSize, index, 0u, mesh.indexByteSize});
				resources->bufferBeginBarriers.push_back({
					.buffer = vertex,
					.before = rhi::ResourceState::Undefined,
					.after = rhi::ResourceState::TransferDst,
					.size = mesh.vertexByteSize,
				});
				resources->bufferBeginBarriers.push_back({
					.buffer = index,
					.before = rhi::ResourceState::Undefined,
					.after = rhi::ResourceState::TransferDst,
					.size = mesh.indexByteSize,
				});
				resources->bufferEndBarriers.push_back({
					.buffer = vertex,
					.before = rhi::ResourceState::TransferDst,
					.after = rhi::ResourceState::General,
					.size = mesh.vertexByteSize,
				});
				resources->bufferEndBarriers.push_back({
					.buffer = index,
					.before = rhi::ResourceState::TransferDst,
					.after = rhi::ResourceState::General,
					.size = mesh.indexByteSize,
				});
				if (meshIndex < resources->deviceRecords->meshes.size())
				{
					auto& record = resources->deviceRecords->meshes[meshIndex].record;
					record.vertexBuffer = vertex;
					record.indexBuffer = index;
				}
			}

			std::vector<uint8_t> textureRecordAssignmentPriorities(
				resources->deviceRecords->textures.size(), 0u);
			for (const TextureUploadPlan& texturePlan : m_candidateConcrete->plan.textures)
			{
				const uint8_t* source = m_candidateConcrete->asset.texturePayload.data() +
					texturePlan.payloadSrcOffset;
				size_t sourceSize = static_cast<size_t>(texturePlan.payloadByteSize);
				rhi::TextureFormat format = texturePlan.format;
				uint32_t width = texturePlan.width;
				uint32_t height = texturePlan.height;
				uint32_t mipLevels = std::max(texturePlan.mipLevels, 1u);
				Ktx2Loader::Ktx2Texture ktx;
				if (texturePlan.payloadKind == TexturePayloadKind::Ktx2Container)
				{
					Ktx2Loader loader;
					if (!loader.loadFromMemory(source, sourceSize, ktx) ||
						!resources->device->isFormatSupported(
							ktx.format, rhi::FormatFeatureFlag::sampledImage))
					{
						publishOwned();
						return rhi::RHIResult::fail(
							rhi::RHIErrorCode::unsupported,
							"private KTX2 candidate format is invalid or unsupported");
					}
					source = ktx.data.data();
					sourceSize = ktx.data.size();
					format = ktx.format;
					width = ktx.width;
					height = ktx.height;
					mipLevels = std::max(ktx.mipLevels, 1u);
				}

				const rhi::TextureHandle texture = resources->device->createTexture(rhi::TextureDesc{
					.dimension = rhi::TextureDimension::e2D,
					.format = format,
					.usage = rhi::TextureUsageFlags::sampled |
					         rhi::TextureUsageFlags::transferDst,
					.extent = {width, height, 1u},
					.mipLevels = mipLevels,
					.arrayLayers = 1u,
					.debugName = "SceneTransaction.texture",
				});
				appendOwnedResource(*resources, resourceHandle(texture));
				const rhi::TextureViewHandle view = resources->device->createTextureView(
					rhi::TextureViewCreateDesc{
						.image = texture,
						.format = format,
						.viewType = rhi::ImageViewType::e2D,
						.aspect = rhi::TextureAspect::color,
						.levelCount = mipLevels,
						.layerCount = 1u,
						.debugName = "SceneTransaction.textureView",
					});
				appendOwnedResource(*resources, resourceHandle(view));
				const rhi::BufferHandle staging = resources->device->createBuffer(rhi::BufferDesc{
					.size = sourceSize,
					.usage = rhi::BufferUsageFlags::transferSrc,
					.memoryUsage = rhi::MemoryUsage::cpuToGpu,
					.debugName = "SceneTransaction.textureStaging",
				});
				appendOwnedResource(*resources, resourceHandle(staging));
				void* mapped = resources->device->mapBuffer(staging);
				if (mapped == nullptr)
				{
					publishOwned();
					return rhi::RHIResult::fail(
						rhi::RHIErrorCode::outOfMemory,
						"private texture staging buffer could not be mapped");
				}
				std::memcpy(mapped, source, sourceSize);
				resources->device->unmapBuffer(staging);
				const rhi::TextureSubresourceRange range{
					.aspect = rhi::TextureAspect::color,
					.levelCount = mipLevels,
					.layerCount = 1u,
				};
				resources->textureBeginBarriers.push_back({
					.texture = texture,
					.before = rhi::ResourceState::Undefined,
					.after = rhi::ResourceState::TransferDst,
					.range = range,
				});
				resources->textureEndBarriers.push_back({
					.texture = texture,
					.before = rhi::ResourceState::TransferDst,
					.after = rhi::ResourceState::ShaderRead,
					.range = range,
				});
				if (texturePlan.payloadKind == TexturePayloadKind::Ktx2Container)
				{
					for (uint32_t mip = 0u; mip < mipLevels; ++mip)
					{
						resources->textureCopies.push_back({rhi::BufferTextureCopyDesc{
							.buffer = staging,
							.bufferOffset = ktx.mipOffsets[mip],
							.texture = texture,
							.aspect = rhi::TextureAspect::color,
							.mipLevel = mip,
							.layerCount = 1u,
							.width = textureUploadMipExtent(width, mip),
							.height = textureUploadMipExtent(height, mip),
							.depth = 1u,
						}});
					}
				}
				else
				{
					resources->textureCopies.push_back({rhi::BufferTextureCopyDesc{
						.buffer = staging,
						.texture = texture,
						.aspect = rhi::TextureAspect::color,
						.layerCount = 1u,
						.width = width,
						.height = height,
						.depth = 1u,
					}});
				}

				for (size_t textureRecordIndex = 0u;
				     textureRecordIndex < resources->deviceRecords->textures.size();
				     ++textureRecordIndex)
				{
					auto& textureRecord =
						resources->deviceRecords->textures[textureRecordIndex];
					const auto mappingEntry = std::find_if(
						m_candidateConcrete->mapping.entries().begin(),
						m_candidateConcrete->mapping.entries().end(),
						[&](const editor::RendererSceneMappingEntry& entry)
						{
							return entry.rendererHandle.kind == editor::RendererObjectKind::Texture &&
							       entry.rendererHandle.index == textureRecord.handle.index &&
							       entry.rendererHandle.generation == textureRecord.handle.generation;
						});
					if (mappingEntry == m_candidateConcrete->mapping.entries().end())
					{
						continue;
					}
					uint8_t assignmentPriority = 0u;
					if (mappingEntry->projection.kind == editor::EditorObjectKind::image &&
						mappingEntry->projection.sceneAssetIndex == texturePlan.textureIndex)
					{
						assignmentPriority = 4u;
					}
					else if (mappingEntry->projection.kind == editor::EditorObjectKind::texture)
					{
						if (mappingEntry->projection.colorSceneAssetIndex ==
							texturePlan.textureIndex)
						{
							assignmentPriority = 3u;
						}
						else if (mappingEntry->projection.linearSceneAssetIndex ==
							texturePlan.textureIndex)
						{
							assignmentPriority = 2u;
						}
						else if (mappingEntry->projection.sceneAssetIndex ==
								texturePlan.textureIndex &&
							(mappingEntry->projection.colorSceneAssetIndex ==
								std::numeric_limits<uint32_t>::max() ||
							 mappingEntry->projection.linearSceneAssetIndex ==
								std::numeric_limits<uint32_t>::max()))
						{
							assignmentPriority = 1u;
						}
					}
					if (assignmentPriority == 0u ||
						assignmentPriority <=
							textureRecordAssignmentPriorities[textureRecordIndex])
					{
						continue;
					}
					textureRecordAssignmentPriorities[textureRecordIndex] =
						assignmentPriority;
					textureRecord.record.hot.runtimeKind =
						MaterialResources::TextureRuntimeKind::materialSampled;
					textureRecord.record.hot.sampledViewHandle = view;
					textureRecord.record.cold.ownedTexture = texture;
					textureRecord.record.cold.ownedTextureView = view;
					textureRecord.record.cold.sourceExtent = {width, height};
					textureRecord.record.cold.mipLevels = mipLevels;
				}
			}

			resources->registry = std::make_unique<GPUSceneRegistry>();
			resources->registry->init(resources->device, m_owner.getFrameSlotCount());
			for (const ConcreteObjectRecord& object : m_candidateConcrete->objects)
			{
				if (object.handle.index > kMaxReasonableGPUDrivenObjectCount ||
					!resources->registry->registerObjectAt(
						GPUSceneObjectHandle{object.handle.index, object.handle.generation},
						object.registration))
				{
					publishOwned();
					return rhi::RHIResult::fail(
						rhi::RHIErrorCode::invalidHandle,
						"candidate registry handle is invalid or duplicated");
				}
			}
			resources->registry->prepareGpuStorage();
			resources->registry->prepareUpdates(static_cast<uint32_t>(
				m_candidateConcrete->objects.size()));
			for (rhi::ResourceHandle handle : resources->registry->ownedResourceHandles())
			{
				appendOwnedResource(*resources, handle, true);
			}

				if (!resources->deviceRecords->materials.empty() ||
					!resources->deviceRecords->textures.empty())
				{
					// A normally initialized renderer owns one shared material sampler and
					// argument table. Borrow those handles so overlapping transaction
					// generations do not consume another D3D12 sampler-heap descriptor.
					// Headless/injected transaction devices intentionally skip RenderDevice::init;
					// in that mode create equivalent private bindings and retire them with the
					// candidate generation.
					resources->deviceRecords->sampler =
						m_owner.m_renderer.materialSampler();
					if (resources->deviceRecords->sampler.isNull())
					{
						resources->deviceRecords->sampler = resources->device->createSampler(
							rhi::SamplerDesc{
								.magFilter = rhi::Filter::linear,
								.minFilter = rhi::Filter::linear,
								.mipmapMode = rhi::MipmapMode::linear,
								.addressModeU = rhi::AddressMode::repeat,
								.addressModeV = rhi::AddressMode::repeat,
								.addressModeW = rhi::AddressMode::repeat,
								.debugName = "SceneTransaction.materialSampler",
							});
						appendOwnedResource(
							*resources, resourceHandle(resources->deviceRecords->sampler));
					}

					const rhi::ArgumentTableHandle rendererMaterialTable =
						m_owner.m_renderer.getGraphicsMaterialArgumentTable();
					if (!rendererMaterialTable.isNull())
					{
						resources->deviceRecords->descriptorLayout =
							resources->device->getArgumentTableLayout(rendererMaterialTable);
						if (!resources->deviceRecords->descriptorLayout.isValid())
						{
							publishOwned();
							return rhi::RHIResult::fail(
								rhi::RHIErrorCode::invalidState,
								"renderer material argument layout is unavailable");
						}
					}
					else
					{
						const uint32_t descriptorCount = static_cast<uint32_t>(std::max(
							std::size_t{1u}, resources->deviceRecords->textures.size()));
						const rhi::ArgumentBinding binding{
							.binding = kMaterialBindlessTexturesIndex,
							.type = rhi::ArgumentType::combinedImageSampler,
							.visibility = rhi::ShaderStage::allGraphics,
							.arrayCount = descriptorCount,
							.bindless = true,
							.dynamicOffset = false,
						};
						resources->deviceRecords->descriptorLayout =
							resources->device->createArgumentLayout(
								rhi::ArgumentLayoutDesc{
									.bindings = std::span<const rhi::ArgumentBinding>{&binding, 1u},
									.debugName = "SceneTransaction.materialLayout",
								});
						appendOwnedResource(
							*resources, resourceHandle(resources->deviceRecords->descriptorLayout));
					}
					resources->deviceRecords->descriptorTable =
						resources->device->createArgumentTable(rhi::ArgumentTableCreateDesc{
							.layout = resources->deviceRecords->descriptorLayout,
							.lifetime = rhi::ArgumentTableLifetime::persistent,
							.debugName = "SceneTransaction.materialTable",
						});
					appendOwnedResource(
						*resources, resourceHandle(resources->deviceRecords->descriptorTable));
					resources->deviceRecords->descriptorGeneration = 1u;
				}

			publishOwned();
			return rhi::RHIResult::ok();
		}
		catch (const std::bad_alloc&)
		{
			if (m_candidateConcrete->resources != nullptr)
			{
				for (const OwnedResource& owned : m_candidateConcrete->resources->owned)
				{
					createdResources.push_back(owned.journal);
					m_resourceOwners[owned.journal.diagnosticId.value] =
						m_candidateConcrete->resources;
				}
			}
			return rhi::RHIResult::fail(
				rhi::RHIErrorCode::outOfMemory,
				"private scene resource allocation exhausted memory");
		}
		catch (const std::exception& exception)
		{
			if (m_candidateConcrete->resources != nullptr)
			{
				for (const OwnedResource& owned : m_candidateConcrete->resources->owned)
				{
					createdResources.push_back(owned.journal);
					m_resourceOwners[owned.journal.diagnosticId.value] =
						m_candidateConcrete->resources;
				}
			}
			return rhi::RHIResult::fail(
				rhi::RHIErrorCode::invalidState, exception.what());
		}
	}

	std::shared_ptr<GPUDrivenSceneTransactionBridge::ResourceSet>
	GPUDrivenSceneTransactionBridge::resourceSetFor(
		std::span<const editor::SceneJournalResource> resources) const noexcept
	{
		std::shared_ptr<ResourceSet> result;
		for (const editor::SceneJournalResource& resource : resources)
		{
			const auto found = m_resourceOwners.find(resource.diagnosticId.value);
			if (found == m_resourceOwners.end()) return nullptr;
			std::shared_ptr<ResourceSet> owner = found->second;
			if (owner == nullptr) return nullptr;
			const bool exact = std::any_of(
				owner->owned.begin(), owner->owned.end(),
				[&](const OwnedResource& candidate)
				{
					return candidate.journal == resource && !candidate.destroyed;
				});
			if (!exact || (result != nullptr && result != owner)) return nullptr;
			result = std::move(owner);
		}
		return result;
	}

	rhi::RHIResult GPUDrivenSceneTransactionBridge::destroyResourceSet(
		const std::shared_ptr<ResourceSet>& resources) noexcept
	{
		if (resources == nullptr || resources->destroyed)
		{
			return rhi::RHIResult::ok();
		}
		try
		{
			if (resources->registry != nullptr)
			{
				resources->registry->deinit();
				resources->registry.reset();
				for (OwnedResource& owned : resources->owned)
				{
					if (owned.registryOwned)
					{
						owned.destroyed = true;
						m_resourceOwners.erase(owned.journal.diagnosticId.value);
					}
				}
			}
			for (auto iterator = resources->owned.rbegin();
			     iterator != resources->owned.rend(); ++iterator)
			{
				OwnedResource& owned = *iterator;
				if (owned.destroyed) continue;
				const rhi::ResourceHandle handle = owned.journal.handle;
				switch (handle.kind)
				{
				case rhi::ResourceKind::Buffer:
					resources->device->destroyBuffer({handle.index, handle.generation});
					break;
				case rhi::ResourceKind::Texture:
					resources->device->destroyTexture({handle.index, handle.generation});
					break;
				case rhi::ResourceKind::TextureView:
					resources->device->destroyTextureView(
						rhi::TextureViewHandle{{handle.index, handle.generation}});
					break;
				case rhi::ResourceKind::Sampler:
					resources->device->destroySampler({handle.index, handle.generation});
					break;
				case rhi::ResourceKind::ArgumentLayout:
					resources->device->destroyArgumentLayout({handle.index, handle.generation});
					break;
				case rhi::ResourceKind::ArgumentTable:
					resources->device->destroyArgumentTable({handle.index, handle.generation});
					break;
				default:
					return rhi::RHIResult::fail(
						rhi::RHIErrorCode::invalidHandle,
						"private scene owns an unsupported RHI resource kind");
				}
				owned.destroyed = true;
				m_resourceOwners.erase(owned.journal.diagnosticId.value);
			}
			resources->commandBuffers.clear();
			resources->commandAllocator.reset();
			resources->destroyed = true;
			return rhi::RHIResult::ok();
		}
		catch (const std::exception& exception)
		{
			return rhi::RHIResult::fail(rhi::RHIErrorCode::deviceLost,
			                           exception.what());
		}
	}

	bool GPUDrivenSceneTransactionBridge::retirementComplete(
		const RetirementRecord& retirement) const noexcept
	{
		if (!retirement.committed || retirement.resources == nullptr)
		{
			return false;
		}
		if (retirement.resources->deviceRecords != nullptr)
		{
			// A renderer-state lease or RenderDevice lookup still holds the concrete
			// generation. Destruction waits until only the retirement owner remains.
			if (retirement.resources->deviceRecords.use_count() > 1u) return false;
			const auto& frameUse = retirement.resources->deviceRecords->frameUse;
			if (frameUse != nullptr &&
				frameUse->recordingCount.load(std::memory_order_acquire) != 0u)
			{
				return false;
			}
		}
		const auto queueFor = [&](rhi::QueueIdentity identity) noexcept -> rhi::Queue*
		{
			for (const auto& [candidateIdentity, candidateQueue] :
			     retirement.resources->submittedQueues)
			{
				if (candidateIdentity == identity) return candidateQueue;
			}
			if (retirement.resources->device == nullptr) return nullptr;
			constexpr std::array queueClasses{
				rhi::QueueClass::graphics,
				rhi::QueueClass::compute,
				rhi::QueueClass::transfer,
			};
			for (const rhi::QueueClass queueClass : queueClasses)
			{
				rhi::Queue* candidate =
					retirement.resources->device->getQueue(queueClass);
				if (candidate != nullptr && candidate->identity() == identity)
				{
					return candidate;
				}
			}
			return nullptr;
		};
		for (const rhi::SubmissionToken token : retirement.dependencies)
		{
			if (!token.isValid()) return false;
			rhi::Queue* queue = queueFor(token.queue);
			if (queue == nullptr || !queue->isComplete(token)) return false;
		}
		if (retirement.resources->deviceRecords != nullptr)
		{
			const auto& frameUse = retirement.resources->deviceRecords->frameUse;
			const uint64_t value = frameUse != nullptr
				? frameUse->latestSubmissionValue.load(std::memory_order_acquire) : 0u;
			if (value != 0u)
			{
				const rhi::SubmissionToken token{frameUse->queue, value};
				rhi::Queue* queue = token.isValid() ? queueFor(token.queue) : nullptr;
				if (queue == nullptr || !queue->isComplete(token)) return false;
			}
		}
		return true;
	}

	uint64_t GPUDrivenSceneTransactionBridge::drainRetirements() noexcept
	{
		uint64_t destroyed = 0u;
		for (auto iterator = m_retirements.begin(); iterator != m_retirements.end();)
		{
			if (!retirementComplete(*iterator))
			{
				++iterator;
				continue;
			}
			const uint64_t count = iterator->resources != nullptr
				? iterator->resources->owned.size() : 0u;
			if (!destroyResourceSet(iterator->resources).succeeded())
			{
				++iterator;
				continue;
			}
			destroyed += count;
			iterator = m_retirements.erase(iterator);
		}
		for (auto iterator = m_retirementReservations.begin();
		     iterator != m_retirementReservations.end();)
		{
			if (!retirementComplete(iterator->second))
			{
				++iterator;
				continue;
			}
			const uint64_t count = iterator->second.resources != nullptr
				? iterator->second.resources->owned.size() : 0u;
			if (!destroyResourceSet(iterator->second.resources).succeeded())
			{
				++iterator;
				continue;
			}
			destroyed += count;
			iterator = m_retirementReservations.erase(iterator);
		}
		m_eventuallyDestroyedResourceCount += destroyed;
		if (destroyed > 0u && m_counters != nullptr)
		{
			editor::SceneDeltaCounterSnapshot after = m_counters->snapshot();
			after.resourcesPhysicallyDestroyed += destroyed;
			after.retirementBacklog = after.retirementBacklog > destroyed
				? after.retirementBacklog - destroyed : 0u;
			m_counters->commit(after);
		}
		return destroyed;
	}
#endif

	void GPUDrivenRenderer::SceneResourceBinding::create(rhi::Device& device, rhi::CommandBuffer& cmd,
	                                                     const SceneCreateParams& params)
	{
		if (m_owner == nullptr)
		{
			return;
		}
		const std::vector<rhi::TextureFormat> colorFormats(params.color.begin(), params.color.end());
		m_owner->m_sceneResources.init(device, cmd, SceneResources::CreateInfo{
			.size = params.size,
			.color = colorFormats,
			.depth = params.depth,
			.linearSampler = params.linearSampler,
			.imguiRenderer = nullptr,
			.renderScale = params.renderScale,
		});
	}

	void GPUDrivenRenderer::SceneResourceBinding::update(rhi::CommandBuffer& cmd, rhi::Extent2D size,
	                                                     float renderScale)
	{
		if (m_owner != nullptr)
		{
			m_owner->m_sceneResources.update(cmd, size, renderScale);
		}
	}

	void GPUDrivenRenderer::SceneResourceBinding::destroy()
	{
		if (m_owner != nullptr)
		{
			m_owner->m_sceneResources.deinit();
		}
	}

	SceneTargetView GPUDrivenRenderer::SceneResourceBinding::getTargetView() const
	{
		SceneTargetView view{};
		if (m_owner == nullptr)
		{
			return view;
		}
		const SceneResources& scene = m_owner->m_sceneResources;
		const rhi::Extent2D size = scene.getSize();
		if (size.width == 0u || size.height == 0u)
		{
			return view;
		}
		view.displayExtent = size;
		view.renderExtent = scene.getRenderExtent();
		view.renderScale = scene.getRenderScale();
		for (uint32_t index = 0; index < view.colorImages.size(); ++index)
		{
			view.colorImages[index] = scene.getColorImage(index);
			view.colorViews[index] = scene.getColorImageView(index);
			view.colorFormats[index] = scene.getColorFormat(index);
		}
		view.depthImage = scene.getDepthImage();
		view.depthView = scene.getDepthImageView();
		view.depthFormat = scene.getDepthFormat();
		view.shadowMapImage = scene.getShadowMapImage();
		view.shadowMapView = scene.getShadowMapView();
		view.shadowMapExtent = scene.getShadowMapExtent();
		view.depthPyramidImage = scene.getDepthPyramidImage();
		view.depthPyramidExtent = scene.getDepthPyramidExtent();
		view.depthPyramidMipCount = scene.getDepthPyramidMipCount();
		view.depthPyramidMipViews.resize(view.depthPyramidMipCount);
		for (uint32_t mip = 0; mip < view.depthPyramidMipCount; ++mip)
		{
			view.depthPyramidMipViews[mip] = scene.getDepthPyramidMipView(mip);
		}
		view.outputImage = scene.getOutputTextureImage();
		view.outputView = scene.getOutputTextureView();
		view.outputFormat = scene.getOutputTextureFormat();
		view.outputEstimatedBytes = scene.getOutputTextureEstimatedBytes();
		view.sceneColorHdrImage = scene.getSceneColorHdrImage();
		view.sceneColorHdrView = scene.getSceneColorHdrView();
		view.sceneColorHdrFormat = scene.getSceneColorHdrFormat();
		view.sceneColorHdrEstimatedBytes = scene.getSceneColorHdrEstimatedBytes();
		view.bloomHalfImage = scene.getBloomHalfImage();
		view.bloomHalfView = scene.getBloomHalfView();
		view.bloomHalfExtent = scene.getBloomHalfExtent();
		view.bloomQuarterImage = scene.getBloomQuarterImage();
		view.bloomQuarterView = scene.getBloomQuarterView();
		view.bloomQuarterExtent = scene.getBloomQuarterExtent();
		view.bloomEighthImage = scene.getBloomEighthImage();
		view.bloomEighthView = scene.getBloomEighthView();
		view.bloomEighthExtent = scene.getBloomEighthExtent();
		view.bloomSixteenthImage = scene.getBloomSixteenthImage();
		view.bloomSixteenthView = scene.getBloomSixteenthView();
		view.bloomSixteenthExtent = scene.getBloomSixteenthExtent();
		view.bloomThirtySecondImage = scene.getBloomThirtySecondImage();
		view.bloomThirtySecondView = scene.getBloomThirtySecondView();
		view.bloomThirtySecondExtent = scene.getBloomThirtySecondExtent();
		view.bloomUpsampleSixteenthImage = scene.getBloomUpsampleSixteenthImage();
		view.bloomUpsampleSixteenthView = scene.getBloomUpsampleSixteenthView();
		view.bloomUpsampleSixteenthExtent = scene.getBloomUpsampleSixteenthExtent();
		view.bloomUpsampleEighthImage = scene.getBloomUpsampleEighthImage();
		view.bloomUpsampleEighthView = scene.getBloomUpsampleEighthView();
		view.bloomUpsampleEighthExtent = scene.getBloomUpsampleEighthExtent();
		view.bloomUpsampleQuarterImage = scene.getBloomUpsampleQuarterImage();
		view.bloomUpsampleQuarterView = scene.getBloomUpsampleQuarterView();
		view.bloomUpsampleQuarterExtent = scene.getBloomUpsampleQuarterExtent();
		view.bloomOutputImage = scene.getBloomOutputImage();
		view.bloomOutputView = scene.getBloomOutputView();
		view.bloomOutputExtent = scene.getBloomOutputExtent();
		view.bloomEstimatedBytes = scene.getBloomEstimatedBytes();
		view.colorGradingLutImage = scene.getColorGradingLutImage();
		view.colorGradingLutView = scene.getColorGradingLutView();
		view.colorGradingLutExtent = scene.getColorGradingLutExtent();
		view.velocityImage = scene.getVelocityImage();
		view.velocityView = scene.getVelocityView();
		view.velocityFormat = scene.getVelocityFormat();
		view.velocityEstimatedBytes = scene.getVelocityEstimatedBytes();
		view.sceneColorHistoryImages[0] = scene.getSceneColorHistoryImage(0);
		view.sceneColorHistoryImages[1] = scene.getSceneColorHistoryImage(1);
		view.sceneColorHistoryViews[0] = scene.getSceneColorHistoryView(0);
		view.sceneColorHistoryViews[1] = scene.getSceneColorHistoryView(1);
		view.sceneColorHistoryEstimatedBytes = scene.getSceneColorHistoryEstimatedBytes();
		return view;
	}

	void GPUDrivenRenderer::MeshResourceBindingAdapter::init(
		rhi::Device* device, const upload::StaticBufferUploadPolicy& policy)
	{
		if (m_owner != nullptr)
		{
			m_owner->m_geometryModule.sceneMeshPool.init(device, policy);
		}
	}

	void GPUDrivenRenderer::MeshResourceBindingAdapter::deinit()
	{
		if (m_owner != nullptr)
		{
			m_owner->m_geometryModule.sceneMeshPool.deinit();
		}
	}

	const MeshRecord* GPUDrivenRenderer::MeshResourceBindingAdapter::tryGet(MeshHandle handle) const
	{
		return m_owner != nullptr ? m_owner->m_geometryModule.sceneMeshPool.tryGet(handle) : nullptr;
	}

	uint64_t GPUDrivenRenderer::MeshResourceBindingAdapter::nextRetirementId() const noexcept
	{
		return m_owner != nullptr ? m_owner->m_geometryModule.sceneMeshPool.nextRetirementId() : 0u;
	}

	void GPUDrivenRenderer::MeshResourceBindingAdapter::markUploadSubmitted(
		uint64_t firstId, rhi::SubmissionToken token)
	{
		if (m_owner != nullptr)
		{
			m_owner->m_geometryModule.sceneMeshPool.markUploadSubmitted(firstId, token);
		}
	}

	void GPUDrivenRenderer::MeshResourceBindingAdapter::collectCompletedUploads()
	{
		if (m_owner != nullptr)
		{
			m_owner->m_geometryModule.sceneMeshPool.collectCompletedUploads();
		}
	}

	void GPUDrivenRenderer::MeshResourceBindingAdapter::reserve(
		uint64_t additionalVertexBytes, uint64_t additionalIndexBytes, rhi::CommandBuffer& cmd)
	{
		if (m_owner != nullptr)
		{
			m_owner->m_geometryModule.sceneMeshPool.reserve(additionalVertexBytes, additionalIndexBytes, cmd);
		}
	}

	MeshHandle GPUDrivenRenderer::MeshResourceBindingAdapter::uploadMesh(
		const GltfMeshData& meshData, rhi::CommandBuffer& cmd, BatchUploadContext* batchUpload)
	{
		return m_owner != nullptr
			       ? m_owner->m_geometryModule.sceneMeshPool.uploadMesh(meshData, cmd, batchUpload)
			       : kNullMeshHandle;
	}

	MeshHandle GPUDrivenRenderer::MeshResourceBindingAdapter::uploadMesh(
		const SceneMeshData& meshData, rhi::CommandBuffer& cmd, BatchUploadContext* batchUpload)
	{
		return m_owner != nullptr
			       ? m_owner->m_geometryModule.sceneMeshPool.uploadMesh(meshData, cmd, batchUpload)
			       : kNullMeshHandle;
	}

	void GPUDrivenRenderer::MeshResourceBindingAdapter::setMeshAlphaMode(
		MeshHandle handle, int32_t alphaMode, float alphaCutoff)
	{
		if (m_owner != nullptr)
		{
			m_owner->m_geometryModule.sceneMeshPool.setMeshAlphaMode(handle, alphaMode, alphaCutoff);
		}
	}

	void GPUDrivenRenderer::MeshResourceBindingAdapter::setMeshMaterialData(
		MeshHandle handle,
		const glm::vec4& baseColorFactor,
		int32_t baseColorTextureIndex,
		int32_t normalTextureIndex,
		int32_t metallicRoughnessTextureIndex,
		int32_t occlusionTextureIndex,
		int32_t emissiveTextureIndex,
		float metallicFactor,
		float roughnessFactor,
		float normalScale,
		float occlusionStrength,
		const glm::vec4& emissiveFactor,
		int32_t materialWorkflow)
	{
		if (m_owner != nullptr)
		{
			m_owner->m_geometryModule.sceneMeshPool.setMeshMaterialData(
				handle, baseColorFactor, baseColorTextureIndex, normalTextureIndex,
				metallicRoughnessTextureIndex, occlusionTextureIndex, emissiveTextureIndex,
				metallicFactor, roughnessFactor, normalScale, occlusionStrength, emissiveFactor,
				materialWorkflow);
		}
	}

	void GPUDrivenRenderer::MeshResourceBindingAdapter::deferStagingBuffer(
		rhi::BufferHandle buffer, uint64_t bytes)
	{
		if (m_owner != nullptr)
		{
			m_owner->m_geometryModule.sceneMeshPool.deferStagingBuffer(buffer, bytes);
		}
	}

	void GPUDrivenRenderer::MeshResourceBindingAdapter::destroyMesh(MeshHandle handle)
	{
		if (m_owner != nullptr)
		{
			m_owner->m_geometryModule.sceneMeshPool.destroyMesh(handle);
		}
	}

	void GPUDrivenRenderer::MeshResourceBindingAdapter::updateTransform(
		MeshHandle handle, const glm::mat4& transform)
	{
		if (m_owner != nullptr)
		{
			m_owner->m_geometryModule.sceneMeshPool.updateTransform(handle, transform);
		}
	}

	void GPUDrivenRenderer::LightResourceBindingAdapter::init(rhi::Device& device,
	                                                          const LightCreateParams& params)
	{
		if (m_owner == nullptr)
		{
			return;
		}
		m_owner->m_lightingModule.sceneLightResources.init(device, LightResources::CreateInfo{
			.maxPointLights = params.maxPointLights,
			.maxSpotLights = params.maxSpotLights,
			.frameCount = params.frameCount,
		});
	}

	void GPUDrivenRenderer::LightResourceBindingAdapter::deinit()
	{
		if (m_owner != nullptr)
		{
			m_owner->m_lightingModule.sceneLightResources.deinit();
		}
	}

	void GPUDrivenRenderer::LightResourceBindingAdapter::updatePointLights(
		uint32_t frameIndex, const std::vector<shaderio::LightData>& lights)
	{
		if (m_owner != nullptr)
		{
			m_owner->m_lightingModule.sceneLightResources.updatePointLights(frameIndex, lights);
		}
	}

	void GPUDrivenRenderer::LightResourceBindingAdapter::updateSpotLights(
		uint32_t frameIndex, const std::vector<shaderio::LightData>& lights)
	{
		if (m_owner != nullptr)
		{
			m_owner->m_lightingModule.sceneLightResources.updateSpotLights(frameIndex, lights);
		}
	}

	void GPUDrivenRenderer::LightResourceBindingAdapter::updateCoarseCullingUniforms(
		uint32_t frameIndex, const shaderio::LightCoarseCullingUniforms& uniforms)
	{
		if (m_owner != nullptr)
		{
			m_owner->m_lightingModule.sceneLightResources.updateCoarseCullingUniforms(frameIndex, uniforms);
		}
	}

	rhi::BufferHandle GPUDrivenRenderer::LightResourceBindingAdapter::getPointLightBuffer(
		uint32_t frameIndex) const
	{
		return m_owner != nullptr
			       ? m_owner->m_lightingModule.sceneLightResources.getPointLightBuffer(frameIndex)
			       : rhi::BufferHandle{};
	}

	rhi::BufferHandle GPUDrivenRenderer::LightResourceBindingAdapter::getSpotLightBuffer(
		uint32_t frameIndex) const
	{
		return m_owner != nullptr
			       ? m_owner->m_lightingModule.sceneLightResources.getSpotLightBuffer(frameIndex)
			       : rhi::BufferHandle{};
	}

	rhi::BufferHandle GPUDrivenRenderer::LightResourceBindingAdapter::getPointCoarseBoundsBuffer(
		uint32_t frameIndex) const
	{
		return m_owner != nullptr
			       ? m_owner->m_lightingModule.sceneLightResources.getPointCoarseBoundsBuffer(frameIndex)
			       : rhi::BufferHandle{};
	}

	rhi::BufferHandle GPUDrivenRenderer::LightResourceBindingAdapter::getSpotCoarseBoundsBuffer(
		uint32_t frameIndex) const
	{
		return m_owner != nullptr
			       ? m_owner->m_lightingModule.sceneLightResources.getSpotCoarseBoundsBuffer(frameIndex)
			       : rhi::BufferHandle{};
	}

	rhi::BufferHandle GPUDrivenRenderer::LightResourceBindingAdapter::getCoarseCullingUniformBuffer(
		uint32_t frameIndex) const
	{
		return m_owner != nullptr
			       ? m_owner->m_lightingModule.sceneLightResources.getCoarseCullingUniformBuffer(frameIndex)
			       : rhi::BufferHandle{};
	}

	void GPUDrivenRenderer::installResourceBindings() noexcept
	{
		m_sceneResourceBinding.attach(*this);
		m_sceneMeshResourceBinding.attach(*this);
		m_sceneLightResourceBinding.attach(*this);
		m_renderer.setResourceBinding(RendererResourceBinding{
			.scene = &m_sceneResourceBinding,
			.mesh = &m_sceneMeshResourceBinding,
			.light = &m_sceneLightResourceBinding,
		});
	}

	GPUDrivenRenderer::GPUDrivenRenderer(rhi::BackendType backend, RendererProgram program)
		: m_program(program), m_useHybridGraph(program.type == RendererType::legacyGpuDriven), m_renderer(backend)
	{
		installResourceBindings();
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		m_editorRendererIdentity = {nextEditorRendererIdentityValue(), 1u};
		m_editorDeviceIdentity = {nextEditorRendererIdentityValue(), 1u};
#endif
	}

	GPUDrivenRenderer::GPUDrivenRenderer(
		std::unique_ptr<rhi::Device> sceneTransactionDevice)
		: m_renderer(std::move(sceneTransactionDevice))
	{
		installResourceBindings();
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		m_editorRendererIdentity = {nextEditorRendererIdentityValue(), 1u};
		m_editorDeviceIdentity = {nextEditorRendererIdentityValue(), 1u};
#endif
	}

	GPUDrivenRenderer::~GPUDrivenRenderer()
	{
		shutdownCSMShadowResources();
		m_renderer.clearResourceBinding();
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		m_sceneTransactionRendererStateLease.reset();
		m_sceneTransactionBridge.reset();
		m_sceneTransactionRendererState.store(nullptr, std::memory_order_release);
#endif
	}

#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
	RendererSceneTransactionInitializationResult
	GPUDrivenRenderer::initializeSceneTransactions(
		RendererSceneTransactionInitialState initialState) noexcept
	{
		try
		{
			if (m_sceneTransactionBridge != nullptr)
			{
				return m_sceneTransactionBridge->initialize(std::move(initialState));
			}
			auto candidateBridge =
				std::make_unique<GPUDrivenSceneTransactionBridge>(*this);
			RendererSceneTransactionInitializationResult result =
				candidateBridge->initialize(std::move(initialState));
			if (result.initialized)
			{
				m_sceneTransactionBridge = std::move(candidateBridge);
			}
			return result;
		}
		catch (const std::bad_alloc&)
		{
			return RendererSceneTransactionInitializationResult{
				.initialized = false,
				.error = editor::SceneApplyError::AllocationFailure,
				.message = "scene transaction bridge allocation failed",
			};
		}
	}

	void GPUDrivenRenderer::resetSceneTransactions() noexcept
	{
		if (m_sceneTransactionBridge != nullptr &&
			m_renderer.sceneTransactionDeviceInitialized())
		{
			// Reset is a full-scene lifecycle boundary, never an edit hot path.
			// Private generations may still be referenced by an in-flight frame.
			m_renderer.waitForIdle();
		}
		m_sceneTransactionRendererStateLease.reset();
		if (m_surfaceModule.depthPrepass != nullptr)
		{
			m_surfaceModule.depthPrepass->setView({});
		}
		if (m_surfaceModule.gbufferPass != nullptr)
		{
			m_surfaceModule.gbufferPass->setView({});
		}
		m_sceneTransactionBridge.reset();
		m_sceneTransactionRendererState.store(nullptr, std::memory_order_release);
		m_sceneTransactionRendererStateGeneration = 0u;
		m_sceneTransactionAppliedRegistryGeneration = 0u;
		if (m_sceneTransactionConcreteObjectGeneration ==
			std::numeric_limits<uint32_t>::max())
		{
			m_sceneTransactionConcreteObjectGeneration = 1u;
		}
		else
		{
			++m_sceneTransactionConcreteObjectGeneration;
		}
	}

	editor::SceneApplyResult GPUDrivenRenderer::applySceneChanges(
		const editor::ApplySceneChangeRequest& request) noexcept
	{
		if (m_sceneTransactionBridge != nullptr)
		{
			return m_sceneTransactionBridge->applySceneChanges(request);
		}
		editor::SceneApplyResult result;
		result.disposition = editor::SceneApplyDisposition::Rejected;
		result.error = editor::SceneApplyError::InvalidState;
		result.message = "scene transaction publisher is not initialized";
		result.canonicalIdentity = request.canonicalIdentity;
		result.canonicalDigest = request.changes.header.canonicalChangeSetDigest;
		result.rhiResult = rhi::RHIResult::ok();
		return result;
	}

	editor::SceneApplyResult GPUDrivenRenderer::applyFullSceneSnapshot(
		const ApplyFullSceneSnapshotRequest& request) noexcept
	{
		if (m_sceneTransactionBridge != nullptr)
		{
			return m_sceneTransactionBridge->applyFullSceneSnapshot(request);
		}
		return applySceneChanges(request.transaction);
	}

	RendererSceneStateSnapshot GPUDrivenRenderer::activeSceneState() const noexcept
	{
		return m_sceneTransactionBridge != nullptr
			? m_sceneTransactionBridge->state()
			: RendererSceneStateSnapshot{};
	}

	editor::SceneDeltaCounterSnapshot GPUDrivenRenderer::sceneDeltaCounters() const noexcept
	{
		return m_sceneTransactionBridge != nullptr
			? m_sceneTransactionBridge->counters()
			: editor::SceneDeltaCounterSnapshot{};
	}

	SceneTransactionConcreteStateSnapshot
	GPUDrivenRenderer::sceneTransactionConcreteState() const
	{
		return m_sceneTransactionBridge != nullptr
			? m_sceneTransactionBridge->concreteState()
			: SceneTransactionConcreteStateSnapshot{};
	}

	void GPUDrivenRenderer::setSceneTransactionFailurePoint(
		SceneTransactionFailurePoint point,
		uint32_t submissionIndex) noexcept
	{
		if (m_sceneTransactionBridge != nullptr)
		{
			m_sceneTransactionBridge->setFailurePoint(point, submissionIndex);
		}
	}

	uint64_t GPUDrivenRenderer::collectSceneTransactionGarbage() noexcept
	{
		return m_sceneTransactionBridge != nullptr
			? m_sceneTransactionBridge->collectGarbage()
			: 0u;
	}

	uint64_t GPUDrivenRenderer::sceneTransactionVisibleGeneration() const noexcept
	{
		return m_sceneTransactionBridge != nullptr
			? m_sceneTransactionBridge->visibleGeneration()
			: 0u;
	}
#endif

#if !defined(__ANDROID__)
	void GPUDrivenRenderer::initEditorPickingResources()
	{
		if (!m_renderer.hasRHIDevice())
		{
			return;
		}
		rhi::Device& device = getRHIDevice();
		m_editorPickingFormatsSupported =
			device.isFormatSupported(
				rhi::TextureFormat::r32Uint,
				rhi::FormatFeatureFlag::sampledImage |
					rhi::FormatFeatureFlag::colorAttachment) &&
			device.isFormatSupported(
				rhi::TextureFormat::d32Sfloat,
				rhi::FormatFeatureFlag::sampledImage |
					rhi::FormatFeatureFlag::depthStencilAttachment);
		m_editorPickingTickets.reserve(64u);
		m_retiredEditorPickingTickets.reserve(64u);
		m_unfencedEditorPickingTickets.reserve(64u);
		m_retiredEditorPickingTargets.reserve(8u);
		m_editorPickTablePool.reserve(64u);
		m_editorPickAvailableTables.reserve(64u);

		// The editor_highlight module puts every global in each entry-point
		// signature. With register() removed, Slang's dense Metal ABI is
		// mask->buffer 0, output->buffer 1, push->buffer 2, tokens->texture 0,
		// depth->texture 1. Reserve all four bindings (in binding order) so the
		// composed argument table reproduces those indices; the compute entry
		// point leaves the unused mask (buffer 0) unwritten.
		const std::array sampleBindings{
			rhi::ArgumentBinding{
				.binding = 0u,
				.type = rhi::ArgumentType::sampledTexture,
				.visibility = rhi::ShaderStage::compute,
			},
			rhi::ArgumentBinding{
				.binding = 1u,
				.type = rhi::ArgumentType::storageBuffer,
				.visibility = rhi::ShaderStage::compute,
			},
			rhi::ArgumentBinding{
				.binding = 2u,
				.type = rhi::ArgumentType::sampledTexture,
				.visibility = rhi::ShaderStage::compute,
			},
			rhi::ArgumentBinding{
				.binding = 3u,
				.type = rhi::ArgumentType::storageBuffer,
				.visibility = rhi::ShaderStage::compute,
			},
		};
		m_editorPickSampleLayout = device.createArgumentLayout({
			.bindings = sampleBindings,
			.debugName = "editor-pick-sample-layout",
		});
		// Same shared module ABI as the sample layout. The graphics entry points
		// only reference tokens (texture 0), mask (buffer 0) and push (buffer 2),
		// but depth/output bindings must still be reserved so push constants land
		// at buffer 2; they are left unwritten.
		const std::array highlightBindings{
			rhi::ArgumentBinding{
				.binding = 0u,
				.type = rhi::ArgumentType::sampledTexture,
				.visibility = rhi::ShaderStage::fragment,
			},
			rhi::ArgumentBinding{
				.binding = 1u,
				.type = rhi::ArgumentType::storageBuffer,
				.visibility = rhi::ShaderStage::fragment,
			},
			rhi::ArgumentBinding{
				.binding = 2u,
				.type = rhi::ArgumentType::sampledTexture,
				.visibility = rhi::ShaderStage::fragment,
			},
			rhi::ArgumentBinding{
				.binding = 3u,
				.type = rhi::ArgumentType::storageBuffer,
				.visibility = rhi::ShaderStage::fragment,
			},
		};
		m_editorHighlightLayout = device.createArgumentLayout({
			.bindings = highlightBindings,
			.debugName = "editor-highlight-layout",
		});
		if (!m_editorPickSampleLayout.isNull())
		{
			for (size_t index = 0u; index < 64u; ++index)
			{
				const rhi::ArgumentTableHandle table =
					device.createArgumentTable({
						.layout = m_editorPickSampleLayout,
						.lifetime = rhi::ArgumentTableLifetime::persistent,
						.debugName = "EditorPickSampleTicketPool",
					});
				if (table.isNull()) break;
				m_editorPickTablePool.push_back(table);
				m_editorPickAvailableTables.push_back(table);
			}
		}

#ifdef USE_SLANG
		m_editorPickingShaderLibrary = loadEmbeddedSpirvLibrary(
			device, editor_picking_slang, "editor-picking");
		m_editorHighlightShaderLibrary = loadEmbeddedSpirvLibrary(
			device, editor_highlight_slang, "editor-highlight");

		// The editor_picking module declares only drawData (set 2 binding 1); its
		// Metal ABI is camera->buffer 0, drawData->buffer 1. Build a matching lean
		// draw layout instead of reusing mdiDrawLayout (whose extra draw binding
		// shifts drawData to buffer 2 and leaves the picking shader's buffer 1
		// unset). On non-Metal backends mdiDrawLayout already contains only this
		// binding, so the layouts are equivalent there.
		const std::array pickingDrawBindings{
			rhi::ArgumentBinding{
				.binding = shaderio::LBindDrawModelMdi,
				.type = rhi::ArgumentType::storageBuffer,
				.visibility = rhi::ShaderStage::allGraphics,
			},
		};
		m_editorPickingDrawLayout = device.createArgumentLayout({
			.bindings = pickingDrawBindings,
			.debugName = "editor-picking-draw-layout",
		});

		const auto& mdiLayouts = m_surfaceModule.pipelines.mdiArgumentLayouts;
		const bool mdiLayoutsValid = std::all_of(
			mdiLayouts.begin(), mdiLayouts.end(),
			[](rhi::ArgumentLayoutHandle layout) { return !layout.isNull(); });
		if (mdiLayoutsValid && !m_editorPickingShaderLibrary.isNull() &&
			!m_editorPickingDrawLayout.isNull())
		{
			const std::array vertexBindings{
				rhi::VertexBindingDesc{
					.binding = 0u,
					.stride = kSceneUploadVertexStride,
					.inputRate = rhi::VertexInputRate::perVertex,
				},
			};
			const std::array vertexAttributes{
				rhi::VertexAttributeDesc{
					.location = shaderio::LVGltfPosition,
					.binding = 0u,
					.format = rhi::VertexFormat::r32g32b32Sfloat,
					.offset = 0u,
				},
				rhi::VertexAttributeDesc{
					.location = shaderio::LVGltfTexCoord,
					.binding = 0u,
					.format = rhi::VertexFormat::r32g32Sfloat,
					.offset = 24u,
				},
			};
			const std::array dynamicStates{
				rhi::DynamicState::viewport,
				rhi::DynamicState::scissor,
			};
			std::array shaderStages{
				rhi::ShaderEntry{
					.stage = rhi::ShaderStage::vertex,
					.library = m_editorPickingShaderLibrary,
					.entryPoint = "editorPickingVertexMain",
				},
				rhi::ShaderEntry{
					.stage = rhi::ShaderStage::fragment,
					.library = m_editorPickingShaderLibrary,
					.entryPoint = "editorPickingFragmentMain",
				},
			};
			const std::array colorFormats{rhi::TextureFormat::r32Uint};
			const std::array blendStates{
				rhi::BlendAttachmentState{
					.blendEnable = false,
					.colorWriteMask = rhi::ColorComponentFlags::r,
				},
			};
			const std::array rootBindings{
				rhi::RootBindingDesc{
					.slot = kPrimaryRootConstantsSlot,
					.kind = rhi::RootBindingKind::constants,
					.visibility = rhi::ShaderStage::allGraphics,
					.size = sizeof(EditorPickingShaderPushConstants),
					.alignment = alignof(EditorPickingShaderPushConstants),
					.debugName = "editor-picking-draw",
				},
			};
			const std::array pickingLayouts{
				mdiLayouts[0], mdiLayouts[1], m_editorPickingDrawLayout};
			const rhi::PipelineBindingSchemaStorage schema{
				pickingLayouts, rootBindings};
			rhi::GraphicsPipelineDesc desc{
				.shaderStages = shaderStages,
				.vertexInput = {vertexBindings, vertexAttributes},
				.rasterState = {
					.topology = rhi::PrimitiveTopology::triangleList,
					.cullMode = rhi::CullMode::back,
					.frontFace = rhi::FrontFace::counterClockwise,
					.sampleCount = rhi::SampleCount::count1,
				},
				.depthState = {true, true, rhi::CompareOp::greaterOrEqual},
				.blendStates = blendStates,
				.dynamicStates = dynamicStates,
				.renderingInfo = {
					.colorFormats = colorFormats,
					.depthFormat = rhi::TextureFormat::d32Sfloat,
				},
				.bindingSchema = schema.view(),
			};
			const rhi::SpecializationConstant alphaConstant{
				0u, 0u, sizeof(uint32_t),
				rhi::SpecializationConstantType::boolean};
			uint32_t alphaDisabled = 0u;
			shaderStages[1].specializationData = {
				std::as_bytes(std::span{&alphaDisabled, 1u})};
			shaderStages[1].specializationConstants =
				std::span{&alphaConstant, 1u};
			shaderStages[1].specializationVariant = 0x7101u;
			desc.specializationVariant = 0x7101u;
			m_editorPickingOpaquePipeline =
				device.createGraphicsPipeline(desc);
			uint32_t alphaEnabled = 1u;
			shaderStages[1].specializationData = {
				std::as_bytes(std::span{&alphaEnabled, 1u})};
			shaderStages[1].specializationVariant = 0x7102u;
			desc.specializationVariant = 0x7102u;
			m_editorPickingAlphaPipeline =
				device.createGraphicsPipeline(desc);
			desc.rasterState.cullMode = rhi::CullMode::none;
			shaderStages[1].specializationData = {
				std::as_bytes(std::span{&alphaDisabled, 1u})};
			shaderStages[1].specializationVariant = 0x7105u;
			desc.specializationVariant = 0x7105u;
			m_editorPickingOpaqueDoubleSidedPipeline =
				device.createGraphicsPipeline(desc);
			shaderStages[1].specializationData = {
				std::as_bytes(std::span{&alphaEnabled, 1u})};
			shaderStages[1].specializationVariant = 0x7106u;
			desc.specializationVariant = 0x7106u;
			m_editorPickingAlphaDoubleSidedPipeline =
				device.createGraphicsPipeline(desc);
		}

		if (!m_editorPickSampleLayout.isNull() &&
			!m_editorHighlightShaderLibrary.isNull())
		{
			const std::array layouts{m_editorPickSampleLayout};
			const std::array roots{
				rhi::RootBindingDesc{
					.slot = kPrimaryRootConstantsSlot,
					.kind = rhi::RootBindingKind::constants,
					.visibility = rhi::ShaderStage::compute,
					.size = sizeof(EditorHighlightShaderPushConstants),
					.alignment = alignof(EditorHighlightShaderPushConstants),
					.debugName = "editor-pick-sample",
				},
			};
			const rhi::PipelineBindingSchemaStorage schema{layouts, roots};
			m_editorPickSamplePipeline = device.createComputePipeline({
				.shaderStage = {
					.stage = rhi::ShaderStage::compute,
					.library = m_editorHighlightShaderLibrary,
					.entryPoint = "editorPickSampleMain",
				},
				.bindingSchema = schema.view(),
				.specializationVariant = 0x7103u,
			});
		}

		if (!m_editorHighlightLayout.isNull() &&
			!m_editorHighlightShaderLibrary.isNull())
		{
			const std::array layouts{m_editorHighlightLayout};
			const std::array roots{
				rhi::RootBindingDesc{
					.slot = kPrimaryRootConstantsSlot,
					.kind = rhi::RootBindingKind::constants,
					.visibility = rhi::ShaderStage::allGraphics,
					.size = sizeof(EditorHighlightShaderPushConstants),
					.alignment = alignof(EditorHighlightShaderPushConstants),
					.debugName = "editor-highlight",
				},
			};
			const rhi::PipelineBindingSchemaStorage schema{layouts, roots};
			const std::array stages{
				rhi::ShaderEntry{
					.stage = rhi::ShaderStage::vertex,
					.library = m_editorHighlightShaderLibrary,
					.entryPoint = "editorHighlightVertexMain",
				},
				rhi::ShaderEntry{
					.stage = rhi::ShaderStage::fragment,
					.library = m_editorHighlightShaderLibrary,
					.entryPoint = "editorHighlightFragmentMain",
				},
			};
			const std::array colorFormats{getOutputTextureFormat()};
			const std::array blendStates{
				rhi::BlendAttachmentState{
					.blendEnable = true,
					.srcColorBlendFactor = rhi::BlendFactor::srcAlpha,
					.dstColorBlendFactor = rhi::BlendFactor::oneMinusSrcAlpha,
					.colorBlendOp = rhi::BlendOp::add,
					.srcAlphaBlendFactor = rhi::BlendFactor::one,
					.dstAlphaBlendFactor = rhi::BlendFactor::oneMinusSrcAlpha,
					.alphaBlendOp = rhi::BlendOp::add,
					.colorWriteMask = rhi::ColorComponentFlags::all,
				},
			};
			const std::array dynamicStates{
				rhi::DynamicState::viewport,
				rhi::DynamicState::scissor,
			};
			m_editorHighlightPipeline = device.createGraphicsPipeline({
				.shaderStages = stages,
				.rasterState = {
					.topology = rhi::PrimitiveTopology::triangleList,
					.cullMode = rhi::CullMode::none,
					.frontFace = rhi::FrontFace::counterClockwise,
					.sampleCount = rhi::SampleCount::count1,
				},
				.depthState = {},
				.blendStates = blendStates,
				.dynamicStates = dynamicStates,
				.renderingInfo = {.colorFormats = colorFormats},
				.bindingSchema = schema.view(),
				.specializationVariant = 0x7104u,
			});
		}
#endif

		m_editorHighlightFrames.resize(getFrameSlotCount());
		for (EditorHighlightFrameResources& frame : m_editorHighlightFrames)
		{
			if (!m_editorHighlightLayout.isNull())
			{
				frame.argumentTable = device.createArgumentTable({
					.layout = m_editorHighlightLayout,
					.lifetime = rhi::ArgumentTableLifetime::persistent,
					.debugName = "editor-highlight-frame",
				});
			}
			if (!m_editorPickingDrawLayout.isNull())
			{
				frame.pickingDrawTable = device.createArgumentTable({
					.layout = m_editorPickingDrawLayout,
					.lifetime = rhi::ArgumentTableLifetime::persistent,
					.debugName = "editor-picking-draw-frame",
				});
			}
		}
	}

	void GPUDrivenRenderer::destroyEditorPickingTicketResources(
		EditorPickingTicketResources& resources) noexcept
	{
		if (!m_renderer.hasRHIDevice())
		{
			resources = {};
			return;
		}
		try
		{
			rhi::Device& device = getRHIDevice();
			if (!resources.argumentTable.isNull())
			{
				m_editorPickAvailableTables.push_back(resources.argumentTable);
				resources.argumentTable = {};
			}
			if (!resources.readbackBuffer.isNull())
				device.destroyBuffer(resources.readbackBuffer);
			if (!resources.sampleBuffer.isNull())
				device.destroyBuffer(resources.sampleBuffer);
			resources.commandBuffer.reset();
			resources.commandAllocator.reset();
			resources = {};
		}
		catch (...)
		{
			resources = {};
		}
	}

	void GPUDrivenRenderer::destroyEditorPickingTarget(
		EditorPickingGpuTarget& target) noexcept
	{
		if (!m_renderer.hasRHIDevice())
		{
			target = {};
			return;
		}
		try
		{
			rhi::Device& device = getRHIDevice();
			if (!target.depthView.isNull()) device.destroyTextureView(target.depthView);
			if (!target.tokenView.isNull()) device.destroyTextureView(target.tokenView);
			if (!target.depthTexture.isNull()) device.destroyTexture(target.depthTexture);
			if (!target.tokenTexture.isNull()) device.destroyTexture(target.tokenTexture);
			target = {};
		}
		catch (...)
		{
			target = {};
		}
	}

	void GPUDrivenRenderer::collectEditorPickingResources() noexcept
	{
		try
		{
		for (auto iterator = m_retiredEditorPickingTickets.begin();
		     iterator != m_retiredEditorPickingTickets.end();)
		{
			const bool complete = !iterator->submission.isValid() ||
				(iterator->queue != nullptr &&
				 iterator->queue->isComplete(iterator->submission));
			if (!complete)
			{
				++iterator;
				continue;
			}
			destroyEditorPickingTicketResources(*iterator);
			iterator = m_retiredEditorPickingTickets.erase(iterator);
		}
		for (auto iterator = m_retiredEditorPickingTargets.begin();
		     iterator != m_retiredEditorPickingTargets.end();)
		{
			const std::shared_ptr<EditorPickingGpuTarget>& target = *iterator;
			bool complete = target == nullptr || !target->lastRasterSubmission.isValid();
			if (!complete && target.use_count() == 1u)
			{
				rhi::Queue* queue = getRHIDevice().getQueue(rhi::QueueClass::graphics);
				complete = queue != nullptr &&
					queue->identity() == target->lastRasterSubmission.queue &&
					queue->isComplete(target->lastRasterSubmission);
			}
			if (target != nullptr && (target.use_count() != 1u || !complete))
			{
				++iterator;
				continue;
			}
			if (target != nullptr) destroyEditorPickingTarget(*target);
			iterator = m_retiredEditorPickingTargets.erase(iterator);
		}
		}
		catch (...)
		{
		}
	}

	void GPUDrivenRenderer::shutdownEditorPickingResources() noexcept
	{
		if (!m_renderer.hasRHIDevice())
		{
			return;
		}
		const std::lock_guard lock(m_editorPickingMutex);
		m_editorPickingPublishedFrame.reset();
		m_editorPickingRecordedFrame.reset();
		m_editorHighlightState.reset();
		for (EditorPickingTicketResources& ticket : m_editorPickingTickets)
			destroyEditorPickingTicketResources(ticket);
		for (EditorPickingTicketResources& ticket : m_retiredEditorPickingTickets)
			destroyEditorPickingTicketResources(ticket);
		for (EditorPickingTicketResources& ticket : m_unfencedEditorPickingTickets)
			destroyEditorPickingTicketResources(ticket);
		m_editorPickingTickets.clear();
		m_retiredEditorPickingTickets.clear();
		m_unfencedEditorPickingTickets.clear();
		for (const rhi::ArgumentTableHandle table : m_editorPickTablePool)
		{
			try
			{
				if (!table.isNull()) getRHIDevice().destroyArgumentTable(table);
			}
			catch (...)
			{
			}
		}
		m_editorPickTablePool.clear();
		m_editorPickAvailableTables.clear();
		for (EditorHighlightFrameResources& frame : m_editorHighlightFrames)
		{
			try
			{
				if (!frame.argumentTable.isNull())
					getRHIDevice().destroyArgumentTable(frame.argumentTable);
				if (!frame.pickingDrawTable.isNull())
					getRHIDevice().destroyArgumentTable(frame.pickingDrawTable);
				if (!frame.tokenMask.isNull())
					getRHIDevice().destroyBuffer(frame.tokenMask);
				if (!frame.pickingDrawBuffer.isNull())
					getRHIDevice().destroyBuffer(frame.pickingDrawBuffer);
			}
			catch (...)
			{
			}
			frame = {};
		}
		m_editorHighlightFrames.clear();
		if (m_editorPickingTarget != nullptr)
			destroyEditorPickingTarget(*m_editorPickingTarget);
		m_editorPickingTarget.reset();
		for (const std::shared_ptr<EditorPickingGpuTarget>& target :
		     m_retiredEditorPickingTargets)
		{
			if (target != nullptr) destroyEditorPickingTarget(*target);
		}
		m_retiredEditorPickingTargets.clear();
		try
		{
			rhi::Device& device = getRHIDevice();
			device.destroyPipeline(m_editorHighlightPipeline);
			device.destroyPipeline(m_editorPickSamplePipeline);
			device.destroyPipeline(m_editorPickingAlphaPipeline);
			device.destroyPipeline(m_editorPickingOpaquePipeline);
			device.destroyPipeline(m_editorPickingAlphaDoubleSidedPipeline);
			device.destroyPipeline(m_editorPickingOpaqueDoubleSidedPipeline);
			if (!m_editorHighlightShaderLibrary.isNull())
				device.destroyShaderLibrary(m_editorHighlightShaderLibrary);
			if (!m_editorPickingShaderLibrary.isNull())
				device.destroyShaderLibrary(m_editorPickingShaderLibrary);
			if (!m_editorHighlightLayout.isNull())
				device.destroyArgumentLayout(m_editorHighlightLayout);
			if (!m_editorPickSampleLayout.isNull())
				device.destroyArgumentLayout(m_editorPickSampleLayout);
			if (!m_editorPickingDrawLayout.isNull())
				device.destroyArgumentLayout(m_editorPickingDrawLayout);
		}
		catch (...)
		{
		}
		m_editorHighlightPipeline = {};
		m_editorPickSamplePipeline = {};
		m_editorPickingAlphaPipeline = {};
		m_editorPickingOpaquePipeline = {};
		m_editorPickingAlphaDoubleSidedPipeline = {};
		m_editorPickingOpaqueDoubleSidedPipeline = {};
		m_editorHighlightShaderLibrary = {};
		m_editorPickingShaderLibrary = {};
		m_editorHighlightLayout = {};
		m_editorPickSampleLayout = {};
		m_editorPickingDrawLayout = {};
		m_editorPickingFormatsSupported = false;
	}

	std::shared_ptr<GPUDrivenRenderer::EditorPickingGpuTarget>
	GPUDrivenRenderer::ensureEditorPickingTarget(rhi::Extent2D extent)
	{
		if (extent.width == 0u || extent.height == 0u)
		{
			return nullptr;
		}
		if (m_editorPickingTarget != nullptr &&
			m_editorPickingTarget->extent.width == extent.width &&
			m_editorPickingTarget->extent.height == extent.height)
		{
			return m_editorPickingTarget;
		}

		auto candidate = std::make_shared<EditorPickingGpuTarget>();
		candidate->extent = extent;
		rhi::Device& device = getRHIDevice();
		try
		{
			candidate->tokenTexture = device.createTexture({
				.dimension = rhi::TextureDimension::e2D,
				.format = rhi::TextureFormat::r32Uint,
				.usage = rhi::TextureUsageFlags::sampled |
				         rhi::TextureUsageFlags::colorAttachment,
				.extent = {extent.width, extent.height, 1u},
				.debugName = "EditorOccurrenceToken",
			});
			candidate->tokenView = device.createTextureView({
				.image = candidate->tokenTexture,
				.format = rhi::TextureFormat::r32Uint,
				.viewType = rhi::ImageViewType::e2D,
				.aspect = rhi::TextureAspect::color,
				.debugName = "EditorOccurrenceTokenView",
			});
			candidate->depthTexture = device.createTexture({
				.dimension = rhi::TextureDimension::e2D,
				.format = rhi::TextureFormat::d32Sfloat,
				.usage = rhi::TextureUsageFlags::sampled |
				         rhi::TextureUsageFlags::depthAttachment,
				.extent = {extent.width, extent.height, 1u},
				.debugName = "EditorPickingDepth",
			});
			candidate->depthView = device.createTextureView({
				.image = candidate->depthTexture,
				.format = rhi::TextureFormat::d32Sfloat,
				.viewType = rhi::ImageViewType::e2D,
				.aspect = rhi::TextureAspect::depth,
				.debugName = "EditorPickingDepthView",
			});
			if (candidate->tokenTexture.isNull() || candidate->tokenView.isNull() ||
				candidate->depthTexture.isNull() || candidate->depthView.isNull())
			{
				throw std::runtime_error(
					"editor picking target allocation returned a null handle");
			}
		}
		catch (...)
		{
			destroyEditorPickingTarget(*candidate);
			throw;
		}
		if (m_editorPickingTarget != nullptr)
		{
			try
			{
				m_retiredEditorPickingTargets.push_back(m_editorPickingTarget);
			}
			catch (...)
			{
				destroyEditorPickingTarget(*candidate);
				throw;
			}
		}
		m_editorPickingTarget = candidate;
		collectEditorPickingResources();
		return candidate;
	}

	editor::EditorPickingBackendSubmission GPUDrivenRenderer::enqueue(
		const editor::EditorPickRequest& request) noexcept
	{
		const std::lock_guard lock(m_editorPickingMutex);
		EditorPickingTicketResources resources;
		rhi::SubmissionToken queueTokenBefore{};
		bool submitAttempted = false;
		try
		{
			collectEditorPickingResources();
			if (!request.valid() || !m_editorPickingPublishedFrame ||
				m_editorPickingRecordedFrame ||
				m_editorPickingTickets.size() +
					m_retiredEditorPickingTickets.size() >= 64u ||
				!m_unfencedEditorPickingTickets.empty() ||
				!m_editorPickingFormatsSupported ||
				m_editorPickAvailableTables.empty() ||
				m_editorPickSamplePipeline.isNull() ||
				m_editorPickSampleLayout.isNull())
			{
				return {.reason = editor::PickResultReason::backendRejected};
			}
			const EditorPickingPublishedFrame frame =
				*m_editorPickingPublishedFrame;
			if (!frame.target || !frame.snapshot ||
				frame.fence != request.fence ||
				frame.snapshot->generation() != request.occurrenceGeneration ||
				request.sample.pixelWidth != frame.target->extent.width ||
				request.sample.pixelHeight != frame.target->extent.height ||
				!frame.rasterSubmission.isValid())
			{
				return {.reason = editor::PickResultReason::backendRejected};
			}
			rhi::Queue* queue = getRHIDevice().getQueue(rhi::QueueClass::graphics);
			if (queue == nullptr || queue->identity() != frame.rasterSubmission.queue ||
				m_nextEditorPickingTicket ==
					std::numeric_limits<uint64_t>::max())
			{
				return {.reason = editor::PickResultReason::backendRejected};
			}

			resources.ticket = {m_nextEditorPickingTicket + 1u};
			resources.request = request;
			resources.frame = frame;
			resources.queue = queue;
			queueTokenBefore = queue->lastSubmittedToken();
			resources.sampleBuffer = getRHIDevice().createBuffer({
				.size = 2u * sizeof(uint32_t),
				.usage = rhi::BufferUsageFlags::storage |
				         rhi::BufferUsageFlags::transferSrc,
				.memoryUsage = rhi::MemoryUsage::gpuOnly,
				.allowArgumentTableBinding = true,
				.debugName = "EditorPickSampleGpu",
			});
			resources.readbackBuffer = getRHIDevice().createBuffer({
				.size = 2u * sizeof(uint32_t),
				.usage = rhi::BufferUsageFlags::transferDst,
				.memoryUsage = rhi::MemoryUsage::gpuToCpu,
				.debugName = "EditorPickSampleReadback",
			});
			resources.argumentTable = m_editorPickAvailableTables.back();
			m_editorPickAvailableTables.pop_back();
			resources.commandAllocator =
				getRHIDevice().createCommandAllocator(rhi::QueueClass::graphics);
			if (resources.commandAllocator != nullptr)
				resources.commandBuffer =
					resources.commandAllocator->createCommandBuffer();
			if (resources.sampleBuffer.isNull() || resources.readbackBuffer.isNull() ||
				resources.argumentTable.isNull() ||
				resources.commandAllocator == nullptr ||
				resources.commandBuffer == nullptr)
			{
				destroyEditorPickingTicketResources(resources);
				return {.reason = editor::PickResultReason::backendRejected};
			}

			const std::array writes{
				rhi::ArgumentWrite{
					.binding = 0u,
					.type = rhi::ArgumentType::sampledTexture,
					.textureView = frame.target->tokenView,
				},
				rhi::ArgumentWrite{
					.binding = 2u,
					.type = rhi::ArgumentType::sampledTexture,
					.textureView = frame.target->depthView,
				},
				rhi::ArgumentWrite{
					.binding = 3u,
					.type = rhi::ArgumentType::storageBuffer,
					.buffer = resources.sampleBuffer,
					.size = 2u * sizeof(uint32_t),
					.accessIntent = rhi::ArgumentAccessIntent::readWrite,
				},
			};
			getRHIDevice().updateArgumentTable(resources.argumentTable, writes);

			rhi::CommandBuffer& command = *resources.commandBuffer;
			command.begin(*resources.commandAllocator);
			const std::array sampleWrite{
				rhi::BufferBarrier{
					.buffer = resources.sampleBuffer,
					.before = rhi::ResourceState::Undefined,
					.after = rhi::ResourceState::ShaderWrite,
					.size = 2u * sizeof(uint32_t),
				},
			};
			command.resourceBarrier({}, sampleWrite);
			rhi::ComputeEncoder* compute = command.beginComputePass();
			compute->setPipeline(m_editorPickSamplePipeline);
			compute->setArgumentTable(0u, resources.argumentTable);
			EditorHighlightShaderPushConstants push;
			push.viewport = {request.sample.pixelX, request.sample.pixelY,
			                 request.sample.pixelWidth,
			                 request.sample.pixelHeight};
			compute->setRootConstants(
				kPrimaryRootConstantsSlot,
				std::as_bytes(std::span{&push, 1u}));
			compute->dispatch({1u, 1u, 1u});
			command.endEncoding();
			command.barrier(rhi::StageFlags::compute, rhi::StageFlags::transfer,
			                rhi::HazardFlags::bufferWrites);
			const std::array copyBuffers{
				rhi::BufferBarrier{
					.buffer = resources.sampleBuffer,
					.before = rhi::ResourceState::ShaderWrite,
					.after = rhi::ResourceState::TransferSrc,
					.size = 2u * sizeof(uint32_t),
				},
				rhi::BufferBarrier{
					.buffer = resources.readbackBuffer,
					.before = rhi::ResourceState::Undefined,
					.after = rhi::ResourceState::TransferDst,
					.size = 2u * sizeof(uint32_t),
				},
			};
			command.resourceBarrier({}, copyBuffers);
			rhi::ComputeEncoder* copy = command.beginComputePass();
			copy->copyBuffer(resources.sampleBuffer, 0u,
			                 resources.readbackBuffer, 0u,
			                 2u * sizeof(uint32_t));
			command.endEncoding();
			command.end();
			rhi::CommandBuffer* submittedCommand = resources.commandBuffer.get();
			const std::array submittedCommands{submittedCommand};
			submitAttempted = true;
			resources.submission = queue->submit({
				.commandBuffers = submittedCommands,
				.debugLabel = "EditorPickSample",
			});
			if (!resources.submission.isValid())
			{
				const rhi::SubmissionToken after = queue->lastSubmittedToken();
				if (after.isValid() && !(after == queueTokenBefore))
				{
					resources.submission = after;
					m_retiredEditorPickingTickets.push_back(std::move(resources));
				}
				else
				{
					m_unfencedEditorPickingTickets.push_back(std::move(resources));
				}
				return {.reason = editor::PickResultReason::backendRejected};
			}
			m_nextEditorPickingTicket = resources.ticket.value;
			const editor::EditorPickingBackendSubmission result{
				.accepted = true,
				.ticket = resources.ticket,
				.submission = resources.submission,
				.reason = editor::PickResultReason::none,
			};
			m_editorPickingTickets.push_back(std::move(resources));
			return result;
		}
		catch (...)
		{
			if (resources.queue != nullptr && !resources.submission.isValid())
			{
				const rhi::SubmissionToken queueTokenAfter =
					resources.queue->lastSubmittedToken();
				if (queueTokenAfter.isValid() &&
					!(queueTokenAfter == queueTokenBefore))
				{
					resources.submission = queueTokenAfter;
				}
			}
			if (submitAttempted && !resources.submission.isValid())
			{
				m_unfencedEditorPickingTickets.push_back(std::move(resources));
			}
			else if (resources.submission.isValid())
				m_retiredEditorPickingTickets.push_back(std::move(resources));
			else
				destroyEditorPickingTicketResources(resources);
			return {.reason = editor::PickResultReason::backendFailure};
		}
	}

	std::optional<double> GPUDrivenRenderer::editorPickDistance(
		const EditorPickingTicketResources& ticket, float depth) const noexcept
	{
		if (!std::isfinite(depth)) return std::nullopt;
		double ndcDepth = static_cast<double>(depth);
		if (ticket.frame.convention.depthRange ==
			editor::EditorClipDepthRange::negativeOneToOne)
		{
			ndcDepth = ndcDepth * 2.0 - 1.0;
		}
		const glm::dmat4 viewProjection{ticket.frame.viewProjection};
		const glm::dvec4 clipOrigin = viewProjection * glm::dvec4(
			ticket.request.ray.origin.x, ticket.request.ray.origin.y,
			ticket.request.ray.origin.z, 1.0);
		const glm::dvec4 clipDirection = viewProjection * glm::dvec4(
			ticket.request.ray.direction.x, ticket.request.ray.direction.y,
			ticket.request.ray.direction.z, 0.0);
		const double denominator = clipDirection.z -
			ndcDepth * clipDirection.w;
		if (!std::isfinite(denominator) || std::abs(denominator) <= 1.0e-12)
			return std::nullopt;
		const double distance =
			(ndcDepth * clipOrigin.w - clipOrigin.z) / denominator;
		return std::isfinite(distance) && distance > 0.0
			? std::optional<double>{distance} : std::nullopt;
	}

	std::optional<editor::EditorPickingBackendReadback>
	GPUDrivenRenderer::pollOne() noexcept
	{
		const std::lock_guard lock(m_editorPickingMutex);
		collectEditorPickingResources();
		for (EditorPickingTicketResources& ticket : m_editorPickingTickets)
		{
			if (ticket.cancelled || ticket.completionOffered ||
				ticket.queue == nullptr)
			{
				continue;
			}
			editor::EditorPickingBackendReadback result;
			result.ticket = ticket.ticket;
			result.submission = ticket.submission;
			try
			{
				if (!ticket.queue->isComplete(ticket.submission)) continue;
				const rhi::Result<rhi::MappedBufferRange> mapped =
					getRHIDevice().mapBufferRange(ticket.readbackBuffer, {
						.offset = 0u,
						.size = 2u * sizeof(uint32_t),
						.mode = rhi::BufferMapMode::read,
						.invalidateBeforeRead = true,
					});
				std::array<uint32_t, 2u> words{};
				const bool payloadValid = mapped && mapped.value.data != nullptr &&
					mapped.value.size >= sizeof(words);
				if (payloadValid)
					std::memcpy(words.data(), mapped.value.data, sizeof(words));
				if (mapped)
					getRHIDevice().unmapBuffer(ticket.readbackBuffer);
				if (!payloadValid)
				{
					result.status =
						editor::EditorPickingBackendReadbackStatus::error;
					result.reason = editor::PickResultReason::backendFailure;
					ticket.completionOffered = true;
					return result;
				}
				result.token = {words[0]};
				if (!result.token.valid())
				{
					result.status =
						editor::EditorPickingBackendReadbackStatus::miss;
					result.reason = editor::PickResultReason::background;
					ticket.completionOffered = true;
					return result;
				}
				const float depth = std::bit_cast<float>(words[1]);
				const std::optional<double> distance =
					editorPickDistance(ticket, depth);
				if (!distance)
				{
					result.status =
						editor::EditorPickingBackendReadbackStatus::miss;
					result.reason = editor::PickResultReason::invalidHit;
					ticket.completionOffered = true;
					return result;
				}
				result.status =
					editor::EditorPickingBackendReadbackStatus::sampled;
				result.reason = editor::PickResultReason::none;
				result.rayDistance = *distance;
				result.worldHit = editor::EditorWorldPoint{
					ticket.request.ray.origin.x +
						ticket.request.ray.direction.x * *distance,
					ticket.request.ray.origin.y +
						ticket.request.ray.direction.y * *distance,
					ticket.request.ray.origin.z +
						ticket.request.ray.direction.z * *distance,
				};
				ticket.completionOffered = true;
				return result;
			}
			catch (...)
			{
				result.status =
					editor::EditorPickingBackendReadbackStatus::error;
				result.reason = editor::PickResultReason::backendFailure;
				ticket.completionOffered = true;
				return result;
			}
		}
		return std::nullopt;
	}

	void GPUDrivenRenderer::cancel(
		editor::EditorPickingPassTicket ticket) noexcept
	{
		const std::lock_guard lock(m_editorPickingMutex);
		for (EditorPickingTicketResources& pending : m_editorPickingTickets)
		{
			if (pending.ticket == ticket)
			{
				pending.cancelled = true;
				return;
			}
		}
	}

	void GPUDrivenRenderer::retireReadback(
		editor::EditorPickingPassTicket ticket,
		rhi::SubmissionToken submission) noexcept
	{
		const std::lock_guard lock(m_editorPickingMutex);
		for (auto iterator = m_editorPickingTickets.begin();
		     iterator != m_editorPickingTickets.end(); ++iterator)
		{
			if (iterator->ticket != ticket ||
				iterator->submission != submission)
			{
				continue;
			}
			EditorPickingTicketResources resources = std::move(*iterator);
			m_editorPickingTickets.erase(iterator);
			bool complete = false;
			try
			{
				complete = resources.queue != nullptr &&
					resources.queue->isComplete(resources.submission);
			}
			catch (...)
			{
				complete = false;
			}
			if (complete)
				destroyEditorPickingTicketResources(resources);
			else
				m_retiredEditorPickingTickets.push_back(std::move(resources));
			collectEditorPickingResources();
			return;
		}
	}

	std::optional<std::pair<editor::EditorPickFence, uint64_t>>
	GPUDrivenRenderer::editorPickPublication() const noexcept
	{
		const std::lock_guard lock(m_editorPickingMutex);
		return m_editorPickingPublishedFrame &&
			m_editorPickingPublishedFrame->snapshot
			? std::optional{std::pair{
				m_editorPickingPublishedFrame->fence,
				m_editorPickingPublishedFrame->snapshot->generation()}}
			: std::nullopt;
	}

	editor::SceneRenderOccurrenceSnapshot
	GPUDrivenRenderer::editorOccurrenceSnapshot(
		const editor::EditorPickRequest& request) const noexcept
	{
		const std::lock_guard lock(m_editorPickingMutex);
		if (!m_editorPickingPublishedFrame ||
			m_editorPickingPublishedFrame->fence != request.fence ||
			!m_editorPickingPublishedFrame->snapshot ||
			m_editorPickingPublishedFrame->snapshot->generation() !=
				request.occurrenceGeneration)
		{
			return {};
		}
		return m_editorPickingPublishedFrame->snapshot;
	}

	std::optional<editor::RenderOccurrenceRecord>
	GPUDrivenRenderer::editorResolveOccurrence(
		const editor::EditorPickFence& fence, uint64_t occurrenceGeneration,
		editor::RenderOccurrenceId occurrence) const noexcept
	{
		const std::lock_guard lock(m_editorPickingMutex);
		return m_editorPickingPublishedFrame &&
			m_editorPickingPublishedFrame->fence == fence &&
			m_editorPickingPublishedFrame->snapshot &&
			m_editorPickingPublishedFrame->snapshot->generation() == occurrenceGeneration
			? m_editorPickingPublishedFrame->snapshot->resolve(occurrence)
			: std::nullopt;
	}

	std::optional<editor::RenderOccurrenceRecord>
	GPUDrivenRenderer::editorResolveOccurrence(
		const editor::EditorPickFence& fence, uint64_t occurrenceGeneration,
		editor::PrimitiveOccurrenceKey occurrence) const noexcept
	{
		const std::lock_guard lock(m_editorPickingMutex);
		if (!m_editorPickingPublishedFrame ||
			m_editorPickingPublishedFrame->fence != fence ||
			!m_editorPickingPublishedFrame->snapshot ||
			m_editorPickingPublishedFrame->snapshot->generation() != occurrenceGeneration)
		{
			return std::nullopt;
		}
		const auto id =
			m_editorPickingPublishedFrame->snapshot->occurrence(occurrence);
		return id ? m_editorPickingPublishedFrame->snapshot->resolve(*id)
		          : std::nullopt;
	}

	bool GPUDrivenRenderer::editorNodeHighlightEligible(
		const editor::EditorPickFence& fence, uint64_t occurrenceGeneration,
		editor::NodeId node) const noexcept
	{
		const std::lock_guard lock(m_editorPickingMutex);
		try
		{
			return m_editorPickingPublishedFrame &&
				m_editorPickingPublishedFrame->fence == fence &&
				m_editorPickingPublishedFrame->snapshot &&
				m_editorPickingPublishedFrame->snapshot->generation() == occurrenceGeneration &&
				m_editorPickingPublishedFrame->snapshot->highlight(
					editor::SceneSelectionValue{node}, 1u).has_value();
		}
		catch (...)
		{
			return false;
		}
	}

	bool GPUDrivenRenderer::editorPickingBusy() const noexcept
	{
		const std::lock_guard lock(m_editorPickingMutex);
		return m_suspendSceneRendering || !m_editorPickingPublishedFrame ||
			m_editorPickingRecordedFrame.has_value() ||
			!m_unfencedEditorPickingTickets.empty() ||
			!m_editorPickingFormatsSupported ||
			m_editorPickSamplePipeline.isNull() ||
			m_editorPickAvailableTables.empty() ||
			m_editorPickingTickets.size() +
				m_retiredEditorPickingTickets.size() >= 64u;
	}

	EditorGpuInteractionDiagnostics
	GPUDrivenRenderer::editorInteractionDiagnostics() const noexcept
	{
		const std::lock_guard lock(m_editorPickingMutex);
		return m_editorInteractionDiagnostics;
	}

	bool GPUDrivenRenderer::editorOverlayAvailable() const noexcept
	{
		return m_editorOverlayPass != nullptr &&
		       m_editorOverlayPass->initialized();
	}

	EditorOverlayPassDiagnostics
	GPUDrivenRenderer::editorOverlayDiagnostics() const noexcept
	{
		return m_editorOverlayPass != nullptr
		           ? m_editorOverlayPass->diagnostics()
		           : EditorOverlayPassDiagnostics{};
	}

	bool GPUDrivenRenderer::setEditorHighlight(
		const editor::SceneSelectionValue& selection,
		editor::SelectionRevision revision) noexcept
	{
		const std::lock_guard lock(m_editorPickingMutex);
		try
		{
			if (!m_editorPickingPublishedFrame ||
				!m_editorPickingPublishedFrame->snapshot)
			{
				m_editorHighlightState.reset();
				return false;
			}
			const std::optional<editor::EditorHighlightState> candidate =
				m_editorPickingPublishedFrame->snapshot->highlight(
					selection, revision);
			if (!candidate) return false;
			if (m_editorHighlightState &&
				m_editorHighlightState->fence ==
					m_editorPickingPublishedFrame->snapshot->fence() &&
				revision < m_editorHighlightState->selectionRevision)
			{
				return false;
			}
			if (m_editorHighlightState &&
				m_editorHighlightState->fence == candidate->fence &&
				m_editorHighlightState->selectionRevision == revision &&
				*m_editorHighlightState != *candidate)
			{
				return false;
			}
			m_editorHighlightState = candidate;
			return true;
		}
		catch (...)
		{
			m_editorHighlightState.reset();
			return false;
		}
	}

	void GPUDrivenRenderer::clearEditorHighlight() noexcept
	{
		const std::lock_guard lock(m_editorPickingMutex);
		m_editorHighlightState.reset();
	}

	void GPUDrivenRenderer::invalidateEditorPickingPublication() noexcept
	{
		const std::lock_guard lock(m_editorPickingMutex);
		m_editorPickingPublishedFrame.reset();
		m_editorHighlightState.reset();
		if (m_editorPickingRecordedFrame)
		{
			const auto target = m_editorPickingRecordedFrame->target;
			if (target && m_editorPickingTarget == target)
			{
				try
				{
					m_retiredEditorPickingTargets.push_back(target);
					m_editorPickingTarget.reset();
				}
				catch (...)
				{
				}
			}
			m_editorPickingRecordedFrame.reset();
		}
		if (m_editorPickingTarget)
		{
			try
			{
				m_retiredEditorPickingTargets.push_back(
					std::move(m_editorPickingTarget));
			}
			catch (...)
			{
				// Keep the target alive if retirement bookkeeping cannot allocate;
				// the next ensure call will retry with the same handle.
			}
		}
	}

	void GPUDrivenRenderer::publishEditorPickingFrameSubmission(
		rhi::SubmissionToken submission) noexcept
	{
		const std::lock_guard lock(m_editorPickingMutex);
		if (!submission.isValid() || !m_editorPickingRecordedFrame)
		{
			if (submission.isValid())
			{
				m_editorPickingPublishedFrame.reset();
				m_editorHighlightState.reset();
			}
			m_editorPickingRecordedFrame.reset();
			return;
		}
		m_editorPickingRecordedFrame->rasterSubmission = submission;
		if (m_editorPickingRecordedFrame->target)
			m_editorPickingRecordedFrame->target->lastRasterSubmission = submission;
		m_editorPickingPublishedFrame =
			std::move(m_editorPickingRecordedFrame);
		m_editorPickingRecordedFrame.reset();
		collectEditorPickingResources();
	}

		void GPUDrivenRenderer::abandonEditorPickingRecordedFrame(
		rhi::SubmissionToken submitted) noexcept
	{
		const std::lock_guard lock(m_editorPickingMutex);
		if (m_editorPickingRecordedFrame &&
			m_editorPickingRecordedFrame->target)
		{
			auto& recorded = *m_editorPickingRecordedFrame;
			if (submitted.isValid())
			{
				recorded.target->lastRasterSubmission = submitted;
				if (m_editorPickingPublishedFrame &&
					m_editorPickingPublishedFrame->target == recorded.target)
				{
					m_editorPickingPublishedFrame.reset();
				}
			}
			else
			{
				m_editorPickingPublishedFrame.reset();
				m_editorHighlightState.reset();
				if (m_editorPickingTarget == recorded.target)
				{
					try
					{
						m_retiredEditorPickingTargets.push_back(recorded.target);
						m_editorPickingTarget.reset();
					}
					catch (...)
					{
					}
				}
			}
		}
			m_editorPickingRecordedFrame.reset();
		}

		void GPUDrivenRenderer::initEditorOverlayResources(uint32_t frameSlotCount)
		{
			m_editorOverlayPreparedFrame.reset();
			m_editorOverlayPass.reset();
			m_lastEditorOverlayInputSerial = 0u;
			m_overlayPassSerial = 0u;
#ifdef USE_SLANG
			try
			{
				auto pass = std::make_unique<EditorOverlayPass>();
				auto& device = getRHIDevice();
				EditorOverlayPassCreateInfo info{
					.frameSlotCount = frameSlotCount,
					.shaderFormat = rhi::ShaderIRFormat::spirv,
					.shaderData = std::as_bytes(std::span{editor_overlay_slang}),
					.helperDepthFormat = getSceneDepthFormat()};
#if defined(DEMO_HAS_EMBEDDED_METAL_SHADERS)
				if (device.getBackendInfo().type == rhi::BackendType::metal)
				{
					const auto library = findEmbeddedMetalLibrary(editor_overlay_slang);
					info.shaderFormat = rhi::ShaderIRFormat::metalLibrary;
					info.shaderData = {library.data, library.size};
				}
#endif
				const rhi::RHIResult initialized = pass->initialize(device, info);
				if (initialized.succeeded())
				{
					m_editorOverlayPass = std::move(pass);
				}
			}
			catch (...)
			{
				m_editorOverlayPass.reset();
			}
#else
			(void)frameSlotCount;
#endif
		}

		void GPUDrivenRenderer::prepareEditorOverlayFrame(
			uint32_t frameIndex, const RenderParams& params) noexcept
		{
			if (m_editorOverlayPass == nullptr)
			{
				return;
			}
			(void)m_passExecutor.setPassEnabled(*m_editorOverlayPass, false);
			m_passExecutor.bindTexture({
				.handle = kPassEditorOverlayHelperDepthHandle,
				.rhiTexture = {},
				.aspect = rhi::TextureAspect::depth,
				.initialState = rhi::ResourceState::Undefined,
				.isSwapchain = false,
			});
			(void)m_editorOverlayPass->collectCompletedFrames();
			if (m_editorOverlayPreparedFrame.has_value())
			{
				return;
			}

			const auto color = getSceneExtent();
			const auto depth = m_frameTargets.surface.sceneDepthExtent;
			const EditorOverlayFrameSnapshot* editorFrame = params.editorOverlayFrame;
			if (editorFrame != nullptr &&
				(editorFrame->frameSerial <= m_lastEditorOverlayInputSerial ||
				 !editorFrame->viewport.valid() ||
				 (params.editorViewportMetrics != nullptr &&
				  (editorFrame->viewport.viewportGeneration !=
				       params.editorViewportMetrics->viewportGeneration ||
				   editorFrame->viewport.projection != params.editorViewportMetrics->projection ||
				   editorFrame->viewport.view != params.editorViewportMetrics->view)) ||
				 color.width != editorFrame->viewport.colorAttachment.width ||
				 color.height != editorFrame->viewport.colorAttachment.height ||
				 depth.width != editorFrame->viewport.depthAttachment.width ||
				 depth.height != editorFrame->viewport.depthAttachment.height))
			{
				editorFrame = nullptr;
			}
			EditorOverlayFrameSnapshot debugFrame{};
			const auto debugDraw = params.debugDraw;
			if (editorFrame == nullptr)
			{
				if (debugDraw.empty() || params.cameraUniforms == nullptr ||
					color.width == 0u || color.height == 0u || depth.width == 0u || depth.height == 0u)
				{
					return;
				}
				auto& viewport = debugFrame.viewport;
				viewport.logical.extent = {double(color.width), double(color.height)};
				viewport.physical.extent = viewport.colorAttachment = {color.width, color.height};
				viewport.depthPhysical.extent = viewport.depthAttachment = {depth.width, depth.height};
				viewport.viewportGeneration = 1u;
				viewport.projection = {1u, 1u};
				viewport.view = {1u, 1u};
				viewport.convention.reversedDepth = true;
				const auto& camera = *params.cameraUniforms;
				const double projectionScaleY = std::abs(double(camera.projection[1][1]));
				if (!(projectionScaleY > 0.0) || !std::isfinite(projectionScaleY))
				{
					return;
				}
				viewport.projectionKind = clipspace::isOrthographicProjection(camera.projection)
					? editor::EditorProjectionKind::orthographic
					: editor::EditorProjectionKind::perspective;
				viewport.orthographicVerticalSpan = 2.0 / projectionScaleY;
				viewport.verticalFieldOfViewRadians = 2.0 * std::atan(1.0 / projectionScaleY);
				for (glm::length_t row = 0; row < 4; ++row)
				{
					for (glm::length_t column = 0; column < 4; ++column)
					{
						debugFrame.viewProjection.elements[row * 4 + column] =
							camera.unjitteredViewProjection[column][row];
					}
				}
			}
			const EditorOverlayFrameSnapshot& snapshot = editorFrame != nullptr ? *editorFrame : debugFrame;

			const bool hasGridDraws = snapshot.gridVisible && snapshot.grid.enabled &&
				(!snapshot.gridLines.empty() || !snapshot.gridAxes.empty());
			const bool hasGizmoDraws =
				snapshot.gizmoVisible &&
				std::any_of(snapshot.gizmo.components.begin(),
				            snapshot.gizmo.components.end(),
				            [](const auto& draw) { return draw.visible; });
			if (!hasGridDraws && !hasGizmoDraws && debugDraw.empty())
			{
				return;
			}

			rhi::Queue* queue = getRHIDevice().getQueue(rhi::QueueClass::graphics);
			if (queue == nullptr)
			{
				return;
			}
			const rhi::SubmissionToken baseline = queue->lastSubmittedToken();
			const EditorOverlayPassFrame frame{
				.frameSerial = ++m_overlayPassSerial,
				.viewport = snapshot.viewport,
				.viewProjection = snapshot.viewProjection,
				.debugDraw = debugDraw,
				.gridVisible = snapshot.gridVisible,
				.grid = snapshot.grid,
				.gridLines = snapshot.gridLines,
				.gridAxes = snapshot.gridAxes,
				.gizmoVisible = snapshot.gizmoVisible,
				.gizmo = snapshot.gizmo,
				.targets = {
					.outputTexture = m_frameTargets.surface.outputImage,
					.outputView = m_frameTargets.surface.outputView,
					.outputFormat = getOutputTextureFormat(),
					.outputSamples = rhi::SampleCount::count1,
					.sceneDepthTexture = m_frameTargets.surface.sceneDepthImage,
					.sceneDepthView = m_frameTargets.surface.sceneDepthView,
					.sceneDepthFormat = m_frameTargets.surface.sceneDepthFormat,
					.sceneDepthSamples = rhi::SampleCount::count1,
				},
			};
			const EditorOverlayPrepareResult prepared =
				m_editorOverlayPass->prepareFrame(frameIndex, frame);
			if (!prepared.succeeded())
			{
				return;
			}
			if (editorFrame != nullptr)
			{
				m_lastEditorOverlayInputSerial = editorFrame->frameSerial;
			}
			m_editorOverlayPreparedFrame =
				EditorOverlayPreparedFrame{prepared.ticket, baseline, frameIndex};
			const rhi::SubmissionToken afterPrepare = queue->lastSubmittedToken();
			if (afterPrepare != baseline)
			{
				(void)tryResolveEditorOverlayPreparedFrame(true);
				return;
			}
			const EditorOverlayHelperDepthBinding helper = prepared.helperDepth;
			if (helper.valid())
			{
				m_passExecutor.bindTexture({
					.handle = helper.passHandle,
					.rhiTexture = helper.texture,
					.aspect = rhi::TextureAspect::depth,
					.initialState = helper.initialState,
					.isSwapchain = false,
				});
			}
			const auto outputBinding =
				m_passExecutor.getTextureBinding(kPassOutputHandle);
			const auto depthBinding =
				m_passExecutor.getTextureBinding(kPassSceneDepthHandle);
			const bool coherentBindings = outputBinding.has_value() &&
				depthBinding.has_value() &&
				outputBinding->rhiTexture == frame.targets.outputTexture &&
				depthBinding->rhiTexture == frame.targets.sceneDepthTexture &&
					helper.valid() &&
					m_passExecutor.hasBoundDependencies(*m_editorOverlayPass);
			if (!coherentBindings)
			{
				(void)tryResolveEditorOverlayPreparedFrame(true);
				return;
			}
				if (!m_passExecutor.setPassEnabled(*m_editorOverlayPass, true))
				{
					(void)tryResolveEditorOverlayPreparedFrame(true);
				}
		}

		bool GPUDrivenRenderer::tryResolveEditorOverlayPreparedFrame(
			bool allowConservativeSubmittedRetire) noexcept
		{
			if (m_editorOverlayPass == nullptr ||
				!m_editorOverlayPreparedFrame.has_value())
			{
				return true;
			}
			EditorOverlayPreparedFrame& prepared = *m_editorOverlayPreparedFrame;
			rhi::Queue* queue = getRHIDevice().getQueue(rhi::QueueClass::graphics);
			if (queue == nullptr)
			{
				return false;
			}
			const rhi::SubmissionToken head = queue->lastSubmittedToken();
			const bool queueUnchanged =
				(!head.isValid() && !prepared.queueBaseline.isValid()) ||
				(head.isValid() && prepared.queueBaseline.isValid() &&
				 head == prepared.queueBaseline);
			// Keep the normal no-submit path free of an intentional invalid-token
			// diagnostic. A raced submit takes the conservative submitted path first;
			// only then do we retry notSubmitted for the case where the pass sampled a
			// newer baseline than the outer wrapper.
			if (queueUnchanged &&
				m_editorOverlayPass->resolveFrame(
						prepared.ticket, EditorOverlayFrameDisposition::notSubmitted)
					.succeeded())
			{
				m_editorOverlayPreparedFrame.reset();
				return true;
			}
			if (allowConservativeSubmittedRetire && head.isValid() &&
				m_editorOverlayPass->resolveFrame(
						prepared.ticket, EditorOverlayFrameDisposition::submitted,
						head)
					.succeeded())
			{
				m_editorOverlayPreparedFrame.reset();
				return true;
			}
			if (!queueUnchanged &&
				m_editorOverlayPass->resolveFrame(
						prepared.ticket, EditorOverlayFrameDisposition::notSubmitted)
					.succeeded())
			{
				m_editorOverlayPreparedFrame.reset();
				return true;
			}
			return false;
		}

		void GPUDrivenRenderer::reconcileEditorOverlayFrameAfterRenderAttempt() noexcept
		{
			if (m_editorOverlayPass == nullptr ||
				!m_editorOverlayPreparedFrame.has_value())
			{
				return;
			}
			EditorOverlayPreparedFrame& prepared = *m_editorOverlayPreparedFrame;
			rhi::Queue* queue = getRHIDevice().getQueue(rhi::QueueClass::graphics);
			if (queue == nullptr)
			{
				return;
			}
			const rhi::SubmissionToken head = queue->lastSubmittedToken();
			const std::uint64_t baselineValue = prepared.queueBaseline.isValid()
				? prepared.queueBaseline.value : 0u;
			const bool submitted = head.isValid() &&
				head.queue == queue->identity() &&
				head.value == baselineValue + 1u;
			if (submitted)
			{
				if (m_editorOverlayPass->resolveFrame(
						prepared.ticket,
						EditorOverlayFrameDisposition::submitted, head).succeeded())
				{
					m_editorOverlayPreparedFrame.reset();
				}
				else
				{
					(void)tryResolveEditorOverlayPreparedFrame(true);
				}
				return;
			}

			const bool queueUnchanged =
				(!head.isValid() && baselineValue == 0u) ||
				(head.isValid() && prepared.queueBaseline.isValid() &&
				 head == prepared.queueBaseline);
			if (!queueUnchanged)
			{
				return;
			}
			bool abandoned = true;
			if (m_renderer.m_perFrame.activeCommandBuffer != nullptr)
			{
				abandoned = m_renderer.m_runtime.frameScheduler.abandonFrame(
					*m_renderer.m_perFrame.activeCommandBuffer);
				if (abandoned)
				{
					m_renderer.m_perFrame.activeCommandBuffer = nullptr;
				}
			}
			if (abandoned)
			{
				(void)tryResolveEditorOverlayPreparedFrame(true);
			}
		}

		void GPUDrivenRenderer::shutdownEditorOverlayResources() noexcept
		{
			if (m_editorOverlayPass == nullptr)
			{
				m_editorOverlayPreparedFrame.reset();
				return;
			}
			reconcileEditorOverlayFrameAfterRenderAttempt();
			if (m_editorOverlayPreparedFrame.has_value())
			{
				(void)tryResolveEditorOverlayPreparedFrame(true);
			}
			(void)m_passExecutor.setPassEnabled(*m_editorOverlayPass, false);
			m_passExecutor.bindTexture({
				.handle = kPassEditorOverlayHelperDepthHandle,
				.rhiTexture = {},
				.aspect = rhi::TextureAspect::depth,
				.initialState = rhi::ResourceState::Undefined,
				.isSwapchain = false,
			});
				const rhi::RHIResult shutdownResult = m_editorOverlayPass->shutdown();
				if (shutdownResult.succeeded())
				{
					m_editorOverlayPreparedFrame.reset();
				}
				else if (m_editorOverlayPreparedFrame.has_value())
				{
					LOGW("Editor overlay shutdown retained an unresolved frame ticket");
				}
			}

	void GPUDrivenRenderer::ensureEditorHighlightMaskCapacity(
		uint32_t frameIndex, uint32_t requiredCount)
	{
		if (frameIndex >= m_editorHighlightFrames.size() ||
			requiredCount == 0u)
		{
			return;
		}
		EditorHighlightFrameResources& frame =
			m_editorHighlightFrames[frameIndex];
		if (!frame.tokenMask.isNull() && frame.maskCapacity >= requiredCount)
			return;
		const rhi::BufferHandle candidate = getRHIDevice().createBuffer({
			.size = static_cast<uint64_t>(requiredCount) * sizeof(uint32_t),
			.usage = rhi::BufferUsageFlags::storage,
			.memoryUsage = rhi::MemoryUsage::cpuToGpu,
			.allowArgumentTableBinding = true,
			.debugName = "EditorHighlightTokenMask",
		});
		if (candidate.isNull()) return;
		if (!frame.tokenMask.isNull())
			getRHIDevice().destroyBuffer(frame.tokenMask);
		frame.tokenMask = candidate;
		frame.maskCapacity = requiredCount;
	}

	void GPUDrivenRenderer::ensureEditorPickingDrawCapacity(
		uint32_t frameIndex, uint32_t requiredCount)
	{
		if (frameIndex >= m_editorHighlightFrames.size() || requiredCount == 0u)
			return;
		EditorHighlightFrameResources& frame =
			m_editorHighlightFrames[frameIndex];
		if (!frame.pickingDrawBuffer.isNull() &&
			frame.pickingDrawCapacity >= requiredCount)
		{
			return;
		}
		const rhi::BufferHandle candidate = getRHIDevice().createBuffer({
			.size = static_cast<uint64_t>(requiredCount) *
			        sizeof(shaderio::DrawUniforms),
			.usage = rhi::BufferUsageFlags::storage,
			.memoryUsage = rhi::MemoryUsage::cpuToGpu,
			.allowArgumentTableBinding = true,
			.debugName = "EditorPickingStructuredDrawData",
			.structuredElementStride = sizeof(shaderio::DrawUniforms),
		});
		if (candidate.isNull()) return;
		if (!frame.pickingDrawBuffer.isNull())
			getRHIDevice().destroyBuffer(frame.pickingDrawBuffer);
		frame.pickingDrawBuffer = candidate;
		frame.pickingDrawCapacity = requiredCount;
	}

	void GPUDrivenRenderer::executeEditorOccurrencePass(
		const PassContext& context)
	{
		const std::lock_guard lock(m_editorPickingMutex);
		m_editorPickingRecordedFrame.reset();
		collectEditorPickingResources();
		const bool prerequisitesValid =
			!m_suspendSceneRendering && context.commandBuffer != nullptr &&
			context.params != nullptr && context.params->cameraUniforms != nullptr &&
			context.params->editorViewportMetrics != nullptr &&
			context.transientAllocator != nullptr && context.cameraAllocValid &&
			m_sceneTransactionRendererStateLease != nullptr &&
			m_sceneTransactionRendererStateLease->occurrenceSnapshot != nullptr &&
			!m_editorPickingOpaquePipeline.isNull();
		if (!prerequisitesValid)
		{
			return;
		}
		const editor::EditorViewportMetrics& metrics =
			*context.params->editorViewportMetrics;
		const editor::SceneRenderOccurrenceSnapshot snapshot =
			m_sceneTransactionRendererStateLease->occurrenceSnapshot;
		if (!metrics.valid() ||
			snapshot->fence().projectionRevision != metrics.projection.revision ||
			metrics.physical.extent.width >
				static_cast<uint32_t>(std::numeric_limits<int32_t>::max()) ||
			metrics.physical.extent.height >
				static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
		{
			return;
		}
		const rhi::Extent2D extent{
			metrics.physical.extent.width, metrics.physical.extent.height};
		const bool targetWasReady =
			m_editorPickingTarget != nullptr &&
			m_editorPickingTarget->extent.width == extent.width &&
			m_editorPickingTarget->extent.height == extent.height;
		std::shared_ptr<EditorPickingGpuTarget> target =
			ensureEditorPickingTarget(extent);
		if (!target) return;
		// Resources created during this pass are not visible through the command
		// buffer's recording table until the next command buffer begins. Leave the
		// target in place and retry on the next frame instead of binding a stale
		// handle on this recording.
		if (!targetWasReady) return;
		if (context.frameIndex >= m_editorHighlightFrames.size()) return;
		const auto& drawRecords =
			m_sceneTransactionRendererStateLease->upload.drawRecords;
		if (drawRecords.size() >
			static_cast<size_t>(std::numeric_limits<uint32_t>::max()))
		{
			return;
		}
		EditorHighlightFrameResources& editorFrame =
			m_editorHighlightFrames[context.frameIndex];
		if (!drawRecords.empty())
		{
			ensureEditorPickingDrawCapacity(
				context.frameIndex, static_cast<uint32_t>(drawRecords.size()));
			if (editorFrame.pickingDrawBuffer.isNull() ||
				editorFrame.pickingDrawTable.isNull() ||
				m_persistentDrawData.size() < drawRecords.size())
			{
				return;
			}
			const uint64_t drawBytes = static_cast<uint64_t>(drawRecords.size()) *
				sizeof(shaderio::DrawUniforms);
			const rhi::Result<rhi::MappedBufferRange> mapped =
				getRHIDevice().mapBufferRange(editorFrame.pickingDrawBuffer, {
					.offset = 0u,
					.size = drawBytes,
					.mode = rhi::BufferMapMode::write,
					.invalidateBeforeRead = false,
				});
			if (!mapped || mapped.value.data == nullptr) return;
			std::memcpy(mapped.value.data, m_persistentDrawData.data(),
			            static_cast<size_t>(drawBytes));
			const bool flushed = getRHIDevice().flushMappedBufferRange(
				editorFrame.pickingDrawBuffer, 0u, drawBytes).succeeded();
			getRHIDevice().unmapBuffer(editorFrame.pickingDrawBuffer);
			if (!flushed) return;
			const rhi::ArgumentWrite drawWrite{
				.binding = shaderio::LBindDrawModelMdi,
				.type = rhi::ArgumentType::storageBuffer,
				.buffer = editorFrame.pickingDrawBuffer,
				.size = drawBytes,
			};
			getRHIDevice().updateArgumentTable(
				editorFrame.pickingDrawTable,
				std::span{&drawWrite, 1u});
		}
		shaderio::CameraUniforms pickingCamera =
			*context.params->cameraUniforms;
		pickingCamera.viewProjection = pickingCamera.unjitteredViewProjection;
		pickingCamera.inverseViewProjection =
			pickingCamera.unjitteredInverseViewProjection;
		const TransientAllocator::Allocation pickingCameraAlloc =
			context.transientAllocator->allocate(sizeof(pickingCamera), 256u);
		std::memcpy(pickingCameraAlloc.cpuPtr, &pickingCamera,
		            sizeof(pickingCamera));
		context.transientAllocator->flushAllocation(
			pickingCameraAlloc, sizeof(pickingCamera));
		const rhi::ResourceState tokenStateBefore = target->tokenState;
		const rhi::ResourceState depthStateBefore = target->depthState;
		m_editorPickingRecordedFrame = EditorPickingPublishedFrame{
			.target = target,
			.fence = {snapshot->fence(), metrics.viewportGeneration,
			          metrics.view.revision},
			.snapshot = snapshot,
			.viewProjection = pickingCamera.viewProjection,
			.convention = metrics.convention,
			.tokenStateBefore = tokenStateBefore,
			.depthStateBefore = depthStateBefore,
		};

			const std::array targetBarriers{
			rhi::TextureBarrier{
				.texture = target->tokenTexture,
				.before = target->tokenState,
				.after = rhi::ResourceState::ColorAttachment,
				.range = {.aspect = rhi::TextureAspect::color},
			},
			rhi::TextureBarrier{
				.texture = target->depthTexture,
				.before = target->depthState,
				.after = rhi::ResourceState::DepthStencilAttachment,
				.range = {.aspect = rhi::TextureAspect::depth},
			},
			};
		context.commandBuffer->resourceBarrier(targetBarriers, {});
		target->tokenState = rhi::ResourceState::ColorAttachment;
		target->depthState = rhi::ResourceState::DepthStencilAttachment;

		const rhi::RenderTargetDesc colorTarget{
			.view = target->tokenView,
			.state = rhi::ResourceState::ColorAttachment,
			.loadOp = rhi::LoadOp::clear,
			.storeOp = rhi::StoreOp::store,
			.clearColor = {0.0f, 0.0f, 0.0f, 0.0f},
		};
		const rhi::DepthTargetDesc depthTarget{
			.view = target->depthView,
			.state = rhi::ResourceState::DepthStencilAttachment,
			.loadOp = rhi::LoadOp::clear,
			.storeOp = rhi::StoreOp::store,
			.clearValue = {0.0f, 0u},
		};
		context.commandBuffer->beginEvent("GPUDrivenEditorOccurrence");
		rhi::RenderEncoder* encoder = context.commandBuffer->beginRenderPass({
			.renderArea = {{0, 0}, extent},
			.colorTargets = std::span{&colorTarget, 1u},
			.depthTarget = &depthTarget,
		});
		encoder->setViewport({0.0f, 0.0f,
		                      static_cast<float>(extent.width),
		                      static_cast<float>(extent.height), 0.0f, 1.0f});
		encoder->setScissor({{0, 0}, extent});
		const rhi::ArgumentTableHandle materialTable =
			m_renderer.getGraphicsMaterialArgumentTable();
		const rhi::ArgumentTableHandle cameraTable =
			m_renderer.getCameraArgumentTable(context.frameIndex);
		const rhi::ArgumentTableHandle drawTable =
			editorFrame.pickingDrawTable;
		if (!materialTable.isNull() && !cameraTable.isNull() &&
			!drawTable.isNull())
		{
			PipelineHandle boundPipeline{};
			rhi::BufferHandle boundVertexBuffer{};
			rhi::BufferHandle boundIndexBuffer{};
			for (uint32_t drawIndex = 0u;
			     drawIndex < static_cast<uint32_t>(drawRecords.size()); ++drawIndex)
			{
				const SceneUploadResult::SceneDrawRecord& draw =
					drawRecords[drawIndex];
				const std::optional<editor::RenderOccurrenceRecord> occurrence =
					snapshot->resolve(draw.occurrence);
				if (!occurrence || !occurrence->visible ||
					!draw.pickToken.valid() ||
					drawIndex >= m_persistentDrawData.size())
				{
					continue;
				}
				const MeshRecord* mesh =
					m_renderer.tryGetSceneTransactionMesh(draw.meshHandle);
				if (mesh == nullptr)
					mesh = m_geometryModule.sceneMeshPool.tryGet(draw.meshHandle);
				if (mesh == nullptr || mesh->vertexBuffer.isNull() ||
					mesh->indexBuffer.isNull() || mesh->indexCount == 0u)
				{
					continue;
				}
				const bool alphaTest = draw.alphaMode == shaderio::LAlphaMask;
				// Picking is an editor visibility query rather than a lighting draw;
				// keep it two-sided so a backend projection Y flip cannot make a
				// selectable surface disappear solely because of winding.
				const PipelineHandle pipeline = alphaTest
					? m_editorPickingAlphaDoubleSidedPipeline
					: m_editorPickingOpaqueDoubleSidedPipeline;
				if (pipeline.isNull()) continue;
				if (pipeline != boundPipeline)
				{
					encoder->setPipeline(pipeline);
					encoder->setArgumentTable(
						rhi::ShaderStage::fragment, shaderio::LSetTextures,
						materialTable);
					encoder->setDynamicBuffer(
						rhi::ShaderStage::allGraphics,
						kSceneDynamicBufferTableSlot, {},
						pickingCameraAlloc.offset, 0u);
					encoder->setDynamicBuffer(
						rhi::ShaderStage::allGraphics,
						kSceneDynamicBufferTableSlot, {}, 0u, 0u);
					encoder->setArgumentTable(
						rhi::ShaderStage::allGraphics,
						kSceneDynamicBufferTableSlot, cameraTable);
					encoder->setArgumentTable(
						rhi::ShaderStage::allGraphics, shaderio::LSetDraw,
						drawTable);
					boundPipeline = pipeline;
				}
				if (mesh->vertexBuffer != boundVertexBuffer)
				{
					encoder->bindVertexBuffer(0u, mesh->vertexBuffer, 0u);
					boundVertexBuffer = mesh->vertexBuffer;
				}
				if (mesh->indexBuffer != boundIndexBuffer)
				{
					encoder->bindIndexBuffer(
						mesh->indexBuffer, 0u, rhi::IndexFormat::uint32);
					boundIndexBuffer = mesh->indexBuffer;
				}
				const EditorPickingShaderPushConstants push{
					drawIndex, draw.pickToken.value};
				encoder->setRootConstants(
					rhi::ShaderStage::allGraphics,
					kPrimaryRootConstantsSlot,
					std::as_bytes(std::span{&push, 1u}));
				encoder->drawIndexed({
					.indexCount = mesh->indexCount,
					.instanceCount = 1u,
					.firstIndex = mesh->firstIndex,
					.vertexOffset = mesh->vertexOffset,
					.firstInstance = 0u,
				});
			}
		}
		context.commandBuffer->endEncoding();
		context.commandBuffer->endEvent();
		const std::array sampledBarriers{
			rhi::TextureBarrier{
				.texture = target->tokenTexture,
				.before = rhi::ResourceState::ColorAttachment,
				.after = rhi::ResourceState::ShaderRead,
				.range = {.aspect = rhi::TextureAspect::color},
			},
			rhi::TextureBarrier{
				.texture = target->depthTexture,
				.before = rhi::ResourceState::DepthStencilAttachment,
				.after = rhi::ResourceState::ShaderRead,
				.range = {.aspect = rhi::TextureAspect::depth},
			},
		};
		context.commandBuffer->resourceBarrier(sampledBarriers, {});
		target->tokenState = rhi::ResourceState::ShaderRead;
		target->depthState = rhi::ResourceState::ShaderRead;
		if (m_editorInteractionDiagnostics.occurrencePassExecutions !=
			std::numeric_limits<uint64_t>::max())
		{
			++m_editorInteractionDiagnostics.occurrencePassExecutions;
		}
	}

	void GPUDrivenRenderer::executeEditorHighlightPass(
		const PassContext& context)
	{
		context.skip();
		const std::lock_guard lock(m_editorPickingMutex);
		if (context.commandBuffer == nullptr || context.frameIndex >=
			m_editorHighlightFrames.size() || !m_editorPickingRecordedFrame ||
			!m_editorPickingRecordedFrame->target ||
			!m_editorPickingRecordedFrame->snapshot ||
			!m_editorHighlightState ||
			m_editorHighlightState->occurrences.empty() ||
			m_editorHighlightPipeline.isNull() ||
			m_editorHighlightState->fence !=
				m_editorPickingRecordedFrame->snapshot->fence())
		{
			return;
		}
		const editor::SceneRenderOccurrenceSnapshot snapshot =
			m_editorPickingRecordedFrame->snapshot;
		if (snapshot->records().size() >=
			static_cast<size_t>(std::numeric_limits<uint32_t>::max()))
		{
			return;
		}
		const uint32_t maskCount =
			static_cast<uint32_t>(snapshot->records().size() + 1u);
		ensureEditorHighlightMaskCapacity(context.frameIndex, maskCount);
		EditorHighlightFrameResources& frame =
			m_editorHighlightFrames[context.frameIndex];
		if (frame.tokenMask.isNull() || frame.argumentTable.isNull()) return;

		std::vector<uint32_t> mask(maskCount, 0u);
		for (const editor::RenderOccurrenceId occurrence :
		     m_editorHighlightState->occurrences)
		{
			const std::optional<editor::FramebufferPickToken> token =
				snapshot->framebufferToken(occurrence);
			if (!token || token->value >= mask.size()) return;
			mask[token->value] = 1u;
		}
		const rhi::Result<rhi::MappedBufferRange> mapped =
			getRHIDevice().mapBufferRange(frame.tokenMask, {
				.offset = 0u,
				.size = static_cast<uint64_t>(mask.size()) * sizeof(uint32_t),
				.mode = rhi::BufferMapMode::write,
				.invalidateBeforeRead = false,
			});
		if (!mapped || mapped.value.data == nullptr) return;
		std::memcpy(mapped.value.data, mask.data(),
		            mask.size() * sizeof(uint32_t));
		if (!getRHIDevice().flushMappedBufferRange(
				frame.tokenMask, 0u,
				static_cast<uint64_t>(mask.size()) * sizeof(uint32_t)))
		{
			getRHIDevice().unmapBuffer(frame.tokenMask);
			return;
		}
		getRHIDevice().unmapBuffer(frame.tokenMask);
		const EditorPickingGpuTarget& target =
			*m_editorPickingRecordedFrame->target;
		const std::array writes{
			rhi::ArgumentWrite{
				.binding = 0u,
				.type = rhi::ArgumentType::sampledTexture,
				.textureView = target.tokenView,
			},
			rhi::ArgumentWrite{
				.binding = 1u,
				.type = rhi::ArgumentType::storageBuffer,
				.buffer = frame.tokenMask,
				.size = static_cast<uint64_t>(maskCount) * sizeof(uint32_t),
			},
		};
		getRHIDevice().updateArgumentTable(frame.argumentTable, writes);
		const rhi::Extent2D outputExtent = getSceneExtent();
		if (outputExtent.width != target.extent.width ||
			outputExtent.height != target.extent.height ||
			getOutputTextureView().isNull())
		{
			return;
		}
		const rhi::RenderTargetDesc outputTarget{
			.view = getOutputTextureView(),
			.state = rhi::ResourceState::ColorAttachment,
			.loadOp = rhi::LoadOp::load,
			.storeOp = rhi::StoreOp::store,
		};
		context.commandBuffer->beginEvent("GPUDrivenEditorHighlight");
		rhi::RenderEncoder* encoder = context.commandBuffer->beginRenderPass({
			.renderArea = {{0, 0}, outputExtent},
			.colorTargets = std::span{&outputTarget, 1u},
		});
		encoder->setViewport({0.0f, 0.0f,
		                      static_cast<float>(outputExtent.width),
		                      static_cast<float>(outputExtent.height), 0.0f, 1.0f});
		encoder->setScissor({{0, 0}, outputExtent});
		encoder->setPipeline(m_editorHighlightPipeline);
		encoder->setArgumentTable(
			rhi::ShaderStage::fragment, 0u, frame.argumentTable);
		EditorHighlightShaderPushConstants push;
		push.viewport = {0u, 0u, outputExtent.width, outputExtent.height};
		push.counts = {maskCount, 2u, 0u, 0u};
		encoder->setRootConstants(
			rhi::ShaderStage::allGraphics, kPrimaryRootConstantsSlot,
			std::as_bytes(std::span{&push, 1u}));
		encoder->draw({.vertexCount = 3u, .instanceCount = 1u});
		context.commandBuffer->endEncoding();
		context.produced();
		context.commandBuffer->endEvent();
		if (m_editorInteractionDiagnostics.highlightPassExecutions !=
			std::numeric_limits<uint64_t>::max())
		{
			++m_editorInteractionDiagnostics.highlightPassExecutions;
		}
		m_editorInteractionDiagnostics.lastHighlightSelectionRevision =
			m_editorHighlightState->selectionRevision;
		m_editorInteractionDiagnostics.lastHighlightOccurrenceCount =
			static_cast<uint32_t>(m_editorHighlightState->occurrences.size());
	}
#endif

	void GPUDrivenRenderer::init(void* window, rhi::Surface& surface, bool vSync, std::unique_ptr<ScreenOverlay> overlay)
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.Init");
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		if (m_editorDeviceIdentityInitialized)
		{
			m_editorDeviceIdentity.generation =
				m_editorDeviceIdentity.generation == 0u ||
				m_editorDeviceIdentity.generation ==
					std::numeric_limits<uint32_t>::max()
					? 0u : m_editorDeviceIdentity.generation + 1u;
		}
		m_editorDeviceIdentityInitialized = true;
#endif
		m_renderer.init(window, surface, vSync);
		validateProgram(&surface);
		m_imguiHost.init(
			m_renderer.getRHIDevice(),
			m_renderer.getSwapchainImageFormat(),
			m_renderer.getFrameResourceCount(),
			window, std::move(overlay));
		m_sceneResources.attachImGuiRenderer(m_imguiHost.renderer());
        initRendererResources();
        if (!m_imguiHost.isInitialized())
            (void)m_passExecutor.setPassEnabled(*m_imguiPass, false);
	}

	void GPUDrivenRenderer::validateProgram(rhi::Surface* surface)
	{
		if (m_program.type == RendererType::legacyGpuDriven) return;
		const auto& device = getRHIDevice();
		const char* error = m_program.composeRaster
			? validateRenderer(m_program.type, device.getBackendInfo().type, device.queryCapabilities())
			: "Missing renderer raster graph";
		if (!error) return;
		if (surface) m_renderer.shutdown(*surface);
		else m_renderer.shutdownHeadless();
		throw std::runtime_error(error);
	}

	void GPUDrivenRenderer::initHeadless(rhi::Extent2D extent, rhi::TextureFormat format)
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.InitHeadless");
		m_renderer.initHeadless(extent, format);
		validateProgram(nullptr);
		initRendererResources();
		// No WSI: the present and ImGui passes must never record acquire/present.
		(void)m_passExecutor.setPassEnabled(*m_presentPass, false);
		(void)m_passExecutor.setPassEnabled(*m_imguiPass, false);
	}

	void GPUDrivenRenderer::initCSMShadowResources()
	{
		shutdownCSMShadowResources();
		const auto toClipSpaceBackend = [](rhi::BackendType backend) noexcept -> clipspace::BackendConvention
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
		};

		try
		{
			const CSMShadowResources::CreateInfo csmInfo{
				.cascadeCount = 4,
				.cascadeResolution = 1024,
				.shadowFormat = rhi::TextureFormat::d32Sfloat,
				.projectionConvention = clipspace::getProjectionConvention(
					toClipSpaceBackend(getRHIDevice().getBackendInfo().type)),
			};
			LOGI("GPUDrivenRenderer::init: CSM resources begin");
			m_renderer.executeUploadCommand([&](rhi::CommandBuffer& rhiCmd)
			{
				m_shadowModule.csmShadowResources.init(getRHIDevice(), rhiCmd, csmInfo);
			});
			LOGI("GPUDrivenRenderer::init: CSM resources completed");

			for (uint32_t cascadeIndex = 0; cascadeIndex < m_shadowModule.csmShadowResources.getCascadeCount(); ++cascadeIndex)
			{
				m_shadowModule.csmCascadeViewHandles[cascadeIndex] = m_renderer.createTextureView(rhi::TextureViewCreateDesc{
					.image = m_shadowModule.csmShadowResources.getCascadeImage(),
					.format = m_shadowModule.csmShadowResources.getShadowFormat(),
					.viewType = rhi::ImageViewType::e2D,
					.aspect = rhi::TextureAspect::depth,
					.baseArrayLayer = cascadeIndex,
					.layerCount = 1,
					.debugName = "CSM_CascadeLayerView",
				});
			}
			m_shadowModule.csmCascadeArrayViewHandle = m_renderer.createTextureView(rhi::TextureViewCreateDesc{
				.image = m_shadowModule.csmShadowResources.getCascadeImage(),
				.format = m_shadowModule.csmShadowResources.getShadowFormat(),
				.viewType = rhi::ImageViewType::e2DArray,
				.aspect = rhi::TextureAspect::depth,
				.baseArrayLayer = 0,
				.layerCount = m_shadowModule.csmShadowResources.getCascadeCount(),
				.debugName = "CSM_CascadeArrayView",
			});
			publishShadowLightingSnapshot();
			syncCSMShadowPassBindings(getCurrentFrameIndexHint());
			syncShadowAtlasPassBindings(getCurrentFrameIndexHint());
		}
		catch (...)
		{
			shutdownCSMShadowResources();
			throw;
		}
	}

	void GPUDrivenRenderer::shutdownCSMShadowResources()
	{
		if (m_shadowModule.csmShadowPass != nullptr)
		{
			m_shadowModule.csmShadowPass->setBindings({});
		}
		if (m_shadowModule.shadowAtlasPass != nullptr)
		{
			m_shadowModule.shadowAtlasPass->setView({});
		}
		m_renderer.clearShadowLightingSnapshot();
		if (m_renderer.hasRHIDevice())
		{
			rhi::Device& device = getRHIDevice();
			for (rhi::TextureViewHandle& view : m_shadowModule.csmCascadeViewHandles)
			{
				if (!view.isNull())
				{
					device.destroyTextureView(view);
					view = {};
				}
			}
			if (!m_shadowModule.csmCascadeArrayViewHandle.isNull())
			{
				device.destroyTextureView(m_shadowModule.csmCascadeArrayViewHandle);
				m_shadowModule.csmCascadeArrayViewHandle = {};
			}
		}
		else
		{
			m_shadowModule.csmCascadeViewHandles.fill({});
			m_shadowModule.csmCascadeArrayViewHandle = {};
		}
		m_shadowModule.csmShadowResources.deinit();
	}

	void GPUDrivenRenderer::publishShadowLightingSnapshot() noexcept
	{
		m_renderer.setShadowLightingSnapshot(RenderDevice::ShadowLightingSnapshot{
			.shadowUniforms = m_shadowModule.csmShadowResources.getShadowUniformsData(),
			.cascadeImage = m_shadowModule.csmShadowResources.getCascadeImage(),
			.cascadeCount = m_shadowModule.csmShadowResources.getCascadeCount(),
			.cascadeResolution = m_shadowModule.csmShadowResources.getCascadeResolution(),
			.shadowFormat = m_shadowModule.csmShadowResources.getShadowFormat(),
		});
	}

	void GPUDrivenRenderer::updateCSMShadowMatrices(const RenderParams& params)
	{
		const shaderio::CameraUniforms* csmCamera =
			params.cullingCameraUniforms != nullptr
				? params.cullingCameraUniforms
				: params.cameraUniforms;
		if (csmCamera == nullptr)
		{
			return;
		}

		const RenderDevice::Aabb sceneBounds = m_sceneView.sceneBoundsValid
			? RenderDevice::Aabb{
				.min = m_sceneView.sceneBoundsMin,
				.max = m_sceneView.sceneBoundsMax,
				.valid = true,
			}
			: m_renderer.computeSceneBounds(params.gltfModel, params.gpuDrivenSceneView);
		const shaderio::CameraUniforms shadowFitCamera =
			makeUnjitteredShadowFitCamera(*csmCamera);
		m_shadowModule.csmShadowResources.updateCascadeMatrices(shadowFitCamera,
		                                           params.lightSettings.direction,
		                                           params.lightSettings.shadowDistance,
		                                           sceneBounds.min,
		                                           sceneBounds.max,
		                                           sceneBounds.valid,
		                                           params.lightSettings.normalBias);
		publishShadowLightingSnapshot();
	}

	shaderio::ShadowCullPushConstants GPUDrivenRenderer::buildShadowCullPushConstants(
		uint32_t cascadeIndex, uint32_t objectCount) const
	{
		shaderio::ShadowCullPushConstants pushConstants{};
		const shaderio::ShadowUniforms* shadowUniforms = m_shadowModule.csmShadowResources.getShadowUniformsData();
		if (shadowUniforms == nullptr || cascadeIndex >= m_shadowModule.csmShadowResources.getCascadeCount()
			|| cascadeIndex >= shaderio::LCascadeCount)
		{
			return pushConstants;
		}

		const CSMShadowResources::CascadeData& cascadeData = m_shadowModule.csmShadowResources.getCascadeData(cascadeIndex);
		const auto& frustumPlanes = cascadeData.cullingPlanes;
		for (uint32_t planeIndex = 0; planeIndex < shaderio::LGPUCullingFrustumPlaneCount; ++planeIndex)
		{
			pushConstants.frustumPlanes[planeIndex] = frustumPlanes[planeIndex];
		}
		pushConstants.objectCount = objectCount;
		return pushConstants;
	}

	void GPUDrivenRenderer::initRendererPipelines()
	{
		VKDEMO_CPU_SCOPE("Renderer.Device.BuildPipelineResources");
		auto& device = getRHIDevice();
		m_pipelineResources.destroy(device);
		m_surfaceModule.pipelines.destroy(device);
		m_shadowModule.pipelines.destroy(device);
		m_debugDrawModule.pipelines.destroy(device);
		m_geometryModule.pipelines.destroy(device);
		const auto inputs = m_renderer.prepareRasterBindings();
		if (inputs.backend != rhi::BackendType::d3d12)
		{
			buildSampleRasterPipelines(device, inputs, m_pipelineResources);
		}
		m_surfaceModule.build(device, inputs);
		m_shadowModule.build(device, inputs);
		m_debugDrawModule.build(device, inputs);
		if (inputs.backend != rhi::BackendType::d3d12)
		{
			buildSampleComputePipeline(device, m_pipelineResources);
		}
#ifdef USE_SLANG
		if (const auto table = m_renderer.getGPUCullingArgumentTable(0); !table.isNull())
		{
			m_geometryModule.buildCulling(device, device.getArgumentTableLayout(table));
		}
		if (const auto table = m_renderer.getShadowCullingArgumentTable(0); !table.isNull())
		{
			m_shadowModule.buildCulling(device, device.getArgumentTableLayout(table));
		}
#endif
	}

	RendererSupport GPUDrivenRenderer::rendererSupport() const
	{
		RendererSupport info{.type = m_program.type};
		if (!m_renderer.hasRHIDevice()) return info;
		const auto& device = getRHIDevice();
		info.backend = device.getBackendInfo().type;
		info.initialized = true;
		info.apiRayQuery = device.queryCapabilities().rayQueryInCompute;
		info.temporalUpscaling = device.supportsTemporalUpscaling();
		if (m_useHybridGraph && info.apiRayQuery)
		{
			info.rtgi = m_reconstructionModule.signalReconstruction.isReady() && !m_hybridRTModule.rtgiPipeline.isNull() && !m_hybridRTModule.targets.rtgiDiffuseRawView.isNull();
			info.reflections = info.rtgi && !m_hybridRTModule.rtReflectionPipeline.isNull();
			info.rayTracedAO = m_reconstructionModule.signalReconstruction.isReady() && m_hybridRTModule.stochasticDirectLightFeature.isRTAOReady();
			info.directLighting = m_reconstructionModule.signalReconstruction.isReady() && m_hybridRTModule.stochasticDirectLightFeature.isDirectLightReady();
			info.reference = isIntroReferenceAvailable();
			info.unifiedIndirect = !m_hybridRTModule.introIndirectPipeline.isNull();
		}
		if (info.type == RendererType::hmobile && !m_useHybridGraph)
			info.diagnostic = "HMobile raster fallback: no usable ray-query kernel path";
		return info;
	}

	void GPUDrivenRenderer::initRendererResources()
	{
		m_useHybridGraph = m_program.type == RendererType::legacyGpuDriven;
#if DEMO_HAS_RTGI_KERNEL || DEMO_HAS_INTRO_REFERENCE_KERNEL || DEMO_HAS_RTAO_KERNEL || DEMO_HAS_RT_DIRECT_LIGHT_KERNEL
		m_useHybridGraph |= m_program.composeHybrid && getRHIDevice().queryCapabilities().rayQueryInCompute;
#endif
		resetTemporalAndPersistentTextureStates();
		const uint32_t frameSlotCount = getFrameSlotCount();
		ASSERT(frameSlotCount > 0u, "GPU-driven renderer requires at least one frame resource slot");
		initCSMShadowResources();
		initRendererPipelines();
		m_sceneRegistry.init(&m_renderer.getRHIDevice(), frameSlotCount);
		initLightingResources();
		initIBLResources();
		m_geometryModule.enableExperimentalMeshletPath = kEnableExperimentalMeshletPath;
		if (m_geometryModule.enableExperimentalMeshletPath)
		{
			m_geometryModule.meshletBuffer.init(&m_renderer.getRHIDevice());
		}
		m_surfaceModule.hiZDepthPyramid.init(getRHIDevice(), frameSlotCount, getSceneExtent());

		m_surfaceModule.depthPrepass = std::make_unique<GPUDrivenDepthPrepass>(GPUDrivenDepthPrepass::Bindings{
			.tryGetTransactionMeshForDraw = [this](uint32_t drawIndex) -> const MeshRecord*
			{
				const auto drawRecords = getActiveSceneTransactionDrawRecords();
				if (drawIndex >= drawRecords.size())
				{
					return nullptr;
				}
				return tryGetActiveSceneTransactionMesh(drawRecords[drawIndex].meshHandle);
			},
			.recordVisibilitySource = [this](bool usedPreviousFrameIndirect,
			                                 bool usedSortedBootstrap,
			                                 uint32_t previousObjectCount,
			                                 uint32_t opaqueMaxDrawCount,
			                                 uint32_t alphaMaxDrawCount)
			{
				recordDepthPrepassVisibilitySource(usedPreviousFrameIndirect,
				                                   usedSortedBootstrap,
				                                   previousObjectCount,
				                                   opaqueMaxDrawCount,
				                                   alphaMaxDrawCount);
			},
		});
		syncDepthPrepassBindings(getCurrentFrameIndexHint());
		m_surfaceModule.depthPyramidPass = std::make_unique<GPUDrivenDepthPyramidPass>(GPUDrivenDepthPyramidPass::Bindings{
			.device = m_renderer.hasRHIDevice() ? &getRHIDevice() : nullptr,
			.pyramid = &m_surfaceModule.hiZDepthPyramid,
		});
		m_geometryModule.gpuCullingPass = std::make_unique<GPUDrivenCullingPass>();
		if (kEnableShippingVisibilitySort)
		{
			m_visibilitySortPass = std::make_unique<GPUDrivenVisibilitySortPass>();
			syncVisibilitySortPassBindings(getCurrentFrameIndexHint());
		}
		m_lightingModule.clusteredLightCullingPass = std::make_unique<GPUDrivenClusteredLightCullingPass>();
		syncClusteredLightCullingPassBindings(getCurrentFrameIndexHint());
		m_shadowModule.csmShadowPass = std::make_unique<GPUDrivenCSMShadowPass>();
		syncCSMShadowPassBindings(getCurrentFrameIndexHint());
		m_shadowModule.shadowAtlasPass = std::make_unique<GPUDrivenShadowAtlasPass>(GPUDrivenShadowAtlasPass::Bindings{
			.setAllocatedTiles = [this](uint32_t tiles) { setShadowAtlasAllocatedTiles(tiles); },
		});
		syncShadowAtlasPassBindings(getCurrentFrameIndexHint());
		m_surfaceModule.gbufferPass = std::make_unique<GPUDrivenGBufferPass>(GPUDrivenGBufferPass::Bindings{
			.tryGetTransactionMeshForDraw = [this](uint32_t drawIndex) -> const MeshRecord*
			{
				const auto drawRecords = getActiveSceneTransactionDrawRecords();
				if (drawIndex >= drawRecords.size())
				{
					return nullptr;
				}
				return tryGetActiveSceneTransactionMesh(drawRecords[drawIndex].meshHandle);
			},
			.publishRawCullingBootstrap = [this](uint32_t frameIndex, uint32_t objectCount)
			{
				publishRawCullingBootstrapStateForFrame(frameIndex, objectCount);
			},
			.recordRawVisibilitySource = [this](bool usedRawCullingStream, uint32_t objectCount)
			{
				recordGBufferRawVisibilitySource(usedRawCullingStream, objectCount);
			},
		});
		syncGBufferPassBindings(getCurrentFrameIndexHint());
		m_lightingModule.lightPass = std::make_unique<GPUDrivenLightPass>(GPUDrivenLightPass::Bindings{
			.lightPipeline = m_lightingModule.gpuDrivenLightHdrPipeline,
		});
		m_lightingModule.skyboxPass = std::make_unique<GPUDrivenSkyboxPass>(GPUDrivenSkyboxPass::Bindings{
			.skyboxPipeline = m_lightingModule.gpuDrivenSkyboxPipeline,
		});
		m_screenSpaceModule.aoPass = std::make_unique<GPUDrivenAOPass>();
		m_screenSpaceModule.ssrPass = std::make_unique<GPUDrivenSSRPass>(GPUDrivenSSRPass::Bindings{
			.acquireTraceArgumentTable = [this](rhi::BufferHandle cameraBuffer, uint32_t cameraOffset)
			{
				return acquireSSRTempArgumentTable(cameraBuffer, cameraOffset);
			},
		});
		syncScreenSpacePassBindings(getCurrentFrameIndexHint());
		if (m_useHybridGraph)
		{
			m_radianceCacheModule.sharcUpdatePass = std::make_unique<SHaRCUpdatePass>(SHaRCUpdatePass::Bindings{
				.furnaceEnvironmentView = [this]() { return getRTGIFurnaceEnvironmentView(); },
			});
			syncSHaRCUpdatePassBindings(getCurrentFrameIndexHint());
			m_radianceCacheModule.sharcResolvePass = std::make_unique<SHaRCResolvePass>();
			syncSHaRCResolvePassBindings();
			m_hybridRTModule.rtgiTracePass = std::make_unique<RTGITracePass>(RTGITracePass::Bindings{
				.acquireArgumentTables = [this](const RTGITraceArgumentInputs& inputs)
				{
					return acquireRTGITraceArgumentTables(
						inputs.frameIndex,
						inputs.variantIndex,
						inputs.environmentView,
						inputs.gbufferPackedView,
						inputs.sceneDepthView,
						inputs.instanceShadingBuffer,
						inputs.gbuffer0View,
						inputs.vertexArenaBuffer,
						inputs.indexArenaBuffer,
						inputs.pointLightBuffer,
						inputs.spotLightBuffer,
						inputs.prevHDRView,
						inputs.tlas,
						inputs.prevDepthView,
						inputs.materialBuffer,
						inputs.activeReflectionTilesBuffer,
						inputs.radianceCacheReadBuffer,
						inputs.radianceCacheWriteBuffer,
						inputs.sharcHashEntriesBuffer,
						inputs.bindlessMaterialTextures,
						inputs.outputView,
						inputs.specularOutputView,
						inputs.linearSampler,
						inputs.cbvBuffer,
						inputs.cbvOffset,
						inputs.cbvSize);
				},
				.maybeRecordFurnaceReadback = [this](rhi::CommandBuffer& cmd, uint64_t frameNumber)
				{
					maybeRecordRTGIFurnaceReadback(cmd, frameNumber);
				},
				.furnaceAlbedoOverride = [this]() { return getRTGIFurnaceAlbedoOverride(); },
				.furnaceNormalMode = [this]() { return isRTGIFurnaceNormalMode(); },
				.furnaceHitMode = [this]() { return isRTGIFurnaceHitMode(); },
				.furnaceEnvironmentView = [this]() { return getRTGIFurnaceEnvironmentView(); },
				.furnaceWhiteInstanceBuffer = [this]() { return getRTGIFurnaceWhiteInstanceBuffer(); },
			});
			syncRTGITracePassBindings(getCurrentFrameIndexHint());
			m_hybridRTModule.unifiedPathTracePass = std::make_unique<UnifiedPathTracePass>(UnifiedPathTracePass::Bindings{
				.recordReference = [this](const PassContext& context) { (void)recordIntroReference(context); },
				.recordDebugQuad = [this](const PassContext& context) { recordPTDebugQuad(context); },
			});
			m_reconstructionModule.rtgiDenoisePass = std::make_unique<RTGIDenoisePass>();
			syncRTGIDenoisePassBindings();
			m_hybridRTModule.stochasticDirectLightPass = std::make_unique<StochasticDirectLightPass>(m_hybridRTModule.stochasticDirectLightFeature, m_hybridRTModule.directInputs);
			m_hybridRTModule.rtaoPass = std::make_unique<RTAOPass>(m_hybridRTModule.stochasticDirectLightFeature, m_hybridRTModule.directInputs);
		}
		if (m_useHybridGraph) m_surfaceModule.surfaceHistoryCapturePass = std::make_unique<SurfaceHistoryCapturePass>(&m_reconstructionModule.history.surface);
		m_radianceCacheModule.globalSDFPass = std::make_unique<GlobalSDFPass>();
		syncGlobalSDFPassBindings();
		m_debugDrawModule.ddgiDebugPass = std::make_unique<DDGIDebugPass>(DDGIDebugPass::Bindings{
			.getPublishedOutputSelection = [this]() { return getFlaxDDGIPublishedOutputSelection(); },
		});
		syncDDGIDebugPassBindings();
		m_radianceCacheModule.flaxDDGIPass = std::make_unique<FlaxDDGIPass>(FlaxDDGIPass::Bindings{
			.isFlaxStyleDDGIRequested = [this]() { return isFlaxStyleDDGIRequested(); },
			.registerDebugTexture = [this](rhi::TextureViewHandle view)
			{
				return static_cast<uint64_t>(registerDebugTexture(view));
			},
			.unregisterDebugTexture = [this](uint64_t textureId)
			{
				unregisterDebugTexture(textureId);
			},
			.noteSubstituteSuppressed = [this]() { noteSubstituteSuppressed(RTSubstituteWork::flaxDDGI); },
			.noteSubstituteExecuted = [this]() { noteSubstituteExecuted(RTSubstituteWork::flaxDDGI); },
			.disarmFlaxSingleStep = [this]() { disarmFlaxSingleStep(); },
		});
		syncFlaxDDGIPassBindings();
		m_surfaceModule.forwardPass = std::make_unique<GPUDrivenForwardPass>(GPUDrivenForwardPass::Bindings{
			.ensurePersistentIndirectStream = [this](uint32_t frameIndex, uint32_t requiredDrawCount)
			{
				ensureGPUDrivenPersistentIndirectStream(frameIndex, requiredDrawCount);
				return getGPUDrivenPersistentIndirectStreamBufferRHIHandle(frameIndex);
			},
			.dispatchVisibilityPatch = [this](rhi::CommandBuffer& commandBuffer,
			                                  uint32_t frameIndex,
			                                  rhi::BufferHandle targetIndirectBuffer,
			                                  uint32_t categoryValue,
			                                  uint32_t outputOffset,
			                                  uint32_t outputCapacity)
			{
				return prepareAndDispatchVisibilityPatch(commandBuffer,
				                                         frameIndex,
				                                         targetIndirectBuffer,
				                                         categoryValue,
				                                         outputOffset,
				                                         outputCapacity);
			},
			.recordVisibilityPatch = [this](bool patched,
			                                uint32_t transparentCapacity,
			                                uint32_t totalPersistentCapacity)
			{
				recordForwardVisibilityPatch(patched, transparentCapacity, totalPersistentCapacity);
			},
		});
		syncForwardPassBindings(getCurrentFrameIndexHint());
		m_surfaceModule.velocityPass = std::make_unique<GPUDrivenVelocityPass>(GPUDrivenVelocityPass::Bindings{
			.device = m_renderer.hasRHIDevice() ? &getRHIDevice() : nullptr,
			.velocityPipeline = m_surfaceModule.gpuDrivenVelocityPipeline,
		});
		m_reconstructionModule.taaResolvePass = std::make_unique<GPUDrivenTAAResolvePass>(GPUDrivenTAAResolvePass::Bindings{
			.onHistoryWritten = [this]() { markTAAResolveHistoryWrittenThisFrame(); },
			.setMetalFxHistoryValid = [this](bool valid) { setMetalFxHistoryValid(valid); },
		});
		m_postProcessModule.bloomPrefilterPass = std::make_unique<GPUDrivenBloomPrefilterPass>();
		m_postProcessModule.bloomDownsamplePass = std::make_unique<GPUDrivenBloomDownsamplePass>();
		m_postProcessModule.finalColorPass = std::make_unique<GPUDrivenFinalColorPass>();
		syncPostProcessPassBindings(getCurrentFrameIndexHint());
#if !defined(__ANDROID__)
		m_editorOccurrencePass =
			std::make_unique<GPUDrivenEditorOccurrencePass>(*this);
			m_editorHighlightPass =
				std::make_unique<GPUDrivenEditorHighlightPass>(*this);
			initEditorPickingResources();
			initEditorOverlayResources(frameSlotCount);
#endif
		m_presentPass = std::make_unique<GPUDrivenPresentPass>(GPUDrivenPresentPass::Bindings{
			.presentation = &m_renderer.getPresentation(),
			.getSwapchainExtent = [this]() { return m_renderer.getSwapchainExtent(); },
			.getSourceTexture = [this]() { return m_passExecutor.getTextureRHIHandle(kPassOutputHandle); },
		});
		m_imguiPass = std::make_unique<GPUDrivenImguiPass>(
			&m_imguiHost,
			&m_renderer.getPresentation(),
			[this]() { return m_renderer.getSwapchainExtent(); },
			GPUDrivenImguiPass::OverlayCallbacks{
				.getGPUCullingStats = [this]() { return m_renderer.getLastGPUCullingStats(); },
				.getRuntimeProfileSnapshot = [this]() { return getRuntimeProfileSnapshot(); },
			});

		m_passExecutor.clear();
		// Stable borrows into this renderer. Values are republished before each recording.
		m_debugDrawModule.ddgiDebugPass->setFrameInputs(&m_hybridRTModule.rtSchedule);
		m_radianceCacheModule.flaxDDGIPass->setFrameInputs(&m_hybridRTModule.rtSchedule, &m_hybridRTModule.introSchedule);
		m_screenSpaceModule.aoPass->setFrameInputs(&m_hybridRTModule.rtSchedule);
		m_shadowModule.csmShadowPass->setFrameInputs(&m_visibilityFrame, &m_hybridRTModule.rtSchedule);
		m_geometryModule.gpuCullingPass->setFrameInputs(&m_visibilityFrame);
		m_surfaceModule.depthPrepass->setFrameInputs(&m_visibilityFrame);
		m_surfaceModule.depthPyramidPass->setFrameInputs(&m_visibilityFrame);
		m_postProcessModule.finalColorPass->setFrameInputs(&m_hybridRTModule.introSchedule);
		m_surfaceModule.forwardPass->setFrameInputs(&m_visibilityFrame);
		m_surfaceModule.gbufferPass->setFrameInputs(&m_visibilityFrame);
		m_shadowModule.shadowAtlasPass->setFrameInputs(&m_hybridRTModule.rtSchedule);
		m_screenSpaceModule.ssrPass->setFrameInputs(&m_hybridRTModule.rtSchedule);
		if (m_useHybridGraph)
		{
			m_reconstructionModule.rtgiDenoisePass->setFrameInputs(&m_hybridRTModule.rtSchedule);
			m_hybridRTModule.rtgiTracePass->setFrameInputs(&m_hybridRTModule.rtSchedule, &m_hybridRTModule.introSchedule);

		}
		const RasterGraph stages{
			m_passExecutor, m_geometryModule, m_surfaceModule, m_shadowModule, m_lightingModule,
			m_screenSpaceModule, m_radianceCacheModule, m_reconstructionModule, m_postProcessModule,
			m_debugDrawModule, m_visibilitySortPass.get(),
#if !defined(__ANDROID__)
			m_editorOccurrencePass.get(),
#else
			nullptr,
#endif
		};
		if (m_program.type == RendererType::legacyGpuDriven)
			stages.hybrid(m_hybridRTModule);
		else if (m_useHybridGraph)
			m_program.composeHybrid(stages, m_hybridRTModule);
		else
			m_program.composeRaster(stages);

#if !defined(__ANDROID__)
			m_passExecutor.addPass(*m_editorHighlightPass);
			if (m_editorOverlayPass != nullptr)
			{
				m_passExecutor.addPass(
					*m_editorOverlayPass);
				(void)m_passExecutor.setPassEnabled(*m_editorOverlayPass, false);
			}
#endif
		m_passExecutor.addPass(*m_presentPass);
		m_passExecutor.addPass(*m_imguiPass);
		bindStaticPassResources();
		m_passExecutor.bindTexture({
			.handle = kPassDepthPyramidHandle,
			.rhiTexture = m_surfaceModule.hiZDepthPyramid.getImageHandle(),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::Undefined,
			.isSwapchain = false,
		});
		initTransparentVisibilityPatchResources();
		initPhase7Resources();
		bindPhase7PassResources();
		m_radianceCacheModule.globalSDFPass->initResources(getRHIDevice(), frameSlotCount);
		initDDGIResources();
		m_visibilityResources.reset(frameSlotCount);
		if (kEnableShippingVisibilitySort)
		{
			initVisibilitySortResources();
		}
		initLightingPipelines();
		initPhase7Pipelines();
	}

	void GPUDrivenRenderer::shutdown(rhi::Surface& surface)
	{
		shutdownInternal(&surface);
	}

	void GPUDrivenRenderer::shutdownHeadless()
	{
		shutdownInternal(nullptr);
	}

	void GPUDrivenRenderer::shutdownInternal(rhi::Surface* surface)
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.Shutdown");
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		bool shutdownWaitRequired = m_sceneTransactionBridge != nullptr;
#if !defined(__ANDROID__)
		{
			const std::lock_guard lock(m_editorPickingMutex);
			shutdownWaitRequired = shutdownWaitRequired ||
				m_editorPickingTarget != nullptr ||
				!m_editorPickingTickets.empty() ||
				!m_retiredEditorPickingTickets.empty() ||
				!m_unfencedEditorPickingTickets.empty();
		}
#endif
		if (shutdownWaitRequired &&
			m_renderer.sceneTransactionDeviceInitialized())
		{
			m_renderer.waitForIdle(editor::SceneDeviceIdleReason::Shutdown);
		}
		m_sceneTransactionRendererStateLease.reset();
		m_sceneTransactionBridge.reset();
		m_sceneTransactionRendererState.store(nullptr, std::memory_order_release);
		m_sceneTransactionRendererStateGeneration = 0u;
		m_sceneTransactionAppliedRegistryGeneration = 0u;
		if (m_renderer.hasRHIDevice())
		{
			rhi::Device& device = getRHIDevice();
			if (!m_transactionShadowPackedStorage.shadowPackedVertexBuffer.buffer.isNull())
			{
				device.destroyBuffer(m_transactionShadowPackedStorage.shadowPackedVertexBuffer.buffer);
				m_transactionShadowPackedStorage.shadowPackedVertexBuffer = {};
			}
			if (!m_transactionShadowPackedStorage.shadowPackedIndexBuffer.buffer.isNull())
			{
				device.destroyBuffer(m_transactionShadowPackedStorage.shadowPackedIndexBuffer.buffer);
				m_transactionShadowPackedStorage.shadowPackedIndexBuffer = {};
			}
		}
		m_transactionShadowPackedStorage.shadowPackedMeshes.clear();
		m_transactionShadowPackedGeneration = 0u;
#endif

#if !defined(__ANDROID__)
				shutdownEditorPickingResources();
#endif
		if (m_renderer.hasRHIDevice())
		{
			m_renderer.waitForIdle();
		}
		shutdownLightingPipelines();
		shutdownPhase7Pipelines();
		if (kEnableShippingVisibilitySort)
		{
			shutdownVisibilitySortResources();
		}
		shutdownTransparentVisibilityPatchResources();
		shutdownPhase7Resources();
		shutdownPTDebugQuadResources();
		shutdownIntroReferenceResources();
		m_radianceCacheModule.sharcRenderer.shutdown(m_renderer);
		m_hybridRTModule.hybridTelemetry.shutdown(m_renderer);
		clearDDGIMeshSDF();
		shutdownDDGIResources();
		if (m_renderer.hasRHIDevice())
		{
			m_rtSceneModule.shutdown(getRHIDevice());
		}
		if (m_radianceCacheModule.globalSDFPass != nullptr)
		{
			m_radianceCacheModule.globalSDFPass->shutdownResources();
		}
			m_visibilityResources.clear();
				m_passExecutor.clearResourceBindings();
#if !defined(__ANDROID__)
				if (m_editorOverlayPass != nullptr)
				{
					(void)m_passExecutor.setPassEnabled(*m_editorOverlayPass, false);
				}
				// The overlay remains registered until its own shutdown has completed;
				// this lets the lifecycle code resolve any prepared ticket before the
				// executor drops the pass entry.
				shutdownEditorOverlayResources();
#endif
				m_passExecutor.setResourceTable(nullptr);
				m_passExecutor.clear();
				m_imguiPass.reset();
		m_presentPass.reset();
#if !defined(__ANDROID__)
			m_editorOverlayPass.reset();
			m_editorHighlightPass.reset();
		m_editorOccurrencePass.reset();
#endif
		m_postProcessModule.releasePasses();
		m_debugDrawModule.releasePasses();
		m_surfaceModule.releasePasses();
		m_reconstructionModule.releasePasses();
		m_hybridRTModule.releasePasses();
		m_radianceCacheModule.releasePasses();
		m_screenSpaceModule.releasePasses();
		m_lightingModule.releasePasses();
		m_shadowModule.releasePasses();
		m_geometryModule.releasePasses();
		if (m_visibilitySortPass != nullptr)
		{
			m_visibilitySortPass.reset();
		}
		if (m_geometryModule.enableExperimentalMeshletPath)
		{
			m_geometryModule.meshletBuffer.deinit();
		}
		m_surfaceModule.hiZDepthPyramid.shutdown();
		shutdownIBLResources();
		shutdownLightingResources();
		m_sceneRegistry.deinit();
		m_sceneResources.detachImGuiRenderer();
		m_imguiHost.shutdown();
		if (m_renderer.hasRHIDevice())
		{
			m_pipelineResources.destroy(getRHIDevice());
			m_surfaceModule.pipelines.destroy(getRHIDevice());
			m_shadowModule.pipelines.destroy(getRHIDevice());
			m_debugDrawModule.pipelines.destroy(getRHIDevice());
			m_geometryModule.pipelines.destroy(getRHIDevice());
		}
		shutdownCSMShadowResources();
		destroyPassGpuProfileResources();
		if (surface != nullptr)
			m_renderer.shutdown(*surface);
		else
			m_renderer.shutdownHeadless();
		m_reconstructionModule.history.shutdown();
		syncPostProcessTemporalBindings();
	}

	void GPUDrivenRenderer::resetTemporalAndPersistentTextureStates()
	{
		m_reconstructionModule.history.resetImages();
		syncPostProcessTemporalBindings();
	}

	void GPUDrivenRenderer::bindStaticPassResources()
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.BindStaticPassResources");
		for (size_t gbufferIndex = 0; gbufferIndex < m_reconstructionModule.history.gbufferResourceStates.size(); ++gbufferIndex)
		{
			m_reconstructionModule.history.gbufferResourceStates[gbufferIndex].track(getSceneGBufferImage(static_cast<uint32_t>(gbufferIndex)));
		}

		m_reconstructionModule.history.sceneColorHdrResourceState.track(getSceneColorHdrImage());
		m_reconstructionModule.history.velocityResourceState.track(getVelocityImage());
		m_reconstructionModule.history.depthResourceState.track(getSceneDepthImage(), rhi::ResourceState::Undefined);
		m_reconstructionModule.history.csmResourceState.track(getCSMShadowResources().getCascadeImage());

		m_passExecutor.setResourceTable(&m_renderer.getRHIDevice());
		m_passExecutor.bindBuffer({
			.handle = kPassVertexBufferHandle,
			.rhiBuffer = m_renderer.getVertexBufferHandle(),
		});
		m_passExecutor.bindTexture({
			.handle = kPassGBuffer0Handle,
			.rhiTexture = getSceneGBufferImage(0),
			.aspect = rhi::TextureAspect::color,
			.initialState = m_reconstructionModule.history.gbufferResourceStates[0].state,
			.isSwapchain = false,
		});
		m_passExecutor.bindTexture({
			.handle = kPassGBuffer1Handle,
			.rhiTexture = getSceneGBufferImage(1),
			.aspect = rhi::TextureAspect::color,
			.initialState = m_reconstructionModule.history.gbufferResourceStates[1].state,
			.isSwapchain = false,
		});
		m_passExecutor.bindTexture({
			.handle = kPassGBuffer2Handle,
			.rhiTexture = getSceneGBufferImage(2),
			.aspect = rhi::TextureAspect::color,
			.initialState = m_reconstructionModule.history.gbufferResourceStates[2].state,
			.isSwapchain = false,
		});
		m_passExecutor.bindTexture({
			.handle = kPassSceneDepthHandle,
			.rhiTexture = getSceneDepthImage(),
			.aspect = sceneDepthTextureAspect(getSceneDepthFormat()),
			.initialState = m_reconstructionModule.history.depthResourceState.state,
			.isSwapchain = false,
		});
		m_passExecutor.bindTexture({
			.handle = kPassShadowHandle,
			.rhiTexture = m_sceneResources.getShadowMapImage(),
			.aspect = rhi::TextureAspect::depth,
			// After swapchain rebuild, cmdInitImageLayout initializes shadow map to GENERAL
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		m_passExecutor.bindTexture({
			.handle = kPassCSMShadowHandle,
			.rhiTexture = getCSMShadowResources().getCascadeImage(),
			.aspect = rhi::TextureAspect::depth,
			// Stable CSM layers retain their contents across frames.
			.initialState = m_reconstructionModule.history.csmResourceState.state,
			.isSwapchain = false,
		});
		m_passExecutor.bindTexture({
			.handle = kPassDepthPyramidHandle,
			.rhiTexture = m_sceneResources.getDepthPyramidImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		m_passExecutor.bindTexture({
			.handle = kPassOutputHandle,
			.rhiTexture = getOutputTextureImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		m_passExecutor.bindTexture({
			.handle = kPassSceneColorHdrHandle,
			.rhiTexture = getSceneColorHdrImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = m_reconstructionModule.history.sceneColorHdrResourceState.state,
			.isSwapchain = false,
		});
		m_passExecutor.bindTexture({
			.handle = kPassBloomHalfHandle,
			.rhiTexture = getBloomHalfImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		m_passExecutor.bindTexture({
			.handle = kPassBloomQuarterHandle,
			.rhiTexture = getBloomQuarterImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		m_passExecutor.bindTexture({
			.handle = kPassBloomEighthHandle,
			.rhiTexture = getBloomEighthImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		m_passExecutor.bindTexture({
			.handle = kPassBloomSixteenthHandle,
			.rhiTexture = getBloomSixteenthImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		m_passExecutor.bindTexture({
			.handle = kPassBloomThirtySecondHandle,
			.rhiTexture = getBloomThirtySecondImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		m_passExecutor.bindTexture({
			.handle = kPassBloomUpsampleSixteenthHandle,
			.rhiTexture = getBloomUpsampleSixteenthImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		m_passExecutor.bindTexture({
			.handle = kPassBloomUpsampleEighthHandle,
			.rhiTexture = getBloomUpsampleEighthImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		m_passExecutor.bindTexture({
			.handle = kPassBloomUpsampleQuarterHandle,
			.rhiTexture = getBloomUpsampleQuarterImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		m_passExecutor.bindTexture({
			.handle = kPassBloomOutputHandle,
			.rhiTexture = getBloomOutputImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		m_passExecutor.bindTexture({
			.handle = kPassVelocityHandle,
			.rhiTexture = getVelocityImage(),
			.aspect = rhi::TextureAspect::color,
			.initialState = m_reconstructionModule.history.velocityResourceState.state,
			.isSwapchain = false,
		});
		m_passExecutor.bindTexture({
			.handle = kPassSceneColorHistoryReadHandle,
			.rhiTexture = getSceneColorHistoryImage(1),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
		m_passExecutor.bindTexture({
			.handle = kPassSceneColorHistoryWriteHandle,
			.rhiTexture = getSceneColorHistoryImage(0),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::General,
			.isSwapchain = false,
		});
	}

	RuntimeProfileSnapshot GPUDrivenRenderer::getRuntimeProfileSnapshot() const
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
		snapshot.identity = m_passGpuProfile.latestIdentity;
		snapshot.gpuPassAvailable = m_passGpuProfile.latestAvailable;
		snapshot.gpuPassAvailable.resize(safePassCount, 0);
		return snapshot;
	}

	void GPUDrivenRenderer::ensurePassGpuProfileResources()
	{
		if (m_passGpuProfile.passNames.size() != m_passExecutor.getPassCount())
		{
			createPassGpuProfileResources();
			return;
		}
		for (size_t passIndex = 0; passIndex < m_passExecutor.getPassCount(); ++passIndex)
		{
			const PassNode* pass = m_passExecutor.getPass(passIndex);
			const char* passName = pass != nullptr ? pass->getName() : "Unknown";
			if (m_passGpuProfile.passNames[passIndex] != passName)
			{
				createPassGpuProfileResources();
				return;
			}
		}
	}

	void GPUDrivenRenderer::createPassGpuProfileResources()
	{
		destroyPassGpuProfileResources();

		if (!m_renderer.hasRHIDevice())
		{
			return;
		}

		rhi::Device& device = getRHIDevice();
		m_passGpuProfile.timestampPeriodNs = device.getTimestampPeriodNs();
		m_passGpuProfile.queryCount = static_cast<uint32_t>(m_passExecutor.getPassCount() * 2);
		m_passGpuProfile.passNames.clear();
		m_passGpuProfile.latestCpuPassDurationsMs.clear();
		m_passGpuProfile.latestPassDurationsMs.clear();
		m_passGpuProfile.latestValid = false;
		m_passGpuProfile.latestIdentity = {};
		m_passGpuProfile.latestAvailable.clear();
		m_passGpuProfile.frames.clear();
		m_passGpuProfile.currentCpuPassStartNs.clear();

		const uint32_t frameSlotCount = m_renderer.getFrameResourceCount();
		if (m_passGpuProfile.queryCount == 0 || frameSlotCount == 0)
		{
			return;
		}

		m_passGpuProfile.passNames.reserve(m_passExecutor.getPassCount());
		for (size_t passIndex = 0; passIndex < m_passExecutor.getPassCount(); ++passIndex)
		{
			const PassNode* pass = m_passExecutor.getPass(passIndex);
			m_passGpuProfile.passNames.push_back(pass != nullptr ? pass->getName() : "Unknown");
		}
		m_passGpuProfile.latestCpuPassDurationsMs.assign(m_passExecutor.getPassCount(), 0.0);
		m_passGpuProfile.latestPassDurationsMs.assign(m_passExecutor.getPassCount(), 0.0);
		m_passGpuProfile.currentCpuPassStartNs.assign(m_passExecutor.getPassCount(), 0ull);

		m_passGpuProfile.frames.resize(frameSlotCount);
		for (PassGpuProfileFrame& frame : m_passGpuProfile.frames)
		{
			frame.queryPool = device.createQueryPool(m_passGpuProfile.queryCount);
			frame.cpuPassDurationsMs.assign(m_passExecutor.getPassCount(), 0.0);
			frame.available.resize(m_passExecutor.getPassCount());
			frame.queryData.resize(static_cast<size_t>(m_passGpuProfile.queryCount) * 2u);
			frame.passDurationsMs.assign(m_passExecutor.getPassCount(), 0.0);
			frame.valid = false;
			frame.hasRecordedQueries = false;
		}
	}

	void GPUDrivenRenderer::destroyPassGpuProfileResources()
	{
		if (m_renderer.hasRHIDevice())
		{
			rhi::Device& device = getRHIDevice();
			for (PassGpuProfileFrame& frame : m_passGpuProfile.frames)
			{
				if (!frame.queryPool.isNull())
				{
					device.destroyQueryPool(frame.queryPool);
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
		m_passGpuProfile.latestIdentity = {};
		m_passGpuProfile.latestAvailable.clear();
		m_passGpuProfile.queryCount = 0;
		m_passGpuProfile.timestampPeriodNs = 0.0f;
		m_passGpuProfile.currentCpuPassStartNs.clear();
	}

	void GPUDrivenRenderer::resolvePassGpuProfileResults(const FrameContext& frameContext)
	{
		const uint32_t frameIndex = frameContext.frameIndex;
		if (frameIndex >= m_passGpuProfile.frames.size() || m_passGpuProfile.queryCount == 0
			|| !m_renderer.hasRHIDevice())
		{
			return;
		}

		PassGpuProfileFrame& frame = m_passGpuProfile.frames[frameIndex];
		if (frame.queryPool.isNull() || !frame.hasRecordedQueries)
		{
			return;
		}

		frame.hasRecordedQueries = false;
		if (!frame.identity.submission.isValid() ||
		    frame.identity.executionSerial <= m_passGpuProfile.latestIdentity.executionSerial) return;
		auto& queryData = frame.queryData;
		std::fill(queryData.begin(), queryData.end(), 0ull);
		std::fill(frame.available.begin(), frame.available.end(), 0);
		if (!getRHIDevice().getQueryPoolResultsWithAvailability(frame.queryPool, 0, queryData))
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
			frame.available[passIndex] = 1;
			anyValidPass = true;
		}

		frame.valid = anyValidPass;
		m_passGpuProfile.latestIdentity = frame.identity;
		m_passGpuProfile.latestAvailable = frame.available;
		m_passGpuProfile.latestCpuPassDurationsMs = frame.cpuPassDurationsMs;
		m_passGpuProfile.latestPassDurationsMs = frame.passDurationsMs;
		m_passGpuProfile.latestValid = anyValidPass;
	}

	void GPUDrivenRenderer::resetPassGpuProfileQueries(const FrameContext& frame)
	{
		if (frame.commandBuffer == nullptr || frame.frameIndex >= m_passGpuProfile.frames.size()
			|| m_passGpuProfile.queryCount == 0)
		{
			return;
		}

		const rhi::QueryPoolHandle queryPool = m_passGpuProfile.frames[frame.frameIndex].queryPool;
		if (queryPool.isNull())
		{
			return;
		}

		auto& slot = m_passGpuProfile.frames[frame.frameIndex];
		slot.identity = {};
		std::fill(slot.cpuPassDurationsMs.begin(), slot.cpuPassDurationsMs.end(), 0.0);
		frame.commandBuffer->resetQueryPool(queryPool, 0, m_passGpuProfile.queryCount);
		m_passGpuProfile.frames[frame.frameIndex].valid = false;
		m_passGpuProfile.frames[frame.frameIndex].hasRecordedQueries = false;
	}

	void GPUDrivenRenderer::writePassGpuProfileTimestamp(const PassContext& context, uint32_t passIndex,
	                                                     bool isBegin) const
	{
		if (context.commandBuffer == nullptr || context.frameIndex >= m_passGpuProfile.frames.size()
			|| m_passGpuProfile.queryCount == 0)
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

	void GPUDrivenRenderer::PassProfilingHooks::beforePass(const PassContext& context, const PassNode& pass,
	                                                       uint32_t passIndex) const
	{
		if (renderer != nullptr)
		{
			if (&pass == renderer->m_presentPass.get())
			{
				renderer->m_renderer.acquireSwapchainImageForPresent();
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

	void GPUDrivenRenderer::PassProfilingHooks::afterPass(const PassContext& context, const PassNode& pass,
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

	bool GPUDrivenRenderer::executePassGraph(
		const RenderParams& params,
		const RenderDevice::FrameSlotReadyCallback& onFrameSlotReady)
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.ExecutePassGraph");
		FrameContext frame{};
		{
			demo::profiling::ScopedCpuRange rendererPreRecordRange("RendererPreRecord");

			{
				demo::profiling::ScopedCpuRange profileSetupRange("RendererPreRecord.ProfileSetup");
				ensurePassGpuProfileResources();
			}

			{
				demo::profiling::ScopedCpuRange resizeCheckRange("RendererPreRecord.ResizeCheck");
				m_renderer.syncViewportSize(params.viewportSize);
			}

			if (!m_renderer.prepareFrameResources(frame))
				return false;

			ASSERT(frame.isValid(), "prepareFrameResources must produce a valid FrameContext");
			ASSERT(frame.frameIndex < m_renderer.getFrameResourceCount(),
			       "Prepared frame index must map to frame user data");
			{
				demo::profiling::ScopedCpuRange resolveProfileRange("PrepareFrameResources.ResolvePassGpuProfileResults");
				resolvePassGpuProfileResults(frame);
			}

			if (onFrameSlotReady)
			{
				demo::profiling::ScopedCpuRange frameSlotReadyRange(
					"RendererPreRecord.FrameSlotReadyCallback");
				onFrameSlotReady(frame);
				ASSERT(m_renderer.getCurrentFrameIndexHint() == frame.frameIndex,
				       "Frame-slot callback must not advance the frame ring");
			}

			{
				demo::profiling::ScopedCpuRange cacheStatsRange("RendererPreRecord.CacheGPUCullingStats");
				m_renderer.cacheGPUCullingStats(frame,
				                                params.debugOptions.showGPUCullingOverlay);
			}
		}

		{
			demo::profiling::ScopedCpuRange recordCommandBufferRange("RecordCommandBuffer");
			rhi::CommandBuffer& cmdBuffer = m_renderer.beginCommandRecording();
			ASSERT(&cmdBuffer == frame.commandBuffer,
			       "GPUDrivenRenderer::executePassGraph command buffer must match FrameContext");
			(void)cmdBuffer;
			recordPassGraph(frame, params);
		}
		const auto recorded = m_passExecutor.execution();
		m_renderer.endFrame(frame);
		m_passExecutor.commitSubmission(recorded.serial, frame.submission);
		if (recorded.frameIndex < m_passGpuProfile.frames.size())
		{
			auto& slot = m_passGpuProfile.frames[recorded.frameIndex];
			slot.identity = {recorded.frameNumber, recorded.serial, recorded.frameIndex, frame.submission};
			slot.hasRecordedQueries = !slot.queryPool.isNull();
		}
		return true;
	}

	void GPUDrivenRenderer::recordPassGraph(const FrameContext& frame, const RenderParams& params)
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.RecordPassGraph");
		ASSERT(frame.isValid(), "GPUDrivenRenderer::recordPassGraph requires a valid FrameContext");
		const uint32_t currentFrameIndex = frame.frameIndex;
		const RenderDevice::PreparedFrameRecording prepared =
			m_renderer.prepareFrameRecording(frame, params);

		// Route through pass executor to orchestrate multi-pass rendering.
		// Static resources (GBuffer, SceneDepth, Shadow, CSM, Output, VertexBuffer) are already bound
		// in bindStaticPassResources() and persist across frames.
		// Only bind dynamic per-frame resources here.
		m_passExecutor.bindBuffer({
			.handle = kTransientAllocatorBufferHandle,
			.rhiBuffer = prepared.transientAllocator->getBufferHandle(),
		});
		m_passExecutor.bindBuffer({
			.handle = kPassPointLightBufferHandle,
			.rhiBuffer = m_lightingModule.sceneLightResources.getPointLightBuffer(currentFrameIndex),
		});
		m_passExecutor.bindBuffer({
			.handle = kPassSpotLightBufferHandle,
			.rhiBuffer = m_lightingModule.sceneLightResources.getSpotLightBuffer(currentFrameIndex),
		});
		m_passExecutor.bindBuffer({
			.handle = kPassPointLightCoarseBoundsHandle,
			.rhiBuffer = m_lightingModule.sceneLightResources.getPointCoarseBoundsBuffer(currentFrameIndex),
		});
		m_passExecutor.bindBuffer({
			.handle = kPassSpotLightCoarseBoundsHandle,
			.rhiBuffer = m_lightingModule.sceneLightResources.getSpotCoarseBoundsBuffer(currentFrameIndex),
		});
		m_passExecutor.bindBuffer({
			.handle = kPassLightCoarseCullingUniformHandle,
			.rhiBuffer = m_lightingModule.sceneLightResources.getCoarseCullingUniformBuffer(currentFrameIndex),
		});
		m_passExecutor.bindBuffer({
			.handle = kPassClusteredLightUniformHandle,
			.rhiBuffer = m_lightingModule.lightResources.getClusteredUniformBuffer(currentFrameIndex),
		});
		m_passExecutor.bindBuffer({
			.handle = kPassClusterLightCountsHandle,
			.rhiBuffer = m_lightingModule.lightResources.getClusterCountsBuffer(currentFrameIndex),
		});
		m_passExecutor.bindBuffer({
			.handle = kPassClusterLightIndicesHandle,
			.rhiBuffer = m_lightingModule.lightResources.getClusterIndicesBuffer(currentFrameIndex),
		});
		m_passExecutor.bindBuffer({
			.handle = kPassClusterLightStatsHandle,
			.rhiBuffer = m_lightingModule.lightResources.getClusterStatsBuffer(currentFrameIndex),
		});
		m_passExecutor.bindBuffer({
			.handle = kPassGPUCullObjectBufferHandle,
			.rhiBuffer = prepared.gpuCullObjectBuffer,
		});
		m_passExecutor.bindBuffer({
			.handle = kPassGPUCullDrawCountHandle,
			.rhiBuffer = getGPUCullingDrawCountBufferRHIHandle(currentFrameIndex),
		});
		m_passExecutor.bindBuffer({
			.handle = kPassGPUCullIndirectBufferHandle,
			.rhiBuffer = prepared.gpuCullIndirectBuffer,
		});
		m_passExecutor.bindBuffer({
			.handle = kPassGPUCullStatsBufferHandle,
			.rhiBuffer = prepared.gpuCullStatsBuffer,
		});
		m_passExecutor.bindBuffer({
			.handle = kPassGPUCullUniformBufferHandle,
			.rhiBuffer = prepared.gpuCullUniformBuffer,
		});
		m_passExecutor.bindBuffer({
			.handle = kPassGPUCullResultBufferHandle,
			.rhiBuffer = prepared.gpuCullResultBuffer,
		});

		const uint64_t frameNumber = m_renderer.getFrameNumber();
		// Refresh per-frame pass bindings after slot preparation / resize / scene refresh.
		refreshPassBindings(currentFrameIndex);
		PassRecordingStats recordingStats{.slot = currentFrameIndex, .frameNumber = frameNumber};
		m_renderer.resetRecordingStats(currentFrameIndex, frameNumber);
		const demo::PassContext context{
			.transientAllocator = prepared.transientAllocator,
			.frameIndex = currentFrameIndex,
			.frameNumber = frameNumber,
			.passIndex = 0u,
			.params = &params,
			.cameraAlloc = prepared.cameraAlloc,
			.cameraAllocValid = true,
			.commandBuffer = frame.commandBuffer,
			// A314: the frame owner publishes its binding environment once per frame.
			.passBindings = &m_passBindings,
			.recordingStats = &recordingStats,
		};
		if (m_useHybridGraph)
		{
			m_hybridRTModule.directInputs = DirectLightingInputs{
				.direct = isHybridRTDirectLightingActive(),
				.ao = isRTAOActive(),
				.acceleration = &getASManager(),
				.geometry = &getGeometryMaterialDB(),
				.config = &getDDGIConfig(),
				.temporalFrame = getTemporalFrameCounter(),
				.pointCount = static_cast<uint32_t>(getActivePointLightCount()),
				.spotCount = static_cast<uint32_t>(getActiveSpotLightCount()),
				.emissiveCount = static_cast<uint32_t>(getEmissiveLightCount()),
				.device = &getRenderDevice(),
				.sampler = getLinearRepeatSampler(),
				.surface = &getTemporalSurfaceHistory(),
				.reconstruction = &getSignalReconstruction(),
				.instances = getRTGIInstanceBuffer(),
				.vertices = getRTGeometryVertexArena(),
				.indices = getRTGeometryIndexArena(),
				.points = getRTGIPointLightBuffer(currentFrameIndex),
				.spots = getRTGISpotLightBuffer(currentFrameIndex),
				.emissive = getEmissiveLightBuffer(),
			};
		}
		resetPassGpuProfileQueries(frame);

		{
			auto* graphics = getRHIDevice().getQueue(rhi::QueueClass::graphics);
			if (!graphics) throw std::logic_error("Pass graph requires a graphics queue");
			m_passExecutor.execute(context, &m_passProfilingHooks, graphics->identity());
		}

		m_renderer.setRecordingStats(recordingStats.slot,
		                             recordingStats.frameNumber,
		                             recordingStats.cullInputs,
		                             recordingStats.gbufferDirectDraws,
		                             recordingStats.gbufferIndirectLimit);

	}

	void GPUDrivenRenderer::initFlaxDDGIResources()
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.InitFlaxDDGI");
		if (!isFlaxStyleDDGIRequested()) return;
		// RTGI replaces the Flax probe chain (and its surface atlas); skip init.
		if (isRTGIEnabled()) return;

		waitForIdle();

		const DDGIConfig& config = getDDGIConfig();
		const uint32_t cascadeCount =
			std::min(config.maxCascades, FlaxDDGIResources::kMaxCascades);
		std::vector<glm::uvec3> probesPerCascade(cascadeCount);
		for (uint32_t c = 0; c < cascadeCount; ++c) {
			probesPerCascade[c] = FlaxDDGIResources::computeProbesPerCascade(config, c, cascadeCount);
		}

		m_radianceCacheModule.flaxDDGIResources.init(getRHIDevice(), config, probesPerCascade);

		if (config.enableGlobalSurfaceAtlas)
		{
			m_radianceCacheModule.surfaceAtlasPass.init(getRHIDevice(), config);
			m_radianceCacheModule.surfaceAtlasRasterPass.init(getRHIDevice(), m_radianceCacheModule.surfaceAtlasPass,
			                              &m_geometryModule.sceneMeshPool,
			                              &m_sceneResources);
		}
		syncFlaxDDGIPassBindings();
		m_radianceCacheModule.flaxDDGIPass->initResources(
			getRHIDevice(), getFrameSlotCount());
		if (m_debugDrawModule.ddgiDebugPass != nullptr)
		{
			syncDDGIDebugPassBindings();
			m_debugDrawModule.ddgiDebugPass->initResources(
				getRHIDevice(), getFrameSlotCount());
		}
		if (m_radianceCacheModule.ddgiMeshSDFLoaded && m_radianceCacheModule.globalSDFPass != nullptr)
		{
			m_radianceCacheModule.globalSDFPass->setMeshSDFList(&m_radianceCacheModule.ddgiMeshSDFEntry, 1u);
		}

		m_radianceCacheModule.flaxDDGICascades.clear();
		syncDDGIDebugPassBindings();
		m_radianceCacheModule.flaxCascadeFrameCounters.assign(cascadeCount, 0u);
		m_radianceCacheModule.flaxLastCameraPosition = glm::vec3(0.0f);
		m_radianceCacheModule.flaxCascadesNeedUpdate = true;
		const auto& ppc = m_radianceCacheModule.flaxDDGIResources.getProbesPerCascade();
		LOGI("Flax DDGI R1: %u cascades, probes=[%s], atlas=%s",
		     cascadeCount,
		     [&]() { std::string s; for (auto& p : ppc) s += std::to_string(p.x)+"x"+std::to_string(p.y)+"x"+std::to_string(p.z)+" "; return s; }().c_str(),
		     config.enableGlobalSurfaceAtlas ? "yes" : "no");
	}

	glm::vec3 GPUDrivenRenderer::computeFlaxCoverageCenter(const glm::vec3& cameraPosition) const
	{
		glm::vec3 coverageBoundsMin{};
		glm::vec3 coverageBoundsMax{};
		bool coverageBoundsValid = false;
		// Runtime scene bounds include the current glTF node hierarchy transforms.
		// Baked SDF bounds are static and are only a fallback when no scene is active.
		if (m_sceneView.sceneBoundsValid)
		{
			coverageBoundsMin = m_sceneView.sceneBoundsMin;
			coverageBoundsMax = m_sceneView.sceneBoundsMax;
			coverageBoundsValid = true;
		}
		else if (m_radianceCacheModule.globalSDFPass != nullptr && m_radianceCacheModule.globalSDFPass->getVolume().resolution > 0u)
		{
			coverageBoundsMin = m_radianceCacheModule.globalSDFPass->getVolume().worldBoundsMin;
			coverageBoundsMax = m_radianceCacheModule.globalSDFPass->getVolume().worldBoundsMax;
			coverageBoundsValid = true;
		}
		if (!coverageBoundsValid)
		{
			return cameraPosition;
		}

		const DDGIConfig& config = getDDGIConfig();
		const float coverageRadius = std::max(config.giDistance, config.probeSpacing);
		const auto& probesPerCascade = m_radianceCacheModule.flaxDDGIResources.getProbesPerCascade();
		glm::vec3 coverageHalfExtent(coverageRadius);
		if (!probesPerCascade.empty())
		{
			const glm::vec3 probeIntervals =
				glm::max(glm::vec3(probesPerCascade.front()) - glm::vec3(1.0f), glm::vec3(0.0f));
			coverageHalfExtent = probeIntervals * config.probeSpacing * 0.5f;
		}

		const glm::vec3 sceneBoundsCenter =
			(coverageBoundsMin + coverageBoundsMax) * 0.5f;
		const glm::vec3 sceneHalfExtent =
			(coverageBoundsMax - coverageBoundsMin) * 0.5f;
		const bool compactSceneFits = glm::all(glm::lessThanEqual(sceneHalfExtent, coverageHalfExtent));
		if (compactSceneFits)
		{
			const glm::vec3 minimumCenter = coverageBoundsMax - coverageHalfExtent;
			const glm::vec3 maximumCenter = coverageBoundsMin + coverageHalfExtent;
			const glm::vec3 minimumGridCenter =
				glm::ceil(minimumCenter / config.probeSpacing) * config.probeSpacing;
			const glm::vec3 maximumGridCenter =
				glm::floor(maximumCenter / config.probeSpacing) * config.probeSpacing;
			if (glm::all(glm::lessThanEqual(minimumGridCenter, maximumGridCenter)))
			{
				const glm::vec3 preferredGridCenter =
					glm::round(cameraPosition / config.probeSpacing) * config.probeSpacing;
				return glm::clamp(
					preferredGridCenter, minimumGridCenter, maximumGridCenter);
			}
			return glm::clamp(cameraPosition, minimumCenter, maximumCenter);
		}

		const bool cameraInsideCoverageBounds =
			glm::all(glm::greaterThanEqual(cameraPosition, coverageBoundsMin))
			&& glm::all(glm::lessThanEqual(cameraPosition, coverageBoundsMax));
		if (cameraInsideCoverageBounds)
		{
			return cameraPosition;
		}

		const glm::vec3 cameraContainmentHalfExtent = glm::max(
			coverageHalfExtent - glm::vec3(config.probeSpacing),
			glm::vec3(config.probeSpacing));
		return glm::clamp(
			sceneBoundsCenter,
			cameraPosition - cameraContainmentHalfExtent,
			cameraPosition + cameraContainmentHalfExtent);
	}

	void GPUDrivenRenderer::updateFlaxCascadeScheduling(const glm::vec3& cameraPos)
	{
		if (m_radianceCacheModule.flaxDDGIResources.isInitialized() &&
		    m_radianceCacheModule.flaxDDGIResources.getCascadeCount())
			m_radianceCacheModule.updateCascades(cameraPos, computeFlaxCoverageCenter(cameraPos));
	}

	void GPUDrivenRenderer::disarmFlaxSingleStep()
{
  DDGIConfig config = getEditableDDGIConfig();
  config.flaxGISingleStep = false;
  config.flaxGIFreeze = true; // re-freeze after single step
  setEditableDDGIConfig(config);
}

void GPUDrivenRenderer::rebuildSurfaceAtlasObjects()
{
	auto& dataManager = m_radianceCacheModule.surfaceAtlasPass.getDataManager();
	if (dataManager.getFrameIndex() == 0)
	{
		// First registration: iterate all scene objects
		const auto& meshPool = m_geometryModule.sceneMeshPool;
		for (const auto& [meshKey, objectHandle] : m_objectHandleByMeshHandle)
		{
			// Unpack mesh key: generation in high 32, index in low 32
			const MeshHandle meshHandle{static_cast<uint32_t>(meshKey & 0xFFFFFFFFu), static_cast<uint32_t>(meshKey >> 32u)};
			const MeshRecord* meshRecord = meshPool.tryGet(meshHandle);
			if (!meshRecord) continue;

			// Only register opaque static meshes (skip transparent, alpha-tested)
			if (meshRecord->alphaMode != shaderio::LAlphaOpaque) continue;

			GlobalSurfaceAtlasObject obj{};
			obj.key = makeSurfaceAtlasObjectKey(objectHandle.index, static_cast<uint32_t>(meshKey & 0xFFFFFFFFu));
			obj.meshIndex = static_cast<uint32_t>(meshKey & 0xFFFFFFFFu);
			obj.materialIndex = meshRecord->materialIndex >= 0
				? static_cast<uint32_t>(meshRecord->materialIndex) : 0u;
			obj.boundsMin = meshRecord->worldBoundsCenter - glm::vec3(meshRecord->worldBoundsRadius);
			obj.boundsMax = meshRecord->worldBoundsCenter + glm::vec3(meshRecord->worldBoundsRadius);
			obj.boundsCenter = meshRecord->worldBoundsCenter;
			obj.boundsRadius = meshRecord->worldBoundsRadius;
			obj.transform = meshRecord->transform;
			obj.visible = true;
			obj.participates = true;
			obj.dirty = true;
			obj.lastSeenFrame = dataManager.getFrameIndex();

			dataManager.registerObject(obj);
		}
	}
	else
	{
		// Subsequent frames: mark all objects as seen
		dataManager.advanceFrame();
		dataManager.markAllSeen();
	}

	// Pack to buffer and upload to GPU
	if (dataManager.packToBuffer())
	{
		const auto& objectFloats = dataManager.getObjectBuffer();
		const auto& objectList = dataManager.getObjectList();
		if (!objectFloats.empty())
		{
			// Upload objects buffer
			rhi::BufferHandle objectsBuf = m_radianceCacheModule.surfaceAtlasPass.getObjectsBuffer();
			// Upload objects list
			rhi::BufferHandle objectsListBuf = m_radianceCacheModule.surfaceAtlasPass.getObjectsListBuffer();
			// For now, use immediate upload via render device
			// In production, this would be a batched upload
		}

		// Zero out chunks buffer before culling pass
		rhi::BufferHandle chunksBuf = m_radianceCacheModule.surfaceAtlasPass.getChunksBuffer();
	}

	LOGI("Surface Atlas: %u objects, %u tiles",
	     dataManager.getObjectCount(), dataManager.getTileCount());
}

void GPUDrivenRenderer::shutdownFlaxDDGIResources()
	{
		waitForIdle();
		if (m_debugDrawModule.ddgiDebugPass != nullptr)
		{
			m_debugDrawModule.ddgiDebugPass->shutdownResources();
			m_debugDrawModule.ddgiDebugPass->setDataView({});
		}
		if (m_radianceCacheModule.flaxDDGIPass != nullptr)
		{
			m_radianceCacheModule.flaxDDGIPass->shutdownResources();
		}
		m_radianceCacheModule.flaxDDGIResources.deinit();
		m_radianceCacheModule.surfaceAtlasPass.deinit();
		m_radianceCacheModule.surfaceAtlasRasterPass.deinit();
		m_radianceCacheModule.flaxDDGICascades.clear();
		m_radianceCacheModule.flaxCascadeFrameCounters.clear();
		m_radianceCacheModule.flaxCascadesNeedUpdate = true;
	}

	void GPUDrivenRenderer::initDDGIResources()
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.InitDDGI");
		initFlaxDDGIResources();
	}

	void GPUDrivenRenderer::shutdownDDGIResources()
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.ShutdownDDGI");
		shutdownFlaxDDGIResources();
		m_radianceCacheModule.ddgiConfig.gridDims = glm::uvec3(0u);
	}

	void GPUDrivenRenderer::setDDGIEnabled(bool enabled)
	{
		if (m_radianceCacheModule.ddgiConfig.enabled == enabled)
		{
			return;
		}

		m_radianceCacheModule.ddgiConfig.enabled = enabled;
		if (enabled)
		{
			initFlaxDDGIResources();
		}
		else
		{
			waitForIdle();
			shutdownDDGIResources();
		}
	}

	void GPUDrivenRenderer::setEditableDDGIConfig(const DDGIConfig& config)
	{
		const DDGIConfig previousConfig = m_radianceCacheModule.ddgiConfig;
		const bool wasEnabled = previousConfig.enabled;
		const bool willBeEnabled = config.enabled;
		const bool requiresResourceReset =
			previousConfig.probeSpacing != config.probeSpacing ||
			previousConfig.maxDistance != config.maxDistance ||
			previousConfig.ddgiGamma != config.ddgiGamma ||
			previousConfig.irradianceTexelSize != config.irradianceTexelSize ||
			previousConfig.depthTexelSize != config.depthTexelSize ||
			previousConfig.raysPerProbe != config.raysPerProbe ||
			previousConfig.maxCascades != config.maxCascades ||
			previousConfig.giDistance != config.giDistance ||
			previousConfig.enableGlobalSurfaceAtlas != config.enableGlobalSurfaceAtlas ||
			previousConfig.surfaceAtlasResolution != config.surfaceAtlasResolution ||
			previousConfig.surfaceAtlasTileResolution != config.surfaceAtlasTileResolution ||
			previousConfig.surfaceAtlasCoverageDistance != config.surfaceAtlasCoverageDistance;
		const bool wasRayTracing =
			previousConfig.rtgiEnabled || previousConfig.hybridRTDirectLightingEnabled
			|| previousConfig.rtaoEnabled || previousConfig.flaxGIHardwareRayTracing;
		const bool willRayTracing =
			config.rtgiEnabled || config.hybridRTDirectLightingEnabled
			|| config.rtaoEnabled || config.flaxGIHardwareRayTracing;

		m_radianceCacheModule.ddgiConfig = config;

		// A ray tracing feature just turned on in a live session. The scene acceleration
		// structure is only built when RT is requested (rebuildRayTracingScene gating), so
		// build it here on the off -> on transition instead of paying that cost up front.
		if (m_useHybridGraph && !wasRayTracing && willRayTracing && m_renderer.hasRHIDevice()
			&& getRHIDevice().getBackendInfo().type == rhi::BackendType::metal
			&& !m_rtSceneModule.asManager.isValid())
		{
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
			if (m_sceneTransactionRendererStateLease != nullptr)
			{
				rebuildRayTracingScene(m_sceneTransactionRendererStateLease->upload, true, "TLAS");
			}
			else
#endif
			if (!m_sceneDrawRecords.empty())
			{
				rebuildRayTracingScene(
					m_activeUploadResult != nullptr ? *m_activeUploadResult : m_activeUploadResultStorage,
					false, "acceleration structure");
			}
		}

		if (wasEnabled && !willBeEnabled)
		{
			waitForIdle();
			shutdownDDGIResources();
			return;
		}
		if (!wasEnabled && willBeEnabled)
		{
			initFlaxDDGIResources();
		}
		else if (wasEnabled && willBeEnabled && requiresResourceReset)
		{
			waitForIdle();
			shutdownDDGIResources();
			initFlaxDDGIResources();
		}
	}

	void GPUDrivenRenderer::resetDDGIHistory()
	{
		if (!isDDGIProbeDataPathEnabled())
		{
			m_reconstructionModule.history.frame.temporalFrameCounter = 0;
			m_reconstructionModule.history.resetDenoise();
			return;
		}

		waitForIdle();
		shutdownDDGIResources();
		m_reconstructionModule.history.frame.temporalFrameCounter = 0;
		m_reconstructionModule.history.resetDenoise();
		initFlaxDDGIResources();
		if (m_radianceCacheModule.ddgiMeshSDFLoaded && m_radianceCacheModule.globalSDFPass != nullptr)
		{
			m_radianceCacheModule.globalSDFPass->setMeshSDFList(&m_radianceCacheModule.ddgiMeshSDFEntry, 1u);
		}
	}

	FlaxGIDebugStatus GPUDrivenRenderer::getFlaxGIDebugStatus() const
	{
		FlaxGIDebugStatus status{};
		const DDGIConfig& config = getDDGIConfig();
		status.ddgiEnabled = config.enabled;
		status.flaxRequested = config.enabled;
		status.meshSDFLoaded = m_radianceCacheModule.ddgiMeshSDFLoaded;
		status.temporalFrameCounter = m_reconstructionModule.history.frame.temporalFrameCounter;

		status.globalSDFPassReady = m_radianceCacheModule.globalSDFPass != nullptr;
		if (m_radianceCacheModule.globalSDFPass != nullptr)
		{
			const GlobalSDFVolume& volume = m_radianceCacheModule.globalSDFPass->getVolume();
			status.globalSDFVolumeReady = !volume.sdfTexture.isNull() && !volume.albedoTexture.isNull()
				&& volume.resolution > 0u;
			status.globalSDFMeshCount = m_radianceCacheModule.globalSDFPass->getMeshSDFCount();
			status.globalSDFBoundsMin = volume.worldBoundsMin;
			status.globalSDFBoundsMax = volume.worldBoundsMax;
			status.globalSDFResolution = volume.resolution;
		}

		status.flaxResourcesReady = m_radianceCacheModule.flaxDDGIResources.isInitialized();
		status.flaxCascadeCount = m_radianceCacheModule.flaxDDGIResources.getCascadeCount();
		const FlaxGIOutputSelection output = getFlaxDDGIPublishedOutputSelection();
		status.flaxOutputReady = status.flaxRequested && output.valid;
		status.flaxOutputParity = output.parity;
			const auto& ppc = m_radianceCacheModule.flaxDDGIResources.getProbesPerCascade();
			status.flaxProbesPerCascade = ppc.empty() ? glm::uvec3(0u) : ppc[0];

		status.surfaceAtlasRequested = config.enabled && config.enableGlobalSurfaceAtlas;
		status.surfaceAtlasReady = m_radianceCacheModule.surfaceAtlasPass.isInitialized();
		status.surfaceAtlasRasterReady = m_radianceCacheModule.surfaceAtlasRasterPass.isInitialized();
		if (m_radianceCacheModule.surfaceAtlasPass.isInitialized())
		{
			const GlobalSurfaceAtlasDataManager& dataManager = m_radianceCacheModule.surfaceAtlasPass.getDataManager();
			status.surfaceAtlasObjects = dataManager.getObjectCount();
			status.surfaceAtlasDirtyObjects = dataManager.getDirtyObjectCount();
			status.surfaceAtlasTiles = dataManager.getTileCount();
		}
		return status;
	}

	FlaxGIDebugSnapshot GPUDrivenRenderer::getFlaxGIDebugSnapshot() const
	{
		FlaxGIDebugSnapshot snapshot = m_radianceCacheModule.flaxDDGIPass != nullptr
			? m_radianceCacheModule.flaxDDGIPass->getDebugSnapshot() : FlaxGIDebugSnapshot{};
		const FlaxGIDebugStatus readiness = getFlaxGIDebugStatus();
		const uint64_t frame = m_reconstructionModule.history.frame.temporalFrameCounter;
		const auto setStage = [&](FlaxGIDebugStage stage, FlaxGIDebugStageState state,
		                          std::string_view reason = {})
		{
			FlaxGIDebugStageStatus& status = snapshot.stages[static_cast<size_t>(stage)];
			status.state = state;
			status.lastExecutedFrame = frame;
			status.reason = reason;
		};

		setStage(FlaxGIDebugStage::meshSDFInput,
		         readiness.meshSDFLoaded ? FlaxGIDebugStageState::valid
		                                 : FlaxGIDebugStageState::blocked,
		         readiness.meshSDFLoaded ? std::string_view{}
		                                 : std::string_view{"Load a mesh SDF before running FlaxGI"});
		setStage(FlaxGIDebugStage::globalSDF,
		         readiness.globalSDFVolumeReady ? FlaxGIDebugStageState::valid
		                                         : FlaxGIDebugStageState::blocked,
		         readiness.globalSDFVolumeReady ? std::string_view{}
		                                         : std::string_view{"Global SDF volume is unavailable"});
		setStage(FlaxGIDebugStage::surfaceAtlas, FlaxGIDebugStageState::notImplemented,
		         "Raster pass is a skeleton and trace sampling is disabled");
		setStage(FlaxGIDebugStage::cascadeLayout,
		         readiness.flaxResourcesReady ? FlaxGIDebugStageState::valid
		                                      : FlaxGIDebugStageState::blocked,
		         readiness.flaxResourcesReady ? std::string_view{}
		                                      : std::string_view{"Flax-owned probe resources are unavailable"});
		snapshot.cascadeCount = readiness.flaxCascadeCount;
		snapshot.implementedCascadeCount = readiness.flaxResourcesReady
			? readiness.flaxCascadeCount : 0u;
		snapshot.totalProbes = readiness.flaxResourcesReady
			? readiness.flaxProbesPerCascade.x * readiness.flaxProbesPerCascade.y
			  * readiness.flaxProbesPerCascade.z
			: 0u;
		snapshot.raysPerProbe = getDDGIConfig().raysPerProbe;
		snapshot.surfaceAtlasSampledByTrace = false;

		const bool outputReady = readiness.flaxResourcesReady && readiness.flaxRequested
			&& readiness.flaxOutputReady;
		setStage(FlaxGIDebugStage::lightingSample,
		         outputReady ? FlaxGIDebugStageState::executed : FlaxGIDebugStageState::blocked,
		         outputReady ? std::string_view{}
		                     : std::string_view{"FlaxGI is not enabled or its atlases are unavailable"});
		setStage(FlaxGIDebugStage::finalComposite,
		         outputReady ? FlaxGIDebugStageState::executed : FlaxGIDebugStageState::blocked,
		         outputReady ? std::string_view{}
		                     : std::string_view{"Lighting sample has no valid Flax input"});
		return snapshot;
	}

	FlaxGIDebugViewSet GPUDrivenRenderer::getFlaxGIDebugViewSet() const
	{
		return m_radianceCacheModule.flaxDDGIPass != nullptr ? m_radianceCacheModule.flaxDDGIPass->getDebugViewSet()
		                                     : FlaxGIDebugViewSet{};
	}

	FlaxGIOutputSelection GPUDrivenRenderer::getFlaxDDGIPublishedOutputSelection() const
	{
		return m_radianceCacheModule.flaxDDGIPass != nullptr
			? m_radianceCacheModule.flaxDDGIPass->getPublishedOutputSelection() : FlaxGIOutputSelection{};
	}

	void GPUDrivenRenderer::clearDDGIMeshSDF()
	{
		if (m_radianceCacheModule.globalSDFPass != nullptr)
		{
			m_radianceCacheModule.globalSDFPass->setMeshSDFList(nullptr, 0u);
		}
		if (!m_radianceCacheModule.ddgiMeshSDFEntry.sdfTexture.isNull())
		{
			waitForIdle();
			getRHIDevice().destroyTexture(m_radianceCacheModule.ddgiMeshSDFEntry.sdfTexture);
		}
		if (!m_radianceCacheModule.ddgiMeshSDFEntry.albedoTexture.isNull())
		{
			waitForIdle();
			getRHIDevice().destroyTexture(m_radianceCacheModule.ddgiMeshSDFEntry.albedoTexture);
		}
		m_radianceCacheModule.ddgiMeshSDFEntry = {};
		m_radianceCacheModule.ddgiMeshSDFLoaded = false;
		m_radianceCacheModule.ddgiMeshSDFPath.clear();
	}

	bool GPUDrivenRenderer::loadDDGIMeshSDF(const std::filesystem::path& path, std::string& outError)
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.LoadMeshSDF");
		outError.clear();
		if (m_radianceCacheModule.globalSDFPass == nullptr)
		{
			outError = "GlobalSDFPass is not initialized";
			return false;
		}

		SDFLoadResult loadResult{};
		std::vector<rhi::BufferHandle> stagingBuffers;
		executeUploadCommand([&](rhi::CommandBuffer& cmd)
		{
			loadResult = SDFLoader::load(path, getRHIDevice(), cmd, stagingBuffers);
		});
		waitForIdle();
		for (rhi::BufferHandle staging : stagingBuffers)
		{
			if (!staging.isNull())
			{
				getRHIDevice().destroyBuffer(staging);
			}
		}
		if (!loadResult.asset.isValid)
		{
			outError = loadResult.errorMessage.empty()
				           ? ("Failed to load DDGI mesh SDF: " + path.string())
				           : loadResult.errorMessage;
			return false;
		}

		clearDDGIMeshSDF();
		m_radianceCacheModule.ddgiMeshSDFEntry = GlobalSDFMeshEntry{
			.boundsMin = loadResult.asset.worldBoundsMin,
			.boundsMax = loadResult.asset.worldBoundsMax,
			.resolution = loadResult.asset.resolution,
			.sdfTexture = loadResult.asset.normalizedSDFHandle,
			.albedoTexture = loadResult.asset.albedoHandle,
		};
		m_radianceCacheModule.ddgiMeshSDFLoaded = true;
		m_radianceCacheModule.ddgiMeshSDFPath = path.string();
		m_radianceCacheModule.ddgiConfig.enabled = true;
		resetDDGIHistory();
		if (m_radianceCacheModule.globalSDFPass->getMeshSDFCount() > 0u)
		{
			const GlobalSDFVolume& globalVolume = m_radianceCacheModule.globalSDFPass->getVolume();
			const MeshSDFPhysicalResolutionQuality quality = evaluateMeshSDFPhysicalResolution(
				loadResult.asset.worldBoundsMin,
				loadResult.asset.worldBoundsMax,
				loadResult.asset.resolution,
				globalVolume.worldBoundsMin,
				globalVolume.worldBoundsMax,
				globalVolume.resolution);
			if (quality.valid && quality.warningLevel != MeshSDFQualityWarningLevel::none)
			{
				const char* severity = quality.warningLevel == MeshSDFQualityWarningLevel::severe
					? "SEVERE "
					: "";
				LOGW("%sMesh SDF physical resolution warning for %s: thin surfaces and material colors may alias. "
				     "sourceResolution=%ux%ux%u sourceSpacing=(%.3f %.3f %.3f) "
				     "globalVoxel=%.3f ratio=(%.2f %.2f %.2f)",
				     severity,
				     m_radianceCacheModule.ddgiMeshSDFPath.c_str(),
				     loadResult.asset.resolution.x,
				     loadResult.asset.resolution.y,
				     loadResult.asset.resolution.z,
				     quality.sourceSpacing.x,
				     quality.sourceSpacing.y,
				     quality.sourceSpacing.z,
				     quality.globalVoxelSize,
				     quality.ratio.x,
				     quality.ratio.y,
				     quality.ratio.z);
			}
		}
		LOGI("Loaded DDGI mesh SDF: %s (%ux%ux%u, v%u, albedo=%s)",
		     m_radianceCacheModule.ddgiMeshSDFPath.c_str(),
		     loadResult.asset.resolution.x,
		     loadResult.asset.resolution.y,
		     loadResult.asset.resolution.z,
		     loadResult.asset.fileVersion,
		     loadResult.asset.hasAlbedoPayload ? "yes" : "white fallback");
		if (!loadResult.asset.hasAlbedoPayload)
		{
			LOGW("DDGI mesh SDF has no albedo payload; probe bounce color will use white fallback. "
			     "Rebake the asset with the current sdf_baker to get material-colored indirect probes.");
		}
		return true;
	}

	void GPUDrivenRenderer::resize(rhi::Extent2D size)
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.Resize");
	#if !defined(__ANDROID__)
		// A resize invalidates every borrowed overlay attachment. Resolve any
		// prepared ticket before RenderDevice rebuilds those images; if the queue
		// state is ambiguous, keep the old surface and retry on a later frame
		// instead of destroying resources behind a live ticket.
		if (m_editorOverlayPreparedFrame.has_value())
		{
			reconcileEditorOverlayFrameAfterRenderAttempt();
			if (m_editorOverlayPreparedFrame.has_value() &&
				!tryResolveEditorOverlayPreparedFrame(true))
			{
				LOGW("Editor overlay resize deferred while a frame ticket is unresolved");
				return;
			}
		}
	#endif
		const rhi::Extent2D previousSceneExtent = getSceneExtent();
		m_renderer.resize(size);
		const bool sceneResourcesRecreated =
			m_reconstructionModule.history.sceneColorHistoryStates[0].texture != getSceneColorHistoryImage(0)
			|| getSceneExtent().width != previousSceneExtent.width
			|| getSceneExtent().height != previousSceneExtent.height;
		if (sceneResourcesRecreated)
		{
			resetTemporalAndPersistentTextureStates();
		}
			m_surfaceModule.hiZDepthPyramid.resize(getSceneExtent());
			resizePhase7Resources();
			if (m_ptDebugQuadConfig.enabled)
			{
				(void)ensurePTDebugQuadTarget(getDisplayExtent());
			}
			m_passExecutor.clearResourceBindings();
#if !defined(__ANDROID__)
			if (m_editorOverlayPass != nullptr)
			{
				(void)m_passExecutor.setPassEnabled(*m_editorOverlayPass, false);
			}
#endif
			bindStaticPassResources();
		m_passExecutor.bindTexture({
			.handle = kPassDepthPyramidHandle,
			.rhiTexture = m_surfaceModule.hiZDepthPyramid.getImageHandle(),
			.aspect = rhi::TextureAspect::color,
			.initialState = rhi::ResourceState::Undefined,
			.isSwapchain = false,
		});
		bindPhase7PassResources();
		syncScreenSpacePassBindings(getCurrentFrameIndexHint());
		syncShadowAtlasPassBindings(getCurrentFrameIndexHint());
		syncPostProcessPassBindings(getCurrentFrameIndexHint());
		// Size-dependent temporal images were recreated; their contents and the
		// previous Hi-Z camera relation are no longer valid across the resize.
		if (sceneResourcesRecreated)
		{
			m_reconstructionModule.history.frame.hiZCameraHistoryValid = false;
			if (std::getenv("MGIP_RTGI_HISTORY_TRACE") != nullptr)
			{
				std::fprintf(stderr, "[HistoryReset] reason=extent temporal=%llu old=%ux%u new=%ux%u taa_valid=%u surface_valid=%u\n",
					static_cast<unsigned long long>(m_reconstructionModule.history.frame.temporalFrameCounter), previousSceneExtent.width,
					previousSceneExtent.height, getSceneExtent().width, getSceneExtent().height,
					m_reconstructionModule.history.frame.taaHistoryValid ? 1u : 0u, m_reconstructionModule.history.surface.isValid() ? 1u : 0u);
			}
		}
	}

	void GPUDrivenRenderer::waitForIdle()
	{
		m_renderer.waitForIdle();
		uploadPendingMeshletsAfterIdle();
	}

	void GPUDrivenRenderer::updateRTSchedule()
	{
		if (!m_useHybridGraph) { m_hybridRTModule.rtSchedule = {}; return; }
		const DDGIConfig& config = getDDGIConfig();

		HybridRTSettings settings{};
		settings.mode = (config.rtgiEnabled || config.hybridRTDirectLightingEnabled)
			? RTMode::HybridRT
			: RTMode::Off;
		settings.bounceCount = config.rtgiBounceCount;
		settings.indirectStrength = config.rtgiIntensity;
		settings.propagationCellSize = config.radianceCacheEnabled ? config.radianceCacheCellSize : 0.0f;
		settings.resolutionScale = config.rtgiResolutionScale;
		settings.reflectionRoughnessCutoff = config.rtgiReflectionRoughnessCutoff;
		settings.diagnostics = true;

		RTFurnaceMode furnace = RTFurnaceMode::Off;
		if (isRTGIFurnaceEnabled())
		{
			furnace = isRTGIFurnaceNormalMode() ? RTFurnaceMode::Normal
				: (getRTGIFurnaceAlbedoOverride() >= 2u ? RTFurnaceMode::HitTinted
					: (isRTGIFurnaceHitMode() ? (isRTGIFurnaceGrayAlbedo() ? RTFurnaceMode::HitAlbedo
						: RTFurnaceMode::HitWhite)
						: RTFurnaceMode::Miss));
		}

		m_hybridRTModule.rtSchedule = rtBuildSchedule(settings, furnace, m_rtSceneModule.asManager.isValid());

		// Feature 002: the IntroSample schedule is the authority for which substitutes a step
		// replaces, but the passes consult this feature-001 schedule. Fold the intro suppression in
		// here instead of teaching every pass a second schedule (Reference mode is the case that
		// mattered: it replaces shadows but never builds a HybridRT feature schedule).
		{
			const uint32_t intro = m_hybridRTModule.introSchedule.suppressedSubstitutes;
			uint32_t suppressed = m_hybridRTModule.rtSchedule.suppressedSubstitutes;
			if ((intro & static_cast<uint32_t>(IntroSubstitute::CSMShadow)) != 0u
			    || (intro & static_cast<uint32_t>(IntroSubstitute::ShadowAtlas)) != 0u)
			{
				suppressed |= static_cast<uint32_t>(RTSubstitute::ShadowMap);
			}
			if ((intro & static_cast<uint32_t>(IntroSubstitute::SSR)) != 0u)
			{
				suppressed |= static_cast<uint32_t>(RTSubstitute::ScreenSpaceReflection);
			}
			if ((intro & static_cast<uint32_t>(IntroSubstitute::GTAO)) != 0u)
			{
				suppressed |= static_cast<uint32_t>(RTSubstitute::GroundTruthAO);
			}
			// Shadow maps are only replaced when RT Direct or Reference PT owns direct lighting.
			// feature-001's rtBuildSchedule suppresses ShadowMap for any HybridRT mode, which
			// otherwise leaves Steps 2-3 (RTGI on, RT Direct off) sampling an unrendered CSM.
			if (!isHybridRTDirectLightingActive() && m_hybridRTModule.introSchedule.mode != IntroMode::Reference)
			{
				suppressed &= ~static_cast<uint32_t>(RTSubstitute::ShadowMap);
			}
			m_hybridRTModule.rtSchedule.suppressedSubstitutes = suppressed;
		}

		// Log once per shape change so a capture states which features were scheduled.
		const uint32_t state = (static_cast<uint32_t>(m_hybridRTModule.rtSchedule.entryCount) << 8)
			| (m_hybridRTModule.rtSchedule.suppressedSubstitutes & 0xFFu)
			| (static_cast<uint32_t>(m_hybridRTModule.rtSchedule.furnaceMode) << 16);
		if (state != m_hybridRTModule.rtScheduleLoggedState)
		{
			m_hybridRTModule.rtScheduleLoggedState = state;
			std::fprintf(stderr,
				"[RTSchedule] mode=%s furnace=%s features=%u suppressed=0x%02X\n",
				rtModeName(settings.mode), rtFurnaceModeName(m_hybridRTModule.rtSchedule.furnaceMode),
				m_hybridRTModule.rtSchedule.entryCount, m_hybridRTModule.rtSchedule.suppressedSubstitutes);
		}
	}

	bool GPUDrivenRenderer::isIntroReferenceAvailable() const
	{
#if defined(DEMO_HAS_INTRO_REFERENCE_KERNEL) && DEMO_HAS_INTRO_REFERENCE_KERNEL
		return m_useHybridGraph && m_renderer.hasRHIDevice() && getRHIDevice().queryCapabilities().rayQueryInCompute;
#else
		return false;
#endif
	}

	void GPUDrivenRenderer::setIntroSchedule(const IntroFrameSchedule& requested)
	{
		auto schedule = requested;
		if (m_program.type != RendererType::legacyGpuDriven)
		{
			if (const char* reason = unsupportedIntroPass(schedule, rendererSupport()))
			{
				if (schedule.mode == IntroMode::Reference) throw std::runtime_error(reason);
				LOGW("[Renderer] %s, keeping raster substitutes", reason);
				schedule = introBuildSchedule({.step = kIntroFallbackStep, .rayTracingAvailable = false});
				schedule.clampedToFallback = true;
			}
		}
		const bool modeChanged = m_hybridRTModule.introSchedule.mode != schedule.mode;
		m_hybridRTModule.introSchedule = schedule;
		if (modeChanged)
		{
			m_reconstructionModule.history.frame.reference.restartedThisFrame = true;
		}
		// Turning Reference PT on in a live DDGI session needs the scene acceleration structure
		// just like enabling RTGI does in setDDGIConfig().
		if (schedule.mode == IntroMode::Reference && m_renderer.hasRHIDevice()
		    && getRHIDevice().getBackendInfo().type == rhi::BackendType::metal
		    && !m_rtSceneModule.asManager.isValid())
		{
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
			if (m_sceneTransactionRendererStateLease != nullptr)
			{
				rebuildRayTracingScene(m_sceneTransactionRendererStateLease->upload, true, "TLAS");
			}
			else
#endif
			if (!m_sceneDrawRecords.empty())
			{
				rebuildRayTracingScene(
					m_activeUploadResult != nullptr ? *m_activeUploadResult : m_activeUploadResultStorage,
					false, "acceleration structure");
			}
		}
		(void)ensureSHaRCResources();
	}

	bool GPUDrivenRenderer::ensureSHaRCResources()
	{
		if (!m_useHybridGraph || !m_renderer.hasRHIDevice())
		{
			return false;
		}
		// The telemetry block exists even when the cache is off: the diffuse/specular trace
		// counters are useful for every step, not only Step 5+.
		if (!m_hybridRTModule.hybridTelemetry.isReady())
		{
			(void)m_hybridRTModule.hybridTelemetry.init(m_renderer);
		}
		if (!isSHaRCActive())
		{
			return false;
		}
		if (m_radianceCacheModule.sharcRenderer.isReady())
		{
			return true;
		}
		// Creating GPU objects while a command buffer is recording is a lifecycle violation, so the
		// cache is created here (settings changes / frame start) and only awaited inside the pass.
		return m_radianceCacheModule.sharcRenderer.init(m_renderer, m_hybridRTModule.hybridTelemetry.getCounterBuffer());
	}

	void GPUDrivenRenderer::setIntroReferenceTargetSamples(uint32_t samples)
	{
		m_reconstructionModule.history.frame.reference.targetSamples = samples;
	}

	void GPUDrivenRenderer::setIntroReferenceMaxBounces(uint32_t bounces)
	{
		const uint32_t clamped = std::clamp(bounces, 1u, 16u);
		if (m_reconstructionModule.history.frame.reference.maxBounces != clamped || m_reconstructionModule.history.frame.reference.maxDiffuseBounces != clamped)
		{
			m_reconstructionModule.history.frame.reference.maxBounces = clamped;
			m_reconstructionModule.history.frame.reference.maxDiffuseBounces = clamped;
			m_reconstructionModule.history.frame.reference.restartedThisFrame = true;
		}
	}

	void GPUDrivenRenderer::shutdownIntroReferenceResources()
	{
		if (!m_renderer.hasRHIDevice()) return;
		auto& device = getRHIDevice();
		if (!m_introReferencePipeline.isNull()) device.destroyPipeline(m_introReferencePipeline);
		m_introReferencePipeline = {};
		for (auto* tables : {m_introRefSrvTables, m_introRefUavTables, m_introRefSamplerTables})
		{
			for (size_t i = 0; i < std::size(m_introRefSrvTables); ++i)
			{
				if (!tables[i].isNull()) device.destroyArgumentTable(tables[i]);
				tables[i] = {};
			}
		}
		for (auto* layout : {&m_introRefSrvLayout, &m_introRefUavLayout, &m_introRefSamplerLayout})
		{
			if (!layout->isNull()) device.destroyArgumentLayout(*layout);
			*layout = {};
		}
		m_introReferenceTarget.release(device);
		m_reconstructionModule.history.frame.initializedReferenceImage = {};
		m_introReferenceReady = false;
		m_reconstructionModule.history.frame.reference.accumulatedSamples = 0;
		m_reconstructionModule.history.frame.reference.restartedThisFrame = true;
	}

	bool GPUDrivenRenderer::initIntroReferenceResources()
	{
#if !defined(DEMO_HAS_INTRO_REFERENCE_KERNEL) || !DEMO_HAS_INTRO_REFERENCE_KERNEL
		return false;
#else
		rhi::Device& device = getRHIDevice();

		// Binding order is fixed by the shader (see shaders/intro/intro_reference_pt.slang): the MSC
		// root-signature ABI uses one table per resource kind, each enumerated 0..N-1 in its own space.
		const std::array<rhi::ArgumentBinding, 11> srvBindings{{
			{0,  rhi::ArgumentType::accelerationStructure, rhi::ShaderStage::compute, 1},
			{1,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
			{2,  rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute, 1},
			{3,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
			{4,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
			{5,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
			{6,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
			// T008/FR-003: the reference tracer samples the same local analytic light list as the
			// real-time kernels, otherwise a multi-light scene cannot be compared like for like.
			{7,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
			{8,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
			// P0-2: emissive instances for area-light next-event estimation.
			{9,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
			{16, rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute,
			 GPUGeometryMaterialDB::kMaxBindlessMaterialTextures, true},
		}};
		const std::array<rhi::ArgumentBinding, 1> uavBindings{{
			{0, rhi::ArgumentType::storageTexture, rhi::ShaderStage::compute, 1},
		}};
		const std::array<rhi::ArgumentBinding, 1> smpBindings{{
			{0, rhi::ArgumentType::sampler, rhi::ShaderStage::compute, 1},
		}};

		m_introRefSrvLayout = device.createArgumentLayout({.bindings = srvBindings, .debugName = "IntroRef.SRV"});
		m_introRefUavLayout = device.createArgumentLayout({.bindings = uavBindings, .debugName = "IntroRef.UAV"});
		m_introRefSamplerLayout =
			device.createArgumentLayout({.bindings = smpBindings, .debugName = "IntroRef.SMP"});
		if (m_introRefSrvLayout.isNull() || m_introRefUavLayout.isNull()
		    || m_introRefSamplerLayout.isNull())
		{
			return false;
		}

		for (uint32_t f = 0; f < 3u; ++f)
		{
			m_introRefSrvTables[f] = createOwnedTable(getRHIDevice(), m_introRefSrvLayout, "intro-ref-srv");
			m_introRefUavTables[f] = createOwnedTable(getRHIDevice(), m_introRefUavLayout, "intro-ref-uav");
			m_introRefSamplerTables[f] =
				createOwnedTable(getRHIDevice(), m_introRefSamplerLayout, "intro-ref-smp");
			if (m_introRefSrvTables[f].isNull() || m_introRefUavTables[f].isNull()
			    || m_introRefSamplerTables[f].isNull())
			{
				return false;
			}
		}

		const std::array<rhi::ArgumentLayoutHandle, 3> layouts{{
			m_introRefSrvLayout, m_introRefUavLayout, m_introRefSamplerLayout,
		}};
		const rhi::PipelineBindingSchemaStorage schema{
			layouts, std::span<const rhi::RootBindingDesc>{}};

		const rhi::ShaderLibraryHandle library = device.createShaderLibrary(rhi::ShaderLibraryDesc{
			.format = rhi::ShaderIRFormat::metalLibrary,
			.data = std::as_bytes(std::span{intro_reference_pt_metallib,
			                                std::size(intro_reference_pt_metallib)}),
			.debugName = "IntroRef.PathTrace",
		});
		if (library.isNull())
		{
			return false;
		}

		m_introReferencePipeline = device.createComputePipeline(rhi::ComputePipelineDesc{
			.shaderStage = {.stage = rhi::ShaderStage::compute, .library = library,
			                .entryPoint = "CS_ReferencePathTrace"},
			.bindingSchema = schema.view(),
			.threadgroupSize = {8, 8, 1},
			.specializationVariant = 0x7021u,
			.bindingABI = rhi::ComputeBindingABI::mscRootSignature,
		});
		if (m_introReferencePipeline.isNull())
		{
			return false;
		}
		LOGI("[IntroRef] reference path trace ready (8x8 threadgroups)");
		return true;
#endif
	}

	bool GPUDrivenRenderer::recordIntroReference(const PassContext& context)
	{
		if (context.commandBuffer == nullptr || context.params == nullptr
		    || context.params->cameraUniforms == nullptr)
		{
			return false;
		}
		// Reference mode bypasses the step table entirely; a realtime step never runs this pass.
		if (m_hybridRTModule.introSchedule.mode != IntroMode::Reference)
		{
			return false;
		}
		if (!m_rtSceneModule.asManager.isValid())
		{
			return false;
		}
		if (!m_introReferenceReady)
		{
			if (!initIntroReferenceResources())
			{
				shutdownIntroReferenceResources();
				return false;
			}
			m_introReferenceReady = true;
		}

		rhi::Device& device = getRHIDevice();
		const rhi::Extent2D extent = getSceneExtent();
		static bool loggedGuard = false;
		if (!m_introReferenceTarget.ensure(device, extent))
		{
			if (!loggedGuard) { loggedGuard = true; LOGI("[IntroRef] guard: target ensure failed (%ux%u)", extent.width, extent.height); }
			return false;
		}

		const shaderio::CameraUniforms& camera = *context.params->cameraUniforms;
		const DirectionalLightSettings& sun = context.params->lightSettings;
		const glm::vec3 forward{-camera.view[0][2], -camera.view[1][2], -camera.view[2][2]};
		const glm::vec3 right{camera.view[0][0], camera.view[1][0], camera.view[2][0]};

		// A reference render must restart whenever anything that changes converged radiance changes.
		// Hashing it here keeps the accumulator honest without threading a revision through the camera.
		uint64_t revision = 1469598103934665603ull;
		const auto mix = [&revision](float v)
		{
			revision = (revision ^ static_cast<uint64_t>(std::bit_cast<uint32_t>(v))) * 1099511628211ull;
		};
		mix(camera.cameraPosition.x);
		mix(camera.cameraPosition.y);
		mix(camera.cameraPosition.z);
		mix(forward.x); mix(forward.y); mix(forward.z);
		mix(right.x); mix(right.y); mix(right.z);
		mix(static_cast<float>(extent.width));
		mix(static_cast<float>(extent.height));
		mix(sun.direction.x); mix(sun.direction.y); mix(sun.direction.z);
		mix(sun.color.r); mix(sun.color.g); mix(sun.color.b);
		mix(static_cast<float>(m_hybridRTModule.introSchedule.activeStep));
		// Local analytic lights change converged radiance, so a light being added, moved, retinted or
		// dimmed must restart the accumulator. Without this the reference blended samples from two
		// different lighting states (feature 002 review, "PT reset condition" gap).
		mix(static_cast<float>(getActivePointLightCount()));
		mix(static_cast<float>(getActiveSpotLightCount()));
		// Counts and source SceneLight fields miss same-count movement of scripted lights and
		// transformed world-space light nodes. Key the actual uploaded light contents as well.
		revision = (revision ^ getLightContentKey()) * 1099511628211ull;
		for (const SceneLight& light : context.params->sceneLights)
		{
			if (!light.enabled)
			{
				continue;
			}
			mix(static_cast<float>(light.type));
			mix(light.color.r); mix(light.color.g); mix(light.color.b);
			mix(light.intensity);
			mix(light.range);
			mix(light.innerConeAngle);
			mix(light.outerConeAngle);
			mix(static_cast<float>(light.nodeIndex));
		}
		// Geometry / material publication generation: a re-published scene invalidates every sample.
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		const uint64_t publicationGeneration = m_sceneTransactionAppliedRegistryGeneration;
#else
		constexpr uint64_t publicationGeneration = 0;
#endif
		mix(static_cast<float>(publicationGeneration & 0xFFFFFFu));
		if (std::getenv("MGIP_REF_REVISION_TRACE") != nullptr)
		{
			static uint64_t logged = 0;
			if (logged != revision)
			{
				logged = revision;
				LOGI("[RefRevision] hash=%llu lights=%zu point=%u spot=%u generation=%llu",
				     static_cast<unsigned long long>(revision), context.params->sceneLights.size(),
				     getActivePointLightCount(), getActiveSpotLightCount(),
				     static_cast<unsigned long long>(publicationGeneration));
			}
		}

		const rhi::TextureSubresourceRange colorRange{
			.aspect = rhi::TextureAspect::color,
			.baseMipLevel = 0,
			.levelCount = 1,
			.baseArrayLayer = 0,
			.layerCount = 1,
		};
		if (m_reconstructionModule.history.frame.initializedReferenceImage != m_introReferenceTarget.image())
		{
			const rhi::TextureBarrier initAccum{
				.texture = m_introReferenceTarget.image(),
				.before = rhi::ResourceState::Undefined,
				.after = rhi::ResourceState::General,
				.range = colorRange,
			};
			context.commandBuffer->resourceBarrier(std::span{&initAccum, 1}, {});
			m_reconstructionModule.history.frame.initializedReferenceImage = m_introReferenceTarget.image();
			m_reconstructionModule.history.frame.reference.restartedThisFrame = true;
		}

		const bool furnaceActive = isRTGIFurnaceEnabled() && !isRTGIFurnaceNormalMode();
		// Block size for this dispatch: the furnace identity is per sample (E == PI exactly), so it must
		// not be averaged over a block of noisy samples. Set on the master state so the sample counter and
		// the kernel agree on how much was dispatched.
		m_reconstructionModule.history.frame.reference.samplesPerDispatch =
			furnaceActive ? 1u : kReferenceSamplesPerDispatch;
		const uint32_t samplesBefore = m_reconstructionModule.history.frame.reference.accumulatedSamples;
		const bool restartRequested = m_reconstructionModule.history.frame.reference.restartedThisFrame ||
		                              m_reconstructionModule.history.frame.reference.lastRevisionHash != revision;
		const bool shouldTrace = introAdvanceReference(m_reconstructionModule.history.frame.reference, revision, furnaceActive);
		if (shouldTrace)
		{
			IntroReferenceInputs in{};
			in.cameraPosition[0] = camera.cameraPosition.x;
			in.cameraPosition[1] = camera.cameraPosition.y;
			in.cameraPosition[2] = camera.cameraPosition.z;
			in.cameraForward[0] = forward.x;
			in.cameraForward[1] = forward.y;
			in.cameraForward[2] = forward.z;
			in.cameraRight[0] = right.x;
			in.cameraRight[1] = right.y;
			in.cameraRight[2] = right.z;
			// Vertical fov is recovered from the projection matrix rather than plumbed separately.
			in.verticalFovRadians = 2.0f * std::atan(1.0f / std::max(1e-6f, std::abs(camera.projection[1][1])));
			in.aspect = extent.height != 0u
				? static_cast<float>(extent.width) / static_cast<float>(extent.height) : 1.0f;
			const glm::vec3 toLight = glm::normalize(-sun.direction);
			in.sunToLight[0] = toLight.x;
			in.sunToLight[1] = toLight.y;
			in.sunToLight[2] = toLight.z;
			in.sunIntensity = furnaceActive ? 0.0f : 1.0f;
			in.sunColor[0] = sun.color.r;
			in.sunColor[1] = sun.color.g;
			in.sunColor[2] = sun.color.b;
			// The reference tracer must honour the SAME environment gate as the real-time path
			// (`params.debugOptions.enableIBL`), otherwise the reference contains a sky term the
			// real-time renderer never had and the comparison is not like-for-like. That mismatch was
			// measured as -27% on a view that looks out of the building (verification.md, 2026-12-08).
			// Furnace keeps 1.0: its "miss" identity is defined against the environment being visible.
			in.environmentIntensity =
				(furnaceActive || (context.params->debugOptions.enableIBL && getIBLEnvironmentLoaded()))
					? 1.0f : 0.0f;
			in.lightCount = furnaceActive ? 0u : static_cast<uint32_t>(context.params->sceneLights.size());
			in.pointLightCount = furnaceActive ? 0u : getActivePointLightCount();
			in.spotLightCount = furnaceActive ? 0u : getActiveSpotLightCount();
			in.width = extent.width;
			in.height = extent.height;
			in.forceDiffuseOnly = getenv("MGIP_REF_FORCE_DIFFUSE") != nullptr ? 1u : 0u;
			// Same sun disc the real-time direct path uses, so the two cannot disagree on penumbra
			// width or on the specular sun response.
			in.sunAngularRadius = getDDGIConfig().rtSunAngularRadius;
			in.emissiveLightCount = m_rtSceneModule.geometryMaterialDB.getEmissiveLightCount();
			if (const char* termEnv = std::getenv("MGIP_REF_TERMS"); termEnv != nullptr)
			{
				in.disableTerms = static_cast<uint32_t>(std::max(0, std::atoi(termEnv)));
				// bit3 (8) = local-light NEE at the primary vertex only; splits the reference into the
				// same primary/secondary lanes the real-time pipeline can be ablated into.
				in.localNeePrimaryOnly = (in.disableTerms & 8u) != 0u ? 1u : 0u;
			}

			// introAdvanceReference has already incremented accumulatedSamples for this dispatch.
			// The shader expects the count of samples *already* in the accumulator (0 on the first
			// sample after a restart so introAccumulateSample overwrites with weight 1.0).
			ReferenceAccumulatorState dispatchState = m_reconstructionModule.history.frame.reference;
			const uint32_t dispatchedBlock = m_reconstructionModule.history.frame.reference.samplesPerDispatch != 0u
				? m_reconstructionModule.history.frame.reference.samplesPerDispatch : 1u;
			dispatchState.accumulatedSamples =
				m_reconstructionModule.history.frame.reference.accumulatedSamples > dispatchedBlock
					? (m_reconstructionModule.history.frame.reference.accumulatedSamples - dispatchedBlock)
					: 0u;
			dispatchState.restartedThisFrame = (dispatchState.accumulatedSamples == 0u);
			if (furnaceActive)
			{
				// Analytic 1-vertex furnace identity (SC-003): sun off, uniform white sky, exact albedo.
				dispatchState.maxBounces = 1u;
				dispatchState.maxDiffuseBounces = 1u;
				dispatchState.fireflyClampThreshold = 0.0f;
			}
			// Diagnostic (MGIP_REF_BOUNCES=n): run the reference with the same vertex budget as the
			// real-time kernels, so "the reference sees more transport" can be separated into "more
			// bounces" vs "different weighting at the same depth".
			if (const char* refBounceEnv = std::getenv("MGIP_REF_BOUNCES"); refBounceEnv != nullptr)
			{
				const uint32_t b = static_cast<uint32_t>(std::max(1, std::atoi(refBounceEnv)));
				dispatchState.maxBounces = b;
				dispatchState.maxDiffuseBounces = b;
			}
			if (!introFillReferenceConstants(in, dispatchState, m_introReferenceConstants))
			{
				LOGI("[IntroRef] invalid constants (extent/camera); pass skipped");
				return false;
			}
			m_introReferenceConstants.cameraPosition[3] = furnaceActive
				? (getRTGIFurnaceAlbedoOverride() >= 2u ? 2.0f : 1.0f)
				: 0.0f;

			const uint32_t frameSlot = context.frameIndex % static_cast<uint32_t>(std::size(m_introRefSrvTables));
			const rhi::ArgumentTableHandle srvTable = m_introRefSrvTables[frameSlot];
			const rhi::ArgumentTableHandle uavTable = m_introRefUavTables[frameSlot];
			const rhi::ArgumentTableHandle smpTable = m_introRefSamplerTables[frameSlot];
			const rhi::BufferHandle instances = getRTGIInstanceBuffer();
			const rhi::BufferHandle vertexArena = getRTGeometryVertexArena();
			const rhi::BufferHandle indexArena = getRTGeometryIndexArena();
			if (srvTable.isNull() || uavTable.isNull() || smpTable.isNull()
			    || instances.isNull() || vertexArena.isNull() || indexArena.isNull())
			{
				if (!loggedGuard) { loggedGuard = true; LOGI("[IntroRef] guard: handles srv=%d uav=%d smp=%d inst=%d vb=%d ib=%d", !srvTable.isNull(), !uavTable.isNull(), !smpTable.isNull(), !instances.isNull(), !vertexArena.isNull(), !indexArena.isNull()); }
				return false;
			}

			const rhi::BufferHandle materialBuffer = m_rtSceneModule.geometryMaterialDB.getMaterialBuffer();
			const auto bindlessTexViews = m_rtSceneModule.geometryMaterialDB.getBindlessTextureViews();
			// Diagnostic (MGIP_ALBEDO_TRACE=1): the reference's own material/texture visibility, to decide
			// whether both renderers shade secondary hits from the same albedo source.
			static const bool refAlbedoTrace = std::getenv("MGIP_ALBEDO_TRACE") != nullptr;
			if (refAlbedoTrace)
			{
				std::fprintf(stderr,
				             "[AlbedoTrace] ref frame=%llu texViews=%zu materialBufferNull=%d\n",
				             static_cast<unsigned long long>(context.frameNumber), bindlessTexViews.size(),
				             materialBuffer.isNull() ? 1 : 0);
			}
			const uint32_t texLimit = (!furnaceActive && !materialBuffer.isNull() && !bindlessTexViews.empty())
				? static_cast<uint32_t>(std::min<size_t>(
					bindlessTexViews.size(), GPUGeometryMaterialDB::kMaxBindlessMaterialTextures))
				: 0u;
			// Pack bindless texture count into the unused sunColor.w slot (keeps 128B ABI intact).
			m_introReferenceConstants.sunColor[3] = static_cast<float>(texLimit);

			const rhi::TextureViewHandle envView = furnaceActive
				? getRTGIFurnaceEnvironmentView()
				: getIBLEnvironmentView();

			std::vector<rhi::ArgumentWrite> srvWrites;
			srvWrites.reserve(9u + texLimit);
			srvWrites.push_back({.binding = 0, .type = rhi::ArgumentType::accelerationStructure,
			                     .accelerationStructure = m_rtSceneModule.asManager.getTLAS()});
			srvWrites.push_back({.binding = 1, .type = rhi::ArgumentType::storageBuffer, .buffer = instances});
			srvWrites.push_back({.binding = 2, .type = rhi::ArgumentType::sampledTexture,
			                     .textureView = envView});
			// t3/t7 are the point/spot light lists the reference tracer samples for local-light NEE
			// (T008/FR-003). Previously t3 aliased the instance buffer as a placeholder, so the
			// reference mode silently ignored every point and spot light in the scene.
			const rhi::BufferHandle refPointLights = getRTGIPointLightBuffer(context.frameIndex);
			const rhi::BufferHandle refSpotLights = getRTGISpotLightBuffer(context.frameIndex);
			if (!refPointLights.isNull())
			{
				srvWrites.push_back({.binding = 3, .type = rhi::ArgumentType::storageBuffer,
				                     .buffer = refPointLights});
			}
			if (!refSpotLights.isNull())
			{
				srvWrites.push_back({.binding = 7, .type = rhi::ArgumentType::storageBuffer,
				                     .buffer = refSpotLights});
			}
			const rhi::BufferHandle emissiveBuffer = m_rtSceneModule.geometryMaterialDB.getEmissiveLightBuffer();
			if (!emissiveBuffer.isNull())
			{
				srvWrites.push_back({.binding = 9, .type = rhi::ArgumentType::storageBuffer,
				                     .buffer = emissiveBuffer});
			}
			srvWrites.push_back({.binding = 4, .type = rhi::ArgumentType::storageBuffer, .buffer = vertexArena});
			srvWrites.push_back({.binding = 5, .type = rhi::ArgumentType::storageBuffer, .buffer = indexArena});
			if (!materialBuffer.isNull())
			{
				srvWrites.push_back({.binding = 6, .type = rhi::ArgumentType::storageBuffer,
				                     .buffer = materialBuffer});
			}
			for (uint32_t i = 0u; i < texLimit; ++i)
			{
				if (!bindlessTexViews[i].isNull())
				{
					srvWrites.push_back({.binding = 16u, .arrayElement = i,
					                     .type = rhi::ArgumentType::sampledTexture,
					                     .textureView = bindlessTexViews[i]});
				}
			}
			const std::array<rhi::ArgumentWrite, 1> uavWrites{{
				{.binding = 0, .type = rhi::ArgumentType::storageTexture,
				 .textureView = m_introReferenceTarget.view()},
			}};
			const std::array<rhi::ArgumentWrite, 1> smpWrites{{
				{.binding = 0, .type = rhi::ArgumentType::sampler, .sampler = m_linearRepeatSamplerHandle},
			}};
			device.updateArgumentTable(srvTable, srvWrites);
			device.updateArgumentTable(uavTable, uavWrites);
			device.updateArgumentTable(smpTable, smpWrites);

			m_rtSceneModule.asManager.bindResidency(*context.commandBuffer);
			rhi::ComputeEncoder* enc = context.commandBuffer->beginComputePass();
			enc->setPipeline(m_introReferencePipeline);
			enc->setArgumentTable(0, srvTable);
			enc->setArgumentTable(1, uavTable);
			enc->setArgumentTable(2, smpTable);
			enc->setRootConstants(kPrimaryRootConstantsSlot,
			                      std::as_bytes(std::span{&m_introReferenceConstants, 1}));
			enc->dispatch(rhi::DispatchDesc{(extent.width + 7u) / 8u, (extent.height + 7u) / 8u, 1u});
			context.commandBuffer->endEncoding();
		}

		// Composite the dedicated reference accumulator into the scene HDR target every frame
		// (including after convergence, since earlier raster passes still clear/overwrite scene HDR).
		// Transition both images explicitly for the transfer blit and restore their steady-state
		// layouts (General for the accumulator, ShaderRead for scene HDR before FinalColorPass).
		const rhi::TextureHandle sceneHdr = getSceneColorHdrImage();
		if (sceneHdr.isNull() || getSceneColorHdrFormat() != rhi::TextureFormat::rgba16Sfloat)
		{
			if (!m_introReferenceLogged)
			{
				m_introReferenceLogged = true;
				LOGI("[IntroRef] composite skipped: scene HDR target missing or not rgba16Sfloat");
			}
			return false;
		}
		{
			const std::array<rhi::TextureBarrier, 2> toBlit{{
				{
					.texture = m_introReferenceTarget.image(),
					.before = rhi::ResourceState::General,
					.after = rhi::ResourceState::TransferSrc,
					.range = colorRange,
				},
				{
					.texture = sceneHdr,
					.before = rhi::ResourceState::ShaderRead,
					.after = rhi::ResourceState::TransferDst,
					.range = colorRange,
				},
			}};
			context.commandBuffer->resourceBarrier(toBlit, {});

			rhi::ComputeEncoder* blitEncoder = context.commandBuffer->beginComputePass();
			rhi::TextureBlitDesc blit{};
			blit.srcTexture = m_introReferenceTarget.image();
			blit.dstTexture = sceneHdr;
			blit.aspect = rhi::TextureAspect::color;
			blit.srcOffsets[1] = {static_cast<int32_t>(extent.width),
			                      static_cast<int32_t>(extent.height), 1};
			blit.dstOffsets[1] = {static_cast<int32_t>(extent.width),
			                      static_cast<int32_t>(extent.height), 1};
			blitEncoder->blitTexture(blit);
			context.commandBuffer->endEncoding();

			const std::array<rhi::TextureBarrier, 2> fromBlit{{
				{
					.texture = m_introReferenceTarget.image(),
					.before = rhi::ResourceState::TransferSrc,
					.after = rhi::ResourceState::General,
					.range = colorRange,
				},
				{
					.texture = sceneHdr,
					.before = rhi::ResourceState::TransferDst,
					.after = rhi::ResourceState::ShaderRead,
					.range = colorRange,
				},
			}};
			context.commandBuffer->resourceBarrier(fromBlit, {});
		}

		if (shouldTrace)
		{
			if (!m_introReferenceLogged)
			{
				m_introReferenceLogged = true;
				LOGI("[IntroRef] first dispatch %ux%u bounces=%u target_samples=%u",
				     extent.width, extent.height,
				     m_reconstructionModule.history.frame.reference.maxBounces,
				     m_reconstructionModule.history.frame.reference.targetSamples);
			}
			if (m_reconstructionModule.history.frame.reference.accumulatedSamples % 32u == 0u
			    || m_reconstructionModule.history.frame.reference.converged())
			{
				LOGI("[IntroRef] samples=%u/%u viewport=%ux%u", m_reconstructionModule.history.frame.reference.accumulatedSamples,
				     m_reconstructionModule.history.frame.reference.targetSamples, extent.width, extent.height);
			}
		}
		if (std::getenv("MGIP_REF_REVISION_TRACE") != nullptr)
		{
			// Logged only after successful command encoding/composition; a skipped/invalid pass cannot
			// masquerade as a completed sample block. CPU command evidence, not GPU readback by itself.
			LOGI("[RefAccum] frame=%llu marker=%s time=%.6f revision=%llu light_key=%llu generation=%llu before=%u after=%u target=%u dispatch=%u restart=%u first_sample=%.0f overwrite=%.0f extent=%ux%u camera=(%.6f,%.6f,%.6f) forward=(%.6f,%.6f,%.6f) proj_y=%.6f",
			     static_cast<unsigned long long>(context.frameNumber), context.params->automationDebugMarker.c_str(),
			     context.params->timeSeconds, static_cast<unsigned long long>(revision),
			     static_cast<unsigned long long>(getLightContentKey()),
			     static_cast<unsigned long long>(publicationGeneration),
			     samplesBefore, m_reconstructionModule.history.frame.reference.accumulatedSamples, m_reconstructionModule.history.frame.reference.targetSamples,
			     shouldTrace ? 1u : 0u, restartRequested ? 1u : 0u,
			     shouldTrace ? m_introReferenceConstants.params0[0] : -1.0f,
			     shouldTrace ? m_introReferenceConstants.params0[3] : 0.0f, extent.width, extent.height,
			     camera.cameraPosition.x, camera.cameraPosition.y, camera.cameraPosition.z,
			     forward.x, forward.y, forward.z, camera.projection[1][1]);
		}
		return true;
	}

	bool GPUDrivenRenderer::sharcPairViewRequested() const
	{
		if (!m_ptDebugQuadConfig.enabled || !m_hybridRTModule.hybridTelemetry.isReady()
			|| !m_hybridRTModule.introSchedule.runs(IntroPass::UnifiedIndirect))
			return false;
		const auto& modes = m_ptDebugQuadConfig.quadrantModes;
		return std::any_of(modes.begin(), modes.end(), [](uint32_t mode)
		{
			return mode >= SHARC_PAIR_MODE_FIRST && mode <= SHARC_PAIR_MODE_LAST;
		});
	}

	void GPUDrivenRenderer::setPTDebugQuadConfig(const PTDebugQuadConfig& config)
	{
		m_ptDebugQuadConfig = config;
		if (m_ptDebugQuadConfig.enabled && m_renderer.hasRHIDevice())
		{
			const rhi::Extent2D ext = getDisplayExtent();
			if (ext.width >= 2u && ext.height >= 2u
			    && (!m_ptDebugQuadReady
			        || m_ptDebugQuadExtent.width != std::max(2u, ext.width & ~1u)
			        || m_ptDebugQuadExtent.height != std::max(2u, ext.height & ~1u)))
			{
				if (initPTDebugQuadResources())
				{
					(void)ensurePTDebugQuadTarget(ext);
				}
			}
		}
	}

	bool GPUDrivenRenderer::initPTDebugQuadResources()
	{
		if (m_ptDebugQuadReady)
		{
			return true;
		}
#ifdef USE_SLANG
		if (!m_renderer.hasRHIDevice())
		{
			return false;
		}
		rhi::Device& device = getRHIDevice();

		const std::array<rhi::ArgumentBinding, 21> bindings{{
			{0,  rhi::ArgumentType::storageTexture, rhi::ShaderStage::compute, 1},
			{1,  rhi::ArgumentType::sampledTexture, rhi::ShaderStage::compute, 1},
			{2,  rhi::ArgumentType::sampledTexture, rhi::ShaderStage::compute, 1},
			{3,  rhi::ArgumentType::sampledTexture, rhi::ShaderStage::compute, 1},
			{4,  rhi::ArgumentType::sampledTexture, rhi::ShaderStage::compute, 1},
			{5,  rhi::ArgumentType::sampledTexture, rhi::ShaderStage::compute, 1},
			{6,  rhi::ArgumentType::sampledTexture, rhi::ShaderStage::compute, 1},
			{7,  rhi::ArgumentType::sampledTexture, rhi::ShaderStage::compute, 1},
			{8,  rhi::ArgumentType::sampledTexture, rhi::ShaderStage::compute, 1},
			{9,  rhi::ArgumentType::sampledTexture, rhi::ShaderStage::compute, 1},
			{10, rhi::ArgumentType::storageBuffer,  rhi::ShaderStage::compute, 1},
			{11, rhi::ArgumentType::storageBuffer,  rhi::ShaderStage::compute, 1},
			{12, rhi::ArgumentType::uniformBuffer,  rhi::ShaderStage::compute, 1},
			{13, rhi::ArgumentType::sampledTexture, rhi::ShaderStage::compute, 1},
			{14, rhi::ArgumentType::sampledTexture, rhi::ShaderStage::compute, 1},
			{15, rhi::ArgumentType::sampledTexture, rhi::ShaderStage::compute, 1},
			{16, rhi::ArgumentType::sampledTexture, rhi::ShaderStage::compute, 1},
			{17, rhi::ArgumentType::sampledTexture, rhi::ShaderStage::compute, 1},
			// 18/19: local analytic light lists for DebugView modes 21..23 (T008/FR-003).
			{18, rhi::ArgumentType::storageBuffer,  rhi::ShaderStage::compute, 1},
			{19, rhi::ArgumentType::storageBuffer,  rhi::ShaderStage::compute, 1},
			{20, rhi::ArgumentType::storageBuffer,  rhi::ShaderStage::compute, 1},
		}};
		m_ptDebugQuadLayout = device.createArgumentLayout({
			.bindings = bindings,
			.debugName = "PTDebugQuad.Layout",
		});
		if (m_ptDebugQuadLayout.isNull())
		{
			shutdownPTDebugQuadResources();
			return false;
		}

		// 1x1 r32Uint fallback so binding 17 (Texture2D<uint> occurrenceIds) stays valid under
		// Metal/Vulkan validation even when the editor occurrence pass is inactive.
		m_ptDebugUintFallbackImage = device.createTexture(rhi::TextureDesc{
			.dimension = rhi::TextureDimension::e2D,
			.format = rhi::TextureFormat::r32Uint,
			.usage = rhi::TextureUsageFlags::sampled | rhi::TextureUsageFlags::transferDst,
			.extent = {1u, 1u, 1u},
			.mipLevels = 1u,
			.arrayLayers = 1u,
			.debugName = "PTDebugQuadUintFallback",
		});
		if (!m_ptDebugUintFallbackImage.isNull())
		{
			m_ptDebugUintFallbackView = device.createTextureView(rhi::TextureViewCreateDesc{
				.image = m_ptDebugUintFallbackImage,
				.format = rhi::TextureFormat::r32Uint,
				.viewType = rhi::ImageViewType::e2D,
				.aspect = rhi::TextureAspect::color,
				.levelCount = 1u,
				.layerCount = 1u,
				.debugName = "PTDebugQuadUintFallbackView",
			});
		}
		m_ptDebugUintFallbackInitialized = false;
		if (m_ptDebugUintFallbackView.isNull())
		{
			shutdownPTDebugQuadResources();
			return false;
		}

		for (uint32_t f = 0u; f < 3u; ++f)
		{
			m_ptDebugQuadTables[f] = createOwnedTable(getRHIDevice(), m_ptDebugQuadLayout, "pt-debug-quad");
			if (m_ptDebugQuadTables[f].isNull())
			{
				shutdownPTDebugQuadResources();
				return false;
			}
		}

		const std::array<rhi::ArgumentLayoutHandle, 1> layouts{{m_ptDebugQuadLayout}};
		const std::array<rhi::RootBindingDesc, 1> roots{{
			rhi::RootBindingDesc{
				.slot = kPrimaryRootConstantsSlot,
				.kind = rhi::RootBindingKind::constants,
				.visibility = rhi::ShaderStage::compute,
				.size = sizeof(glm::vec4) * 6u,
				.alignment = 4u,
			},
		}};
		const rhi::PipelineBindingSchemaStorage schema{layouts, roots};
		m_ptDebugQuadPipeline = device.createComputePipeline(rhi::ComputePipelineDesc{
			.shaderStage = rhi::ShaderEntry{
				.stage = rhi::ShaderStage::compute,
				.library = loadEmbeddedSpirvLibrary(
					device, pt_debug_quad_slang,
					std::size(pt_debug_quad_slang) * sizeof(uint32_t), "CS_PTDebugQuad"),
				.entryPoint = "CS_PTDebugQuad",
			},
			.bindingSchema = schema.view(),
			.threadgroupSize = {8u, 8u, 1u},
			.specializationVariant = 0x7022u,
		});
		if (m_ptDebugQuadPipeline.isNull())
		{
			shutdownPTDebugQuadResources();
			return false;
		}

		m_ptDebugQuadReady = true;
		return true;
#else
		return false;
#endif
	}

	void GPUDrivenRenderer::destroyPTDebugQuadTarget()
	{
		m_ptDebugQuadLayoutInitialized = false;
		m_ptDebugQuadExtent = {};
		if (m_ptDebugQuadTextureId != 0u)
		{
			unregisterDebugTexture(m_ptDebugQuadTextureId);
			m_ptDebugQuadTextureId = 0u;
		}
		if (!m_renderer.hasRHIDevice())
		{
			m_ptDebugQuadView = {};
			m_ptDebugQuadImage = {};
			return;
		}
		rhi::Device& device = getRHIDevice();
		if (!m_ptDebugQuadView.isNull())
		{
			device.destroyTextureView(m_ptDebugQuadView);
			m_ptDebugQuadView = {};
		}
		if (!m_ptDebugQuadImage.isNull())
		{
			device.destroyTexture(m_ptDebugQuadImage);
			m_ptDebugQuadImage = {};
		}
	}

	bool GPUDrivenRenderer::ensurePTDebugQuadTarget(rhi::Extent2D targetExtent)
	{
		if (!m_renderer.hasRHIDevice() || targetExtent.width < 2u || targetExtent.height < 2u)
		{
			return false;
		}
		// Match actual display extent (even dimensions so all 4 quadrants are exact half-resolution
		// with the exact same aspect ratio as the rendered viewport).
		const rhi::Extent2D desired{
			std::max(2u, targetExtent.width & ~1u),
			std::max(2u, targetExtent.height & ~1u),
		};
		if (!m_ptDebugQuadImage.isNull() && !m_ptDebugQuadView.isNull()
		    && m_ptDebugQuadTextureId != 0u
		    && m_ptDebugQuadExtent.width == desired.width
		    && m_ptDebugQuadExtent.height == desired.height)
		{
			return true;
		}

		if (!m_ptDebugQuadImage.isNull())
		{
			waitForIdle();
			destroyPTDebugQuadTarget();
		}

		rhi::Device& device = getRHIDevice();
		m_ptDebugQuadImage = device.createTexture(rhi::TextureDesc{
			.dimension = rhi::TextureDimension::e2D,
			.format = rhi::TextureFormat::rgba8Unorm,
			.usage = rhi::TextureUsageFlags::sampled | rhi::TextureUsageFlags::storage
				| rhi::TextureUsageFlags::transferDst,
			.extent = {desired.width, desired.height, 1u},
			.mipLevels = 1u,
			.arrayLayers = 1u,
			.debugName = "PTDebugQuadAtlas",
		});
		if (m_ptDebugQuadImage.isNull())
		{
			return false;
		}
		m_ptDebugQuadView = device.createTextureView(rhi::TextureViewCreateDesc{
			.image = m_ptDebugQuadImage,
			.format = rhi::TextureFormat::rgba8Unorm,
			.viewType = rhi::ImageViewType::e2D,
			.aspect = rhi::TextureAspect::color,
			.levelCount = 1u,
			.layerCount = 1u,
			.debugName = "PTDebugQuadAtlasView",
		});
		if (m_ptDebugQuadView.isNull())
		{
			destroyPTDebugQuadTarget();
			return false;
		}

		m_ptDebugQuadTextureId = registerDebugTexture(m_ptDebugQuadView);
		m_ptDebugQuadExtent = desired;
		m_ptDebugQuadLayoutInitialized = false;
		return m_ptDebugQuadTextureId != 0u;
	}

	void GPUDrivenRenderer::shutdownPTDebugQuadResources()
	{
		m_ptDebugQuadReady = false;
		destroyPTDebugQuadTarget();
		if (!m_renderer.hasRHIDevice())
		{
			m_ptDebugQuadPipeline = {};
			m_ptDebugQuadTables.fill({});
			m_ptDebugQuadLayout = {};
			m_ptDebugUintFallbackView = {};
			m_ptDebugUintFallbackImage = {};
			m_ptDebugUintFallbackInitialized = false;
			return;
		}
		rhi::Device& device = getRHIDevice();
		if (!m_ptDebugUintFallbackView.isNull())
		{
			device.destroyTextureView(m_ptDebugUintFallbackView);
			m_ptDebugUintFallbackView = {};
		}
		if (!m_ptDebugUintFallbackImage.isNull())
		{
			device.destroyTexture(m_ptDebugUintFallbackImage);
			m_ptDebugUintFallbackImage = {};
		}
		m_ptDebugUintFallbackInitialized = false;
		if (!m_ptDebugQuadPipeline.isNull())
		{
			device.destroyPipeline(m_ptDebugQuadPipeline);
			m_ptDebugQuadPipeline = {};
		}
		for (auto& t : m_ptDebugQuadTables)
		{
			if (!t.isNull())
			{
				getRHIDevice().destroyArgumentTable(t);
				t = {};
			}
		}
		if (!m_ptDebugQuadLayout.isNull())
		{
			device.destroyArgumentLayout(m_ptDebugQuadLayout);
			m_ptDebugQuadLayout = {};
		}
	}

	void GPUDrivenRenderer::recordPTDebugQuad(const PassContext& context)
	{
		if (!m_ptDebugQuadConfig.enabled || context.commandBuffer == nullptr || context.params == nullptr)
		{
			return;
		}
		const GPUDrivenFrameTargets* frameTargets = context.params->frameTargets;
		if (frameTargets == nullptr || frameTargets->surface.sceneDepthView.isNull()
		    || frameTargets->surface.gbufferViews[0].isNull() || frameTargets->surface.gbufferViews[1].isNull())
		{
			return;
		}
		if (!m_ptDebugQuadReady && !initPTDebugQuadResources())
		{
			return;
		}
		if (m_ptDebugQuadImage.isNull() || m_ptDebugQuadView.isNull()
		    || m_ptDebugQuadExtent.width < 2u || m_ptDebugQuadExtent.height < 2u)
		{
			if (!ensurePTDebugQuadTarget(getDisplayExtent()))
			{
				return;
			}
		}

		const uint32_t atlasWidth = m_ptDebugQuadExtent.width;
		const uint32_t atlasHeight = m_ptDebugQuadExtent.height;
		const rhi::TextureSubresourceRange colorRange{
			.aspect = rhi::TextureAspect::color,
			.baseMipLevel = 0,
			.levelCount = 1,
			.baseArrayLayer = 0,
			.layerCount = 1,
		};
		if (!m_ptDebugQuadLayoutInitialized)
		{
			const rhi::TextureBarrier initBarrier{
				.texture = m_ptDebugQuadImage,
				.before = rhi::ResourceState::Undefined,
				.after = rhi::ResourceState::General,
				.range = colorRange,
			};
			context.commandBuffer->resourceBarrier(std::span{&initBarrier, 1}, {});
			m_ptDebugQuadLayoutInitialized = true;
		}

		const uint32_t slot = context.frameIndex % static_cast<uint32_t>(m_ptDebugQuadTables.size());
		const rhi::ArgumentTableHandle table = m_ptDebugQuadTables[slot];
		if (table.isNull())
		{
			return;
		}

		const rhi::TextureViewHandle fallbackColor = frameTargets->surface.gbufferViews[0];
		const rhi::TextureViewHandle giView = !m_reconstructionModule.targets.rtgiDiffuseResolvedView.isNull()
			? m_reconstructionModule.targets.rtgiDiffuseResolvedView : fallbackColor;
		const rhi::TextureViewHandle reflView = !m_reconstructionModule.targets.rtReflectionResolvedView.isNull()
			? m_reconstructionModule.targets.rtReflectionResolvedView : fallbackColor;
		const rhi::TextureViewHandle directView = !m_hybridRTModule.stochasticDirectLightFeature.getDirectDiffuseResolvedView().isNull()
			? m_hybridRTModule.stochasticDirectLightFeature.getDirectDiffuseResolvedView() : fallbackColor;
		const rhi::TextureViewHandle velView = !frameTargets->temporal.velocityView.isNull()
			? frameTargets->temporal.velocityView : fallbackColor;
		const rhi::TextureViewHandle directSpecView =
			!m_hybridRTModule.stochasticDirectLightFeature.getDirectSpecularResolvedView().isNull()
				? m_hybridRTModule.stochasticDirectLightFeature.getDirectSpecularResolvedView() : fallbackColor;
		const rhi::TextureViewHandle sceneHdrView = !frameTargets->surface.sceneColorHdrView.isNull()
			? frameTargets->surface.sceneColorHdrView : fallbackColor;

		if (context.transientAllocator == nullptr || !context.cameraAllocValid)
		{
			return;
		}
		// SHaRC Cache viz (feature 002 T028): bind the live cache buffers when the cache exists.
		// When it does not (Reference mode / SHaRC disabled) the quadrant reports "inactive" via
		// the signal mask, so the tables still need *some* valid storage buffer to stay legal.
		const rhi::BufferHandle fallbackBuf = context.transientAllocator->getBufferHandle();
		const bool sharcVizReady = m_radianceCacheModule.sharcRenderer.isReady();
		const rhi::BufferHandle sharcHashBuf = sharcVizReady
			? m_radianceCacheModule.sharcRenderer.getHashEntriesBuffer() : fallbackBuf;
		const rhi::BufferHandle sharcResolvedBuf = sharcVizReady
			? m_radianceCacheModule.sharcRenderer.getResolvedBuffer() : fallbackBuf;
		const float sharcSceneScale = sharcVizReady
			? std::max(m_radianceCacheModule.sharcRenderer.state().sceneScale, 0.05f) : 1.0f;

		if (!m_ptDebugUintFallbackInitialized && !m_ptDebugUintFallbackImage.isNull())
		{
			const rhi::TextureBarrier initUint{
				.texture = m_ptDebugUintFallbackImage,
				.before = rhi::ResourceState::Undefined,
				.after = rhi::ResourceState::ShaderRead,
				.range = colorRange,
			};
			context.commandBuffer->resourceBarrier(std::span{&initUint, 1}, {});
			m_ptDebugUintFallbackInitialized = true;
		}

		const rhi::TextureViewHandle giRawView = !m_hybridRTModule.targets.rtgiDiffuseRawView.isNull()
			? m_hybridRTModule.targets.rtgiDiffuseRawView : fallbackColor;
		const rhi::TextureViewHandle reflRawView = !m_hybridRTModule.targets.rtReflectionRawView.isNull()
			? m_hybridRTModule.targets.rtReflectionRawView : fallbackColor;
		const rhi::TextureViewHandle rtaoView = !m_hybridRTModule.stochasticDirectLightFeature.getRTAOResolvedView().isNull()
			? m_hybridRTModule.stochasticDirectLightFeature.getRTAOResolvedView() : fallbackColor;
		const bool refAccumValid = !m_introReferenceTarget.view().isNull()
			&& m_reconstructionModule.history.frame.reference.accumulatedSamples > 0u;
		const rhi::TextureViewHandle refView = refAccumValid
			? m_introReferenceTarget.view() : fallbackColor;
		const auto tokenView = debugOccurrenceView();
		const auto occurrenceView = tokenView.isNull() ? m_ptDebugUintFallbackView : tokenView;

		// Local analytic light lists for DebugView modes 21..23 (T008/FR-003). When a list is empty the
		// shader's own count guard keeps the mode inactive, so a null buffer never dereferences.
		const rhi::BufferHandle debugPointLights = getRTGIPointLightBuffer(context.frameIndex);
		const rhi::BufferHandle debugSpotLights = getRTGISpotLightBuffer(context.frameIndex);
		const rhi::BufferHandle debugLightFallback = debugPointLights.isNull()
			? (debugSpotLights.isNull() ? getRTGIInstanceBuffer() : debugSpotLights)
			: debugPointLights;

		const std::array<rhi::ArgumentWrite, 21> writes{{
			{.binding = 0, .type = rhi::ArgumentType::storageTexture, .textureView = m_ptDebugQuadView},
			{.binding = 1, .type = rhi::ArgumentType::sampledTexture, .textureView = frameTargets->surface.sceneDepthView},
			{.binding = 2, .type = rhi::ArgumentType::sampledTexture, .textureView = frameTargets->surface.gbufferViews[0]},
			{.binding = 3, .type = rhi::ArgumentType::sampledTexture, .textureView = frameTargets->surface.gbufferViews[1]},
			{.binding = 4, .type = rhi::ArgumentType::sampledTexture, .textureView = giView,
			 .accessIntent = !m_reconstructionModule.targets.rtgiDiffuseResolvedView.isNull()
				 ? rhi::ArgumentAccessIntent::readWrite : rhi::ArgumentAccessIntent::sampledRead},
			{.binding = 5, .type = rhi::ArgumentType::sampledTexture, .textureView = reflView,
			 .accessIntent = !m_reconstructionModule.targets.rtReflectionResolvedView.isNull()
				 ? rhi::ArgumentAccessIntent::readWrite : rhi::ArgumentAccessIntent::sampledRead},
			{.binding = 6, .type = rhi::ArgumentType::sampledTexture, .textureView = directView,
			 .accessIntent = !m_hybridRTModule.stochasticDirectLightFeature.getDirectDiffuseResolvedView().isNull()
				 ? rhi::ArgumentAccessIntent::readWrite : rhi::ArgumentAccessIntent::sampledRead},
			{.binding = 7, .type = rhi::ArgumentType::sampledTexture, .textureView = velView},
			{.binding = 8, .type = rhi::ArgumentType::sampledTexture, .textureView = directSpecView,
			 .accessIntent = !m_hybridRTModule.stochasticDirectLightFeature.getDirectSpecularResolvedView().isNull()
				 ? rhi::ArgumentAccessIntent::readWrite : rhi::ArgumentAccessIntent::sampledRead},
			// Scene HDR is restored to ShaderRead by the Reference composite / lighting pass, so it is a
			// plain sampled read here.
			{.binding = 9,  .type = rhi::ArgumentType::sampledTexture, .textureView = sceneHdrView},
			{.binding = 10, .type = rhi::ArgumentType::storageBuffer,  .buffer = sharcHashBuf},
			{.binding = 11, .type = rhi::ArgumentType::storageBuffer,  .buffer = sharcResolvedBuf},
			{.binding = 12, .type = rhi::ArgumentType::uniformBuffer,
			 .buffer = context.transientAllocator->getBufferHandle(),
			 .offset = context.cameraAlloc.offset,
			 .size = sizeof(shaderio::CameraUniforms)},
			{.binding = 13, .type = rhi::ArgumentType::sampledTexture, .textureView = giRawView,
			 .accessIntent = !m_hybridRTModule.targets.rtgiDiffuseRawView.isNull()
				 ? rhi::ArgumentAccessIntent::readWrite : rhi::ArgumentAccessIntent::sampledRead},
			{.binding = 14, .type = rhi::ArgumentType::sampledTexture, .textureView = reflRawView,
			 .accessIntent = !m_hybridRTModule.targets.rtReflectionRawView.isNull()
				 ? rhi::ArgumentAccessIntent::readWrite : rhi::ArgumentAccessIntent::sampledRead},
			{.binding = 15, .type = rhi::ArgumentType::sampledTexture, .textureView = rtaoView,
			 .accessIntent = !m_hybridRTModule.stochasticDirectLightFeature.getRTAOResolvedView().isNull()
				 ? rhi::ArgumentAccessIntent::readWrite : rhi::ArgumentAccessIntent::sampledRead},
			{.binding = 16, .type = rhi::ArgumentType::sampledTexture, .textureView = refView,
			 .accessIntent = refAccumValid
				 ? rhi::ArgumentAccessIntent::readWrite : rhi::ArgumentAccessIntent::sampledRead},
			{.binding = 17, .type = rhi::ArgumentType::sampledTexture, .textureView = occurrenceView},
			{.binding = 18, .type = rhi::ArgumentType::storageBuffer,
			 .buffer = !debugPointLights.isNull() ? debugPointLights : debugLightFallback},
			{.binding = 19, .type = rhi::ArgumentType::storageBuffer,
			 .buffer = !debugSpotLights.isNull() ? debugSpotLights : debugLightFallback},
			{.binding = 20, .type = rhi::ArgumentType::storageBuffer,
			 .buffer = m_hybridRTModule.hybridTelemetry.isReady() ? m_hybridRTModule.hybridTelemetry.getCounterBuffer() : debugLightFallback},
		}};
		getRHIDevice().updateArgumentTable(table, writes);

		float nearPlane = 0.1f;
		if (context.params->cameraUniforms != nullptr)
		{
			const float projA = context.params->cameraUniforms->projection[2][2];
			const float projB = context.params->cameraUniforms->projection[3][2];
			if (std::abs(projA + 1.0f) > 1e-5f)
			{
				nearPlane = std::max(std::abs(projB / (projA + 1.0f)), 0.01f);
			}
		}

		// Unjitter offset in framebuffer UV so pre-TAA GBuffer debug quadrants stay steady
		// even in Realtime modes when TAA Halton jitter is active.
		const float jitterUvX = -m_reconstructionModule.history.frame.currentTAAJitterUv.x;
		const float jitterUvY = (getRHIDevice().getBackendInfo().type == rhi::BackendType::vulkan)
			? -m_reconstructionModule.history.frame.currentTAAJitterUv.y
			: m_reconstructionModule.history.frame.currentTAAJitterUv.y;

		glm::vec4 csmSplits(12.0f, 28.0f, 55.0f, 100.0f);
		if (const shaderio::ShadowUniforms* shadowData = getCSMShadowResources().getShadowUniformsData();
		    shadowData != nullptr && shadowData->cascadeSplitDistances.x > 0.0f)
		{
			const auto& sd = shadowData->cascadeSplitDistances;
			csmSplits = glm::vec4(sd.x, sd.y, sd.z, sd.w);
		}
		const uint32_t effectiveLayout = m_ptDebugQuadConfig.layout == DebugViewportLayout::Off
			? static_cast<uint32_t>(DebugViewportLayout::FiveWayInset)
			: static_cast<uint32_t>(m_ptDebugQuadConfig.layout);

		// Upper bound of the local light range window, so the "nearest light distance" view can
		// normalise its range bands against the scene instead of a hardcoded constant.
		float debugLocalLightMaxRange = 1.0f;
		if (context.params->sceneLights.size() > 0u)
		{
			for (const SceneLight& light : context.params->sceneLights)
			{
				if (light.enabled)
				{
					debugLocalLightMaxRange = std::max(debugLocalLightMaxRange, light.range);
				}
			}
		}

		struct PTDebugQuadPush
		{
			glm::vec4 params0;
			glm::vec4 params1;
			glm::vec4 params2;
			glm::vec4 params3;
			glm::vec4 params4;
			glm::vec4 params5;
		} push{
			.params0 = glm::vec4(static_cast<float>(atlasWidth), static_cast<float>(atlasHeight),
			                     nearPlane, std::max(m_ptDebugQuadConfig.exposure, 0.05f)),
			.params1 = glm::vec4(static_cast<float>(m_ptDebugQuadConfig.quadrantModes[0]),
			                     static_cast<float>(m_ptDebugQuadConfig.quadrantModes[1]),
			                     static_cast<float>(m_ptDebugQuadConfig.quadrantModes[2]),
			                     static_cast<float>(m_ptDebugQuadConfig.quadrantModes[3])),
			.params2 = glm::vec4(jitterUvX, jitterUvY,
			                     static_cast<float>(getActivePTDebugSignalMask()),
			                     sharcSceneScale),
			.params3 = csmSplits,
			.params4 = glm::vec4(static_cast<float>(effectiveLayout),
			                     std::clamp(m_ptDebugQuadConfig.wipePosition, 0.0f, 1.0f),
			                     std::clamp(m_ptDebugQuadConfig.diffGain, 0.5f, 20.0f),
			                     0.0f),
			.params5 = glm::vec4(static_cast<float>(getActivePointLightCount()),
			                     static_cast<float>(getActiveSpotLightCount()),
			                     debugLocalLightMaxRange,
			                     0.0f),
		};

		context.commandBuffer->beginEvent("PTDebugQuad");
		rhi::ComputeEncoder* enc = context.commandBuffer->beginComputePass();
		enc->setPipeline(m_ptDebugQuadPipeline);
		enc->setArgumentTable(0, table);
		enc->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{&push, 1}));
		enc->dispatch(rhi::DispatchDesc{(atlasWidth + 7u) / 8u, (atlasHeight + 7u) / 8u, 1u});
		context.commandBuffer->endEncoding();
		context.commandBuffer->barrier(rhi::StageFlags::compute, rhi::StageFlags::fragmentShader,
		                               rhi::HazardFlags::textureWrites);
		context.commandBuffer->endEvent();
	}

	bool GPUDrivenRenderer::render(const RenderParams& params, const DebugPassOptions* options)
	{
        if (params.renderUi && !m_imguiHost.isInitialized())
            throw std::logic_error("UI requested without a screen overlay");
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.Render");
		updateRTSchedule();
		// Frame boundary: safe place to allocate persistent RT resources (SHaRC cache pipelines/buffers)
		// before any command buffer starts recording.
		(void)ensureSHaRCResources();
		// T035: map a counter slot only once the frame ring has completed the frame that wrote it.
		if (m_useHybridGraph) m_hybridRTModule.hybridTelemetry.collect(getRHIDevice(), getRenderDevice().getFrameNumber(),
		                          getRenderDevice().getFrameRingDepth());
		// A314/A316: publish the frame's binding environment once, so passes stop reading the
		// argument tables/extents back off this renderer through per-feature getters.
		refreshPassBindings(getCurrentFrameIndexHint());
		// Consume the transient editor material preview before preparing draw data.
		if (m_editorMaterialColorPreview != params.editorMaterialColorPreview)
		{
			const std::optional<editor::SceneMaterialColorPreview> previousPreview =
				m_editorMaterialColorPreview;
			m_editorMaterialColorPreview = params.editorMaterialColorPreview;
			m_persistentDrawDataDirty = true;
			m_dirtyPersistentDrawIndices.clear();

			// A color preview only changes the draw records that reference the
			// selected material.  Marking the whole persistent draw stream dirty
			// made every mouse move rebuild and upload Sponza's entire payload.
			// Keep the conservative full-upload fallback when the transaction draw
			// records are not available yet (for example during the first scene
			// publication).
			const auto markPreviewMaterial = [this](
				const std::optional<editor::SceneMaterialColorPreview>& preview)
			{
				if (!preview || !preview->valid()) return;
				const std::vector<SceneUploadResult::SceneDrawRecord>* drawRecords =
					&m_sceneDrawRecords;
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
				if (m_sceneTransactionRendererStateLease != nullptr)
					drawRecords = &m_sceneTransactionRendererStateLease->upload.drawRecords;
#endif
				if (drawRecords == nullptr || drawRecords->empty()) return;
				const uint32_t count = static_cast<uint32_t>(drawRecords->size());
				for (uint32_t index = 0u; index < count; ++index)
				{
					if ((*drawRecords)[index].materialIndex == preview->materialIndex)
						m_dirtyPersistentDrawIndices.push_back(index);
				}
			};
			markPreviewMaterial(previousPreview);
			markPreviewMaterial(m_editorMaterialColorPreview);
		}
		// Record the render scale and consume it through the full resize() path (which
		// rebuilds scene targets AND refreshes HiZ / pass bindings), never mid-recording.
		const float requestedRenderScale = std::clamp(options ? options->renderScale : params.debugOptions.renderScale, 0.1f, 1.0f);
		const bool renderScaleChanged =
			requestedRenderScale != m_sceneResources.getRenderScale();
		setSceneRenderScale(requestedRenderScale);
		// GPUDrivenRenderer owns all extent-dependent resources layered over
		// RenderDevice. Consume viewport changes before refreshing scene handles or
		// preparing temporal state. Viewport resize compares against the DISPLAY extent
		// (window size), not the render extent, which is scaled by renderScale.
		const rhi::Extent2D currentDisplayExtent = getDisplayExtent();
		if (renderScaleChanged)
		{
			resize(currentDisplayExtent);
		}
		else if (params.viewportSize.width > 0u && params.viewportSize.height > 0u
			&& (params.viewportSize.width != currentDisplayExtent.width
				|| params.viewportSize.height != currentDisplayExtent.height))
		{
			resize(params.viewportSize);
		}
		const bool sceneRenderingSuspended = m_suspendSceneRendering;
		if (params.cameraCutSerial != m_reconstructionModule.history.frame.cameraCutSerial)
		{
			m_reconstructionModule.history.invalidateContent();
			m_reconstructionModule.history.frame.cameraCutSerial = params.cameraCutSerial;
		}
		FrameHistory::Attempt historyAttempt(m_reconstructionModule.history);
		{
			m_surfaceModule.hiZDepthPyramid.resize(getSceneExtent());
		}
		{
			flushPendingMeshletUpload();
		}
		{
			flushPendingSceneUploads();
		}
		{
					const rhi::TextureHandle sceneOutputBeforeRefresh =
						m_frameTargets.surface.outputImage;
					const rhi::TextureHandle sceneDepthBeforeRefresh =
						m_frameTargets.surface.sceneDepthImage;
					refreshSceneView();
					if (sceneOutputBeforeRefresh != m_frameTargets.surface.outputImage ||
						sceneDepthBeforeRefresh != m_frameTargets.surface.sceneDepthImage)
					{
						// RenderDevice may rebuild swapchain-dependent images inside
						// renderWithPassExecutor after GPUDrivenRenderer::resize returned.
						// Retire any editor target that was bound to the old device
						// image generation before recording this frame.
#if !defined(__ANDROID__)
						invalidateEditorPickingPublication();
#endif
					}
		}
		const uint32_t safeObjectCount = getSafePersistentObjectCount();
		const shaderio::GPUCullDrawCounts cachedDrawCounts = getLastGPUCullingDrawCounts();
		const uint32_t visibleCount = cachedDrawCounts.totalCount;
		m_runtimeStats.batchStats.visibleCount = visibleCount;
		m_runtimeStats.batchStats.batchCount =
			static_cast<uint32_t>((cachedDrawCounts.opaqueCount > 0u ? 1u : 0u)
				+ (cachedDrawCounts.alphaTestCount > 0u ? 1u : 0u)
				+ (cachedDrawCounts.transparentCount > 0u ? 1u : 0u));
		m_runtimeStats.batchStats.sortPassCount = 0u;
		const std::span<const uint32_t> opaqueDrawIndices = getOpaqueDrawIndices();
		const std::span<const uint32_t> alphaTestDrawIndices = getAlphaTestDrawIndices();
		const std::span<const uint32_t> transparentDrawIndices = getTransparentDrawIndices();
		// history ping-pong 视图在 frame-slot-ready callback 中 refreshSceneView
		// 之后、lighting descriptor update 之前选择，确保 RenderDevice 内部的
		// resize/rebuild 不会留下 stale views。
		// TAA 奇偶性由 m_reconstructionModule.history.frame.taaHistoryWriteIndex 独立维护，并且只在真正写 history 后推进；
		// 全局 m_reconstructionModule.history.frame.temporalFrameCounter 继续服务 jitter/DDGI。飞行帧 ring index 不能代替
		// 任何时间奇偶性，否则交换链 ≥3 镜像时会周期性读到旧历史。
		bool csmCascadeMatricesPrepared = params.csmCascadeMatricesPrepared;
		if (shouldUpdateCSMCascadeMatrices(params))
		{
			// This pre-wait call prepares the CPU cascade snapshot. GPU-driven per-frame
			// lighting data is copied only by the slot-ready callback below; the legacy
			// single CSM UBO mirror is not used as a frame-slot synchronization mechanism.
			updateCSMShadowMatrices(params);
			csmCascadeMatricesPrepared = true;
		}
		m_runtimeStats.visibilityOwnership = GPUDrivenVisibilityOwnership::gpuOwned;
		m_runtimeStats.visibilityDiagnostics = GPUDrivenVisibilityDiagnostics{
			.safeObjectCount = safeObjectCount,
			.currentGPUCullingObjectCount = 0u,
			.previousGPUCullingObjectCount = 0u,
			.opaqueCapacity = static_cast<uint32_t>(opaqueDrawIndices.size()),
			.alphaCapacity = static_cast<uint32_t>(alphaTestDrawIndices.size()),
			.transparentCapacity = static_cast<uint32_t>(transparentDrawIndices.size()),
			.maxMobileTransparentDraws = kMobileMaxTransparentDraws,
			.transparentOrderingCpuSeeded = !transparentDrawIndices.empty(),
			.materialSortKeysCpuSeeded = true,
			.transparentCapacityOverflow = transparentDrawIndices.size() > kMobileMaxTransparentDraws,
		};
		const bool visibilitySortEnabled = kEnableShippingVisibilitySort && !sceneRenderingSuspended;
		if (visibilitySortEnabled)
		{
			{
				if (m_cachedStaticVisibilitySortTopologyVersion != m_sceneTopologyVersion)
				{
					m_cachedStaticVisibilitySortObjects.clear();
					m_cachedStaticVisibilitySortKeys.clear();
					const size_t staticSortInputCount =
						opaqueDrawIndices.size() + alphaTestDrawIndices.size();
					m_cachedStaticVisibilitySortObjects.reserve(staticSortInputCount);
					m_cachedStaticVisibilitySortKeys.reserve(staticSortInputCount);
					const auto appendStaticDraws = [&](std::span<const uint32_t> drawIndices, uint32_t categoryValue)
					{
						for (uint32_t drawIndex : drawIndices)
						{
							MeshHandle meshHandle = kNullMeshHandle;
							if (!tryGetMeshHandleForDrawIndex(drawIndex, meshHandle))
							{
								continue;
							}

							const MeshRecord* mesh = nullptr;
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
							mesh = m_renderer.tryGetSceneTransactionMesh(meshHandle);
#endif
							if (mesh == nullptr) mesh = m_geometryModule.sceneMeshPool.tryGet(meshHandle);
							if (mesh == nullptr)
							{
								continue;
							}

							const uint32_t subKey =
								mesh->materialIndex >= 0
									? std::min(static_cast<uint32_t>(mesh->materialIndex), kVisibilitySortKeyMask)
									: kVisibilitySortKeyMask;
							m_cachedStaticVisibilitySortObjects.push_back(drawIndex);
							m_cachedStaticVisibilitySortKeys.push_back(encodeVisibilitySortKey(categoryValue, subKey));
						}
					};
					appendStaticDraws(opaqueDrawIndices, kVisibilitySortCategoryOpaque);
					appendStaticDraws(alphaTestDrawIndices, kVisibilitySortCategoryAlpha);
					m_cachedStaticVisibilitySortTopologyVersion = m_sceneTopologyVersion;
				}

				// Transparent sort keys are generated on the GPU (shader.visibility_sort_keygen.slang)
				// from GPUSceneObject.worldMatrixRows and this camera position. The CPU only
				// publishes which draws participate and the scene object each one reads.
				m_visibilitySortCameraPosition =
					params.cameraUniforms != nullptr ? params.cameraUniforms->cameraPosition : glm::vec3(0.0f);
				uint32_t sortSceneObjectCount = m_sceneRegistry.getObjectCount();
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
				if (m_sceneTransactionRendererStateLease != nullptr)
				{
					sortSceneObjectCount =
						static_cast<uint32_t>(m_sceneTransactionRendererStateLease->overlayObjects.size());
				}
#endif
				m_visibilitySortInputObjects.clear();
				m_visibilitySortInputSceneObjects.clear();
				m_visibilitySortInputObjects.reserve(transparentDrawIndices.size());
				m_visibilitySortInputSceneObjects.reserve(transparentDrawIndices.size());
				const auto appendTransparentDraws = [&](std::span<const uint32_t> drawIndices)
				{
					for (uint32_t drawIndex : drawIndices)
					{
						MeshHandle meshHandle = kNullMeshHandle;
						if (!tryGetMeshHandleForDrawIndex(drawIndex, meshHandle))
						{
							continue;
						}

						uint32_t sceneObjectIndex = UINT32_MAX;
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
						if (m_sceneTransactionRendererStateLease != nullptr)
						{
							// Transaction registries register one object per draw record in
							// draw-record order, so the dense object index is the draw index.
							sceneObjectIndex = drawIndex;
						}
						else
#endif
						if (drawIndex < m_drawIdentityByDrawIndex.size())
						{
							sceneObjectIndex = m_drawIdentityByDrawIndex[drawIndex].sceneObjectIndex;
						}
						if (sceneObjectIndex >= sortSceneObjectCount)
						{
							continue;
						}

						m_visibilitySortInputObjects.push_back(drawIndex);
						m_visibilitySortInputSceneObjects.push_back(sceneObjectIndex);
					}
				};
				appendTransparentDraws(transparentDrawIndices);
				m_runtimeStats.batchStats.sortPassCount =
					computeBitonicSortPassCount(static_cast<uint32_t>(m_visibilitySortInputObjects.size()));
				m_runtimeStats.visibilityDiagnostics.sortInputCount =
					static_cast<uint32_t>(m_visibilitySortInputObjects.size());
				m_runtimeStats.visibilityDiagnostics.sortPaddedCount =
					m_visibilitySortInputObjects.empty()
						? 0u
						: nextPowerOfTwo(static_cast<uint32_t>(m_visibilitySortInputObjects.size()));
			}
		}
		else
		{
			m_visibilitySortInputObjects.clear();
			m_visibilitySortInputSceneObjects.clear();
		}

		RenderParams gpuParams = params;
		if (options) gpuParams.debugOptions = *options;
		gpuParams.csmCascadeMatricesPrepared = csmCascadeMatricesPrepared;
		m_reconstructionModule.history.frame.previousTAAJitterUv = m_reconstructionModule.history.frame.currentTAAJitterUv;
		m_reconstructionModule.history.frame.currentTAAJitterUv = glm::vec2(0.0f);
		if (params.cameraUniforms != nullptr)
		{
			const shaderio::CameraUniforms unjitteredCamera = *params.cameraUniforms;
			if (!m_reconstructionModule.history.frame.previousCameraValid)
			{
				m_reconstructionModule.history.frame.previousCameraUniforms = unjitteredCamera;
				m_reconstructionModule.history.frame.previousJitteredViewProjection = unjitteredCamera.viewProjection;
			}

			m_reconstructionModule.history.frame.temporalCameraUniforms = unjitteredCamera;
			m_reconstructionModule.history.frame.temporalCameraUniforms.prevView = m_reconstructionModule.history.frame.previousCameraUniforms.view;
			m_reconstructionModule.history.frame.temporalCameraUniforms.prevProjection = m_reconstructionModule.history.frame.previousCameraUniforms.projection;
			m_reconstructionModule.history.frame.temporalCameraUniforms.prevViewProjection = m_reconstructionModule.history.frame.previousCameraUniforms.viewProjection;
			m_reconstructionModule.history.frame.temporalCameraUniforms.unjitteredViewProjection = unjitteredCamera.viewProjection;
			m_reconstructionModule.history.frame.temporalCameraUniforms.unjitteredInverseViewProjection = unjitteredCamera.inverseViewProjection;
			m_reconstructionModule.history.frame.temporalCameraUniforms.prevUnjitteredViewProjection = m_reconstructionModule.history.frame.previousCameraUniforms.viewProjection;
			m_reconstructionModule.history.frame.temporalCameraUniforms.prevJitteredViewProjection = m_reconstructionModule.history.frame.previousJitteredViewProjection;
			// Decide whether MetalFX temporal upscaling replaces the internal TAA resolve.
			m_reconstructionModule.history.frame.metalFxTemporalActive = gpuParams.debugOptions.enablePostProcessing
				&& gpuParams.debugOptions.upscalingMode == 3
				&& getRHIDevice().getBackendInfo().type == rhi::BackendType::metal
				&& getRHIDevice().supportsTemporalUpscaling();
			if (m_reconstructionModule.history.frame.metalFxTemporalActive)
			{
				static bool loggedMetalFx = false;
				if (!loggedMetalFx)
				{
					loggedMetalFx = true;
					const rhi::Extent2D renderExtent = getSceneExtent();
					const rhi::Extent2D displayExtent = getDisplayExtent();
					LOGI("[METALFX] temporal upscaling active: render=%ux%u -> display=%ux%u (scale=%.2f)",
					     renderExtent.width, renderExtent.height, displayExtent.width, displayExtent.height,
					     gpuParams.debugOptions.renderScale);
				}
			}
			const rhi::Extent2D temporalExtent = getSceneExtent();
			if (m_hybridRTModule.introSchedule.mode != IntroMode::Reference
				&& gpuParams.debugOptions.enablePostProcessing
				&& (gpuParams.debugOptions.enableTAA || m_reconstructionModule.history.frame.metalFxTemporalActive)
				&& temporalExtent.width > 0u && temporalExtent.height > 0u)
			{
				const uint64_t jitterIndex = m_reconstructionModule.history.frame.temporalFrameCounter + 1u;
				const glm::vec2 jitter = (glm::vec2(halton(jitterIndex, 2u), halton(jitterIndex, 3u)) - glm::vec2(0.5f))
					* (2.0f * gpuParams.debugOptions.taaJitterScale);
				const glm::vec2 jitterNdc = glm::vec2(jitter.x / static_cast<float>(temporalExtent.width),
				                                      jitter.y / static_cast<float>(temporalExtent.height));
				m_reconstructionModule.history.frame.currentTAAJitterUv = jitterNdc * 0.5f;
				if (clipspace::isOrthographicProjection(m_reconstructionModule.history.frame.temporalCameraUniforms.projection))
				{
					m_reconstructionModule.history.frame.temporalCameraUniforms.projection[3][0] += jitterNdc.x;
					m_reconstructionModule.history.frame.temporalCameraUniforms.projection[3][1] += jitterNdc.y;
				}
				else
				{
					m_reconstructionModule.history.frame.temporalCameraUniforms.projection[2][0] += jitterNdc.x;
					m_reconstructionModule.history.frame.temporalCameraUniforms.projection[2][1] += jitterNdc.y;
				}
				m_reconstructionModule.history.frame.temporalCameraUniforms.viewProjection = m_reconstructionModule.history.frame.temporalCameraUniforms.projection * m_reconstructionModule.history.frame.temporalCameraUniforms
					.view;
				m_reconstructionModule.history.frame.temporalCameraUniforms.inverseViewProjection = glm::inverse(m_reconstructionModule.history.frame.temporalCameraUniforms.viewProjection);
			}
			gpuParams.cameraUniforms = &m_reconstructionModule.history.frame.temporalCameraUniforms;

			// MetalFX frame generation: interpolate an extra frame between rendered
			// frames and dual-present. Only meaningful alongside temporal upscaling.
			const bool frameGenRequested =
				gpuParams.debugOptions.frameGeneration && m_reconstructionModule.history.frame.metalFxTemporalActive;
			if (frameGenRequested)
			{
				rhi::Swapchain::FrameGenerationDesc fgDesc{};
				fgDesc.depth = getSceneDepthImage();
				fgDesc.motion = getVelocityImage();
				// Match MetalFXTemporalUpscaler: velocity is (currentUv - previousUv) in
				// framebuffer UV (Y-down), so X negates and Y keeps +height.
				fgDesc.motionScaleX = -static_cast<float>(temporalExtent.width);
				fgDesc.motionScaleY = static_cast<float>(temporalExtent.height);
				fgDesc.jitterX = -m_reconstructionModule.history.frame.currentTAAJitterUv.x * static_cast<float>(temporalExtent.width);
				// Match MetalFXTemporalUpscale's jitter sign convention:
				// projection[2][0/1] += jitterNdc shifts NDC by -jitterNdc -> fb X shift is
				// -jitterUv.x * W, fb Y shift is +jitterUv.y * H (Y-flip cancels the minus).
				fgDesc.jitterY = m_reconstructionModule.history.frame.currentTAAJitterUv.y * static_cast<float>(temporalExtent.height);
				const glm::mat4& proj = params.cameraUniforms->projection;
				fgDesc.fovRadians = 2.0f * std::atan(1.0f / proj[1][1]);
				// Reversed-Z [0,1] perspective depth row: near = B/(1+A), far = B/A.
				const float projA = proj[2][2];
				const float projB = proj[3][2];
				fgDesc.nearZ = (1.0f + projA) != 0.0f ? projB / (1.0f + projA) : 0.1f;
				fgDesc.farZ = projA != 0.0f ? projB / projA : 1000.0f;
				fgDesc.aspect = static_cast<float>(temporalExtent.width)
					/ static_cast<float>(std::max(1u, temporalExtent.height));
				m_renderer.configureFrameGeneration(true, fgDesc);
			}
			else
			{
				m_renderer.configureFrameGeneration(false, {});
			}
		}
		{
			if (isMeshletRenderingActive())
			{
				gpuParams.debugOptions.enableGPUOcclusionCulling = params.debugOptions.enableGPUMeshletOcclusionCulling;
			}
			m_reconstructionModule.history.frame.lastHiZCameraDeltaDistance = 0.0f;
			m_reconstructionModule.history.frame.lastHiZFastCameraFallbackTriggered = false;
			if (params.cameraUniforms != nullptr)
			{
				const glm::vec3 cameraPosition = params.cameraUniforms->cameraPosition;
				if (m_reconstructionModule.history.frame.hiZCameraHistoryValid)
				{
					m_reconstructionModule.history.frame.lastHiZCameraDeltaDistance = glm::length(cameraPosition - m_reconstructionModule.history.frame.lastHiZCameraPosition);
					m_reconstructionModule.history.frame.lastHiZFastCameraFallbackTriggered =
						m_reconstructionModule.history.frame.lastHiZCameraDeltaDistance > kGPUDrivenHiZFastCameraFallbackDistance;
					if (m_reconstructionModule.history.frame.lastHiZFastCameraFallbackTriggered)
					{
						gpuParams.debugOptions.enableGPUOcclusionCulling = false;
					}
				}
				m_reconstructionModule.history.frame.lastHiZCameraPosition = cameraPosition;
				m_reconstructionModule.history.frame.hiZCameraHistoryValid = true;
			}
			const bool publishViews = !sceneRenderingSuspended && m_visibilityInputs.usePersistentCullingObjects;
			gpuParams.gpuDrivenSceneView = publishViews ? &m_sceneView : nullptr;
			gpuParams.visibilityInputs = publishViews ? &m_visibilityInputs : nullptr;
			gpuParams.frameTargets = publishViews ? &m_frameTargets : nullptr;
			if (sceneRenderingSuspended || gpuParams.gpuDrivenSceneView != nullptr)
			{
				gpuParams.gltfModel = nullptr;
			}
		}

		uint32_t preparedFrameIndex = std::numeric_limits<uint32_t>::max();
		uint32_t preparedHistoryReadIndex = std::numeric_limits<uint32_t>::max();
		uint32_t preparedHistoryWriteIndex = std::numeric_limits<uint32_t>::max();
		rhi::TextureHandle preparedHistoryReadImage{};
		rhi::TextureHandle preparedHistoryWriteImage{};
		std::array<rhi::TextureHandle, 9> preparedBloomImages{};
		std::array<rhi::TextureHandle, 3> preparedGBufferImages{};
		rhi::TextureHandle preparedSceneColorHdrImage{};
		rhi::TextureHandle preparedVelocityImage{};
		bool preparedClusterStatsProducer = false;
		rhi::TextureHandle preparedCSMImage{};
		GPUSceneRegistry* recordedRegistry = nullptr;
		const bool frameSubmitted = submitPassGraph(
			gpuParams, recordedRegistry,
			[&](const FrameContext& frame)
			{
				const uint32_t frameIndex = frame.frameIndex;
				ASSERT(frame.isValid(), "GPU-driven frame-slot callback requires a valid FrameContext");
				ASSERT(preparedFrameIndex == std::numeric_limits<uint32_t>::max(),
				       "GPU-driven frame-slot callback must run exactly once");
				ASSERT(frameIndex == getCurrentFrameIndexHint(),
				       "GPU-driven frame-slot callback must use RenderDevice's current frame index");
				const uint32_t frameSlotCount = getFrameSlotCount();
				ASSERT(frameSlotCount > 0u && frameIndex < frameSlotCount,
				       "GPU-driven callback frame index must map to the authoritative frame ring");
				ASSERT(frameSlotCount == m_lightingModule.lightResources.getFrameCount(),
				       "GPU-driven light resources must exactly match the RenderDevice frame ring");

				// prepareFrameResources has waited for the prior submission that owned this
				// physical slot, so its readback is complete before the slot is reused.
				m_lightingModule.lightResources.cacheClusterStats(frameIndex);

				// The slot has retired and is about to record a new producer frame.
				// Clear temporal publication metadata before any pass can early-out;
				// GBuffer republishes only after the current raw culling dispatch is
				// known to have been recorded for this topology generation.
				invalidateSortedBootstrapState(frameIndex);
				invalidateRawCullingBootstrapState(frameIndex);
				if (frameIndex < m_transparentVisibilityPatchFrames.size())
				{
					m_transparentVisibilityPatchFrames[frameIndex].prefixReuseBarrierPending = false;
				}

				// RenderDevice has completed any internal resize/rebuild before invoking this
				// callback. Refresh every scene handle and then rewrite all pass bindings so no
				// descriptor or PassExecutor entry can retain a destroyed pre-resize view.
				refreshSceneView();
				if (shouldUpdateCSMCascadeMatrices(gpuParams))
				{
					updateCSMShadowMatrices(gpuParams);
				}
				else
				{
					publishShadowLightingSnapshot();
				}
				// A301: scene-derived visibility inputs are only final after refreshSceneView().
				// This callback is not resize-only: RenderDevice::renderWithPassExecutor calls
				// onFrameSlotReady() once per recorded frame, after prepareFrameResources(), so
				// every frame republishes both the scene view and these visibility inputs.
				publishVisibilityFrame(frameIndex);
				for (size_t gbufferIndex = 0; gbufferIndex < preparedGBufferImages.size(); ++gbufferIndex)
				{
					preparedGBufferImages[gbufferIndex] = m_frameTargets.surface.gbufferImages[gbufferIndex];
				}
				preparedSceneColorHdrImage = m_frameTargets.surface.sceneColorHdrImage;
				preparedVelocityImage = m_frameTargets.temporal.velocityImage;
				preparedCSMImage = getCSMShadowResources().getCascadeImage();
				const uint32_t historyWriteIndex = m_reconstructionModule.history.frame.taaHistoryWriteIndex;
				const uint32_t historyReadIndex = historyWriteIndex ^ 1u;
				preparedHistoryReadIndex = historyReadIndex;
				preparedHistoryWriteIndex = historyWriteIndex;
				m_frameTargets.temporal.sceneColorHistoryReadImage = getSceneColorHistoryImage(historyReadIndex);
				m_frameTargets.temporal.sceneColorHistoryReadView = getSceneColorHistoryView(historyReadIndex);
				m_frameTargets.temporal.sceneColorHistoryWriteImage = getSceneColorHistoryImage(historyWriteIndex);
				m_frameTargets.temporal.sceneColorHistoryWriteView = getSceneColorHistoryView(historyWriteIndex);
				bindStaticPassResources();
				m_passExecutor.bindTexture({
					.handle = kPassDepthPyramidHandle,
					.rhiTexture = m_surfaceModule.hiZDepthPyramid.getImageHandle(),
					.aspect = rhi::TextureAspect::color,
					.initialState = rhi::ResourceState::Undefined,
					.isSwapchain = false,
				});
				bindPhase7PassResources();
				const std::array<rhi::TextureHandle, 9> bloomResources{
					getBloomHalfImage(),
					getBloomQuarterImage(),
					getBloomEighthImage(),
					getBloomSixteenthImage(),
					getBloomThirtySecondImage(),
					getBloomUpsampleSixteenthImage(),
					getBloomUpsampleEighthImage(),
					getBloomUpsampleQuarterImage(),
					getBloomOutputImage(),
				};
				for (size_t bloomIndex = 0; bloomIndex < bloomResources.size(); ++bloomIndex)
				{
					preparedBloomImages[bloomIndex] =
						bloomResources[bloomIndex];
				}

				if (isFlaxStyleDDGIRequested() && params.cameraUniforms != nullptr)
				{
					// Scheduling advances only for a frame whose slot preparation succeeded.
					updateFlaxCascadeScheduling(params.cameraUniforms->cameraPosition);
				}

				// RenderDevice invokes this only after prepareFrameResources has waited/
				// begun frameIndex and before beginCommandRecording()/drawFrame(). Keep every
				// GPU-driven per-slot mapped write, descriptor update, and indexed pass binding here.
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
				if (m_sceneTransactionRendererStateLease != nullptr &&
					m_sceneTransactionRendererStateLease->registry != nullptr &&
					m_sceneTransactionRendererStateLease->registry->isDirty())
				{
					auto* registry = m_sceneTransactionRendererStateLease->registry;
					registry->recordUpdates(m_renderer.beginCommandRecording(), frameIndex);
					recordedRegistry = registry;
				}
#endif
				preparePersistentDrawData();
				uploadPersistentDrawData(frameIndex);
				updateGPUDrivenLights(params, frameIndex);
				m_runtimeStats.visibilityDiagnostics.currentGPUCullingObjectCount =
					getGPUCullingObjectCount(frameIndex);
				m_runtimeStats.visibilityDiagnostics.previousGPUCullingObjectCount =
					getPreviousGPUCullingObjectCount(frameIndex);
				m_passExecutor.bindTexture({
					.handle = kPassVelocityHandle,
					.rhiTexture = m_frameTargets.temporal.velocityImage,
					.aspect = rhi::TextureAspect::color,
					.initialState = m_reconstructionModule.history.velocityResourceState.state,
					.isSwapchain = false,
				});
				const rhi::TextureHandle historyReadTexture = m_frameTargets.temporal.sceneColorHistoryReadImage;
				const rhi::TextureHandle historyWriteTexture = m_frameTargets.temporal.sceneColorHistoryWriteImage;
				preparedHistoryReadImage = historyReadTexture;
				m_reconstructionModule.history.sceneColorHistoryStates[historyReadIndex].track(preparedHistoryReadImage);
				preparedHistoryWriteImage = historyWriteTexture;
				m_reconstructionModule.history.sceneColorHistoryStates[historyWriteIndex].track(preparedHistoryWriteImage);
				m_passExecutor.bindTexture({
					.handle = kPassSceneColorHistoryReadHandle,
					.rhiTexture = historyReadTexture,
					.aspect = rhi::TextureAspect::color,
					.initialState = m_reconstructionModule.history.sceneColorHistoryStates[historyReadIndex].state,
					.isSwapchain = false,
					.contentValid = m_reconstructionModule.history.frame.taaHistoryValid,
				});
				m_passExecutor.bindTexture({
					.handle = kPassSceneColorHistoryWriteHandle,
					.rhiTexture = historyWriteTexture,
					.aspect = rhi::TextureAspect::color,
					.initialState = m_reconstructionModule.history.sceneColorHistoryStates[historyWriteIndex].state,
					.isSwapchain = false,
				});

				if (visibilitySortEnabled)
				{
					ASSERT(frameIndex < m_visibilitySortFrames.size(),
					       "Visibility-sort resources must match the RenderDevice frame ring");
					prepareVisibilitySortInputs(frameIndex);
					if (frameIndex < m_visibilitySortFrames.size())
					{
						const VisibilitySortFrameResources& sortResources = m_visibilitySortFrames[frameIndex];
						m_passExecutor.bindBuffer({
							.handle = kPassGPUDrivenSortKeyBufferHandle,
							.rhiBuffer = sortResources.keyBuffer,
						});
						m_passExecutor.bindBuffer({
							.handle = kPassGPUDrivenSortValueBufferHandle,
							.rhiBuffer = sortResources.valueBuffer,
						});
					}
				}
				else
				{
					m_passExecutor.bindBuffer({
						.handle = kPassGPUDrivenSortKeyBufferHandle,
						.rhiBuffer = {},
					});
					m_passExecutor.bindBuffer({
						.handle = kPassGPUDrivenSortValueBufferHandle,
						.rhiBuffer = {},
					});
				}

				updatePhase7Descriptors(frameIndex);
#if !defined(__ANDROID__)
				prepareEditorOverlayFrame(frameIndex, gpuParams);
#endif
				preparedClusterStatsProducer = gpuParams.debugOptions.enableClusteredLighting
					&& !getClusteredLightCullingPipelineHandle().isNull()
					&& !getLightCoarseCullingArgumentTable(frameIndex).isNull()
					&& !getClusterStatsBufferHandle(frameIndex).isNull()
					&& !getClusterStatsReadbackBufferHandle(frameIndex).isNull();
				preparedFrameIndex = frameIndex;
			});
		if (!frameSubmitted)
		{
#if !defined(__ANDROID__)
			reconcileEditorOverlayFrameAfterRenderAttempt();
			abandonEditorPickingRecordedFrame();
#endif
			return false;
		}
		historyAttempt.submitted(gpuParams.debugOptions.enablePostProcessing && gpuParams.debugOptions.enableTAA);
		ASSERT(preparedFrameIndex != std::numeric_limits<uint32_t>::max(),
		       "Submitted GPU-driven frame must retain its prepared frame index");
		ASSERT(preparedHistoryReadIndex < m_reconstructionModule.history.sceneColorHistoryStates.size()
			&& preparedHistoryWriteIndex < m_reconstructionModule.history.sceneColorHistoryStates.size(),
		       "Submitted GPU-driven frame must retain its physical TAA history parity");
		commitSubmittedSceneTransformHistory();
#if !defined(__ANDROID__)
		reconcileEditorOverlayFrameAfterRenderAttempt();
		publishEditorPickingFrameSubmission(m_passExecutor.execution().submission);
#endif
		// Publish the executor's recorded terminal texture states only after submission.
		constexpr std::array<TextureHandle, 3> gbufferHandles{
			kPassGBuffer0Handle,
			kPassGBuffer1Handle,
			kPassGBuffer2Handle,
		};
		for (size_t gbufferIndex = 0; gbufferIndex < preparedGBufferImages.size(); ++gbufferIndex)
		{
			m_reconstructionModule.history.gbufferResourceStates[gbufferIndex].commit(preparedGBufferImages[gbufferIndex], m_passExecutor, gbufferHandles[gbufferIndex]);
		}
		m_reconstructionModule.history.sceneColorHdrResourceState.commit(preparedSceneColorHdrImage, m_passExecutor, kPassSceneColorHdrHandle);
		m_reconstructionModule.history.depthResourceState.commit(getSceneDepthImage(), m_passExecutor, kPassSceneDepthHandle);
		m_reconstructionModule.history.velocityResourceState.commit(preparedVelocityImage, m_passExecutor, kPassVelocityHandle);
		m_reconstructionModule.history.csmResourceState.commit(preparedCSMImage, m_passExecutor, kPassCSMShadowHandle);
		// Track the two physical images independently of content validity and parity.
		m_reconstructionModule.history.sceneColorHistoryStates[preparedHistoryReadIndex].commit(preparedHistoryReadImage,
			m_passExecutor, kPassSceneColorHistoryReadHandle);
		m_reconstructionModule.history.sceneColorHistoryStates[preparedHistoryWriteIndex].commit(preparedHistoryWriteImage,
			m_passExecutor, kPassSceneColorHistoryWriteHandle);
		constexpr std::array<TextureHandle, 9> bloomHandles{
			kPassBloomHalfHandle,
			kPassBloomQuarterHandle,
			kPassBloomEighthHandle,
			kPassBloomSixteenthHandle,
			kPassBloomThirtySecondHandle,
			kPassBloomUpsampleSixteenthHandle,
			kPassBloomUpsampleEighthHandle,
			kPassBloomUpsampleQuarterHandle,
			kPassBloomOutputHandle,
		};
		for (size_t bloomIndex = 0; bloomIndex < preparedBloomImages.size(); ++bloomIndex)
		{
			m_reconstructionModule.history.bloomResourceStates[bloomIndex].commit(preparedBloomImages[bloomIndex],
				m_passExecutor, bloomHandles[bloomIndex]);
		}
		const uint32_t frameIndex = preparedFrameIndex;
		// renderWithPassExecutor returns only after submitting the recorded graph.
		// Publish this slot's producer only now; its next cache occurs after the
		// FrameScheduler waits for this exact physical slot's submission token.
		m_lightingModule.lightResources.markClusterStatsProducerSubmitted(frameIndex, preparedClusterStatsProducer);
		const rhi::ArgumentTableHandle gpuCullingArgumentTable = getGPUCullingArgumentTable(frameIndex);
		{
			m_runtimeStats.indirectDrawCount = m_runtimeStats.batchStats.visibleCount;
			m_runtimeStats.indirectCommandStride = getGPUCullingIndirectCommandStride();
			m_runtimeStats.ownsFullRenderChain = true;
			m_runtimeStats.hiZGeneration = m_surfaceModule.hiZDepthPyramid.getGenerationCount();
			m_runtimeStats.ownsHiZVisibilityChain =
				m_surfaceModule.hiZDepthPyramid.isValid()
				&& m_surfaceModule.hiZDepthPyramid.getSourceDepth().index == kPassSceneDepthHandle.index
				&& m_surfaceModule.hiZDepthPyramid.getSourceDepth().generation == kPassSceneDepthHandle.generation
				&& m_surfaceModule.hiZDepthPyramid.getLastBoundArgumentTable().index == gpuCullingArgumentTable.index
				&& m_surfaceModule.hiZDepthPyramid.getLastBoundArgumentTable().generation == gpuCullingArgumentTable.generation
				&& m_surfaceModule.hiZDepthPyramid.getLastBoundBinding() == 5;
			const HiZDepthPyramid::MobilePolicy& hiZPolicy = m_surfaceModule.hiZDepthPyramid.getMobilePolicy();
			const rhi::Extent2D hiZSourceExtent = m_surfaceModule.hiZDepthPyramid.getSourceExtent();
			const rhi::Extent2D hiZPyramidExtent = m_surfaceModule.hiZDepthPyramid.getExtent();
			m_runtimeStats.hiZDiagnostics = GPUDrivenHiZDiagnostics{
				.sourceWidth = hiZSourceExtent.width,
				.sourceHeight = hiZSourceExtent.height,
				.pyramidWidth = hiZPyramidExtent.width,
				.pyramidHeight = hiZPyramidExtent.height,
				.mipCount = m_surfaceModule.hiZDepthPyramid.getMipCount(),
				.fullMipCount = m_surfaceModule.hiZDepthPyramid.getFullMipCount(),
				.policyDownsampleDivisor = hiZPolicy.downsampleDivisor,
				.policyMaxMipCount = hiZPolicy.maxMipCount,
				.policyMinMipSize = hiZPolicy.minMipSize,
				.estimatedMemoryBytes = m_surfaceModule.hiZDepthPyramid.getEstimatedMemoryBytes(),
				.generation = m_surfaceModule.hiZDepthPyramid.getGenerationCount(),
				.valid = m_surfaceModule.hiZDepthPyramid.isValid(),
				.boundForGpuCulling = m_runtimeStats.ownsHiZVisibilityChain,
				.frustumCullingEnabled = gpuParams.debugOptions.enableGPUFrustumCulling,
				.occlusionCullingEnabled = gpuParams.debugOptions.enableGPUOcclusionCulling,
				.meshletOcclusionEnabled = gpuParams.debugOptions.enableGPUMeshletOcclusionCulling,
				.meshletConeCullingEnabled = gpuParams.debugOptions.enableGPUMeshletConeCulling,
				.depthEpsilon = kGPUDrivenHiZDepthEpsilon,
				.conservativeRadiusScale = kGPUDrivenHiZConservativeRadiusScale,
				.conservativeRadiusBias = kGPUDrivenHiZConservativeRadiusBias,
				.nearRejectEpsilon = kGPUDrivenHiZNearRejectEpsilon,
				.largeObjectFootprintThreshold = kGPUDrivenHiZLargeObjectFootprintThreshold,
				.fastCameraFallbackDistance = kGPUDrivenHiZFastCameraFallbackDistance,
				.cameraDeltaDistance = m_reconstructionModule.history.frame.lastHiZCameraDeltaDistance,
				.fastCameraFallbackTriggered = m_reconstructionModule.history.frame.lastHiZFastCameraFallbackTriggered,
			};
			const rhi::Extent2D postExtent = getSceneExtent();
			const rhi::TextureFormat outputFormat = getOutputTextureFormat();
			const rhi::TextureFormat sceneColorFormat = getSceneColorHdrFormat();
			constexpr rhi::TextureFormat kRecommendedMobileHdrFormat = rhi::TextureFormat::rgba16Sfloat;
			m_runtimeStats.postProcessDiagnostics = GPUDrivenPostProcessDiagnostics{
				.displayWidth = getSwapchainExtent().width,
				.displayHeight = getSwapchainExtent().height,
				.internalWidth = postExtent.width,
				.internalHeight = postExtent.height,
				.outputWidth = postExtent.width,
				.outputHeight = postExtent.height,
				.outputFormat = outputFormat,
				.sceneColorFormat = sceneColorFormat,
				.recommendedHdrFormat = kRecommendedMobileHdrFormat,
				.outputFormatName = formatDisplayName(outputFormat),
				.sceneColorFormatName = formatDisplayName(sceneColorFormat),
				.recommendedHdrFormatName = formatDisplayName(kRecommendedMobileHdrFormat),
				.outputMemoryBytes = getOutputTextureEstimatedBytes(),
				.sceneColorMemoryBytes = getSceneColorHdrEstimatedBytes(),
				.recommendedHdrMemoryBytes = estimateTextureBytes(postExtent, kRecommendedMobileHdrFormat),
				.bloomHalfQuarterMemoryBytes = getBloomEstimatedBytes(),
				.fixedExposure = gpuParams.debugOptions.postExposure,
				.adaptiveExposureTarget = gpuParams.debugOptions.exposureTargetLuminance,
				.minAutoExposure = gpuParams.debugOptions.minAutoExposure,
				.maxAutoExposure = gpuParams.debugOptions.maxAutoExposure,
				.bloomIntensity = gpuParams.debugOptions.bloomIntensity,
				.bloomThreshold = gpuParams.debugOptions.bloomThreshold,
				.colorSaturation = gpuParams.debugOptions.colorSaturation,
				.colorContrast = gpuParams.debugOptions.colorContrast,
				.colorGamma = gpuParams.debugOptions.colorGamma,
				.colorLutStrength = gpuParams.debugOptions.colorLutStrength,
				.vignetteIntensity = gpuParams.debugOptions.vignetteIntensity,
				.lensDirtIntensity = gpuParams.debugOptions.lensDirtIntensity,
				.taaBlendWeight = gpuParams.debugOptions.taaBlendWeight,
				.taaJitterScale = gpuParams.debugOptions.taaJitterScale,
				.renderScale = gpuParams.debugOptions.renderScale,
				.upscaleMode = static_cast<uint32_t>(std::max(0, gpuParams.debugOptions.upscalingMode)),
				.hdrSceneColorActive = sceneColorFormat == kRecommendedMobileHdrFormat
				&& !m_frameTargets.surface.sceneColorHdrImage.isNull()
				&& !getGPUDrivenLightHdrPipelineHandle().isNull(),
				.mobileHdrRecommended = true,
				.toneMapInLightPass = false,
				.finalColorPassActive = !getFinalColorPipelineHandle().isNull(),
				.velocityBufferActive = !m_frameTargets.temporal.velocityImage.isNull()
				&& !getVelocityPipelineHandle().isNull(),
				.taaPassActive = gpuParams.debugOptions.enablePostProcessing
				&& gpuParams.debugOptions.enableTAA
				&& !getTAAResolvePipelineHandle().isNull(),
				.taaHistoryValid = m_reconstructionModule.history.frame.taaHistoryValid,
				.temporalUpscalingActive = false,
				.internalRenderScaleBlocked = gpuParams.debugOptions.renderScale < 0.999f,
				.exposurePassActive = gpuParams.debugOptions.enablePostProcessing,
				.adaptiveExposureActive = gpuParams.debugOptions.enablePostProcessing
				&& gpuParams.debugOptions.enableAdaptiveExposure,
				.bloomPassActive = gpuParams.debugOptions.enableBloom
				&& gpuParams.debugOptions.enablePostProcessing
				&& !getBloomPrefilterPipelineHandle().isNull()
				&& !getBloomDownsamplePipelineHandle().isNull()
				&& !getBloomUpsamplePipelineHandle().isNull(),
				.colorGradingLutActive = gpuParams.debugOptions.enablePostProcessing
				&& gpuParams.debugOptions.enableColorGrading
				&& gpuParams.debugOptions.colorLutStrength > 0.0f
				&& !m_postProcessModule.postProcessTargets.colorGradingLutView.isNull(),
				.lensEffectsActive = gpuParams.debugOptions.enablePostProcessing
				&& gpuParams.debugOptions.enableLensEffects,
			};
			const rhi::Extent2D iblExtent = getIBLEnvironmentExtent();
			m_runtimeStats.iblDiagnostics = GPUDrivenIBLDiagnostics{
				.width = iblExtent.width,
				.height = iblExtent.height,
				.mipCount = getIBLEnvironmentMipCount(),
				.format = getIBLEnvironmentFormat(),
				.formatName = formatDisplayName(getIBLEnvironmentFormat()),
				.estimatedMemoryBytes = getIBLEnvironmentEstimatedBytes(),
				.intensity = gpuParams.debugOptions.iblIntensity,
				.enabled = gpuParams.debugOptions.enableIBL,
				.loaded = getIBLEnvironmentLoaded(),
				.fallback = getIBLUsingFallback(),
				.irradianceReady = m_lightingModule.iblResources.isSplitSumReady(),
				.prefilteredReady = m_lightingModule.iblResources.isSplitSumReady(),
				.brdfLutReady = m_lightingModule.iblResources.isInitialized(),
				.splitSumReady = m_lightingModule.iblResources.isSplitSumReady(),
				.debugMode = gpuParams.debugOptions.iblDebugMode,
				.path = getIBLEnvironmentPath(),
				.sourceMode = m_lightingModule.iblResources.isSplitSumReady()
					              ? "split_sum"
					              : (getIBLEnvironmentLoaded() ? "equirect_fallback" : "flat_ambient"),
				.status = getIBLEnvironmentStatus(),
			};
			if ((m_reconstructionModule.history.frame.temporalFrameCounter % shaderio::LClusterStatsPeriod) == 0u)
			{
				m_lightingModule.lightResources.cacheClusterStats(frameIndex);
			}
			const GPUDrivenLightResources::Diagnostics lightDiagnostics = m_lightingModule.lightResources.getDiagnostics();
			m_runtimeStats.clusteredLightingDiagnostics = GPUDrivenClusteredLightingDiagnostics{
				.gridX = lightDiagnostics.clusterGridX,
				.gridY = lightDiagnostics.clusterGridY,
				.gridZ = lightDiagnostics.clusterGridZ,
				.clusterCount = lightDiagnostics.clusterCount,
				.maxLightsPerCluster = lightDiagnostics.maxLightsPerCluster,
				.activePointLights = lightDiagnostics.activePointLights,
				.activeSpotLights = lightDiagnostics.activeSpotLights,
				.maxPointLights = lightDiagnostics.maxPointLights,
				.maxSpotLights = lightDiagnostics.maxSpotLights,
				.maxOccupancy = lightDiagnostics.maxOccupancy,
				.overflowClusterCount = lightDiagnostics.overflowClusterCount,
				.appendedLightReferences = lightDiagnostics.appendedLightReferences,
				.clusterMemoryBytes = lightDiagnostics.clusterMemoryBytes,
				.lightMemoryBytes = lightDiagnostics.lightMemoryBytes,
				.enabled = gpuParams.debugOptions.enableClusteredLighting,
				.resourcesOwned = lightDiagnostics.initialized,
				.descriptorsReady = lightDiagnostics.lightingDescriptorsReady && lightDiagnostics.
				clusteredDescriptorsReady,
				.fallbackActive = !gpuParams.debugOptions.enableClusteredLighting || !lightDiagnostics.
				clusteredDescriptorsReady,
			};
			const uint64_t aoBytes = estimateImageBytes(m_screenSpaceModule.targets.phase7HalfExtent, 2u) * 2u;
			const uint64_t ssrBytes = estimateImageBytes(m_screenSpaceModule.targets.phase7HalfExtent, 8u) * 2u;
			m_runtimeStats.aoReflectionDiagnostics = GPUDrivenAOReflectionDiagnostics{
				.aoWidth = m_screenSpaceModule.targets.phase7HalfExtent.width,
				.aoHeight = m_screenSpaceModule.targets.phase7HalfExtent.height,
				.ssrWidth = m_screenSpaceModule.targets.phase7HalfExtent.width,
				.ssrHeight = m_screenSpaceModule.targets.phase7HalfExtent.height,
				.estimatedMemoryBytes = aoBytes + ssrBytes,
				.aoEnabled = gpuParams.debugOptions.enableAO,
				.aoReady = !m_screenSpaceModule.targets.aoDenoisedView.isNull() && !m_screenSpaceModule.gtaoPipelineHandle.isNull() && !
				m_screenSpaceModule.aoDenoisePipelineHandle.isNull(),
				.ssrEnabled = gpuParams.debugOptions.enableSSR,
				.ssrReady = !m_screenSpaceModule.targets.ssrDenoisedView.isNull() && !m_screenSpaceModule.ssrTracePipelineHandle.isNull() && !
				m_screenSpaceModule.ssrDenoisePipelineHandle.isNull(),
			};
			const uint32_t shadowAtlasTileSize = std::max(1u, m_shadowModule.shadowAtlasTileSize);
			const uint32_t shadowAtlasCapacity =
				(m_shadowModule.targets.shadowAtlasExtent.width / shadowAtlasTileSize) * (m_shadowModule.targets.shadowAtlasExtent.height / shadowAtlasTileSize);
			CSMShadowResources& shadowAtlasCsm = getCSMShadowResources();
			const bool shadowAtlasReady = !m_shadowModule.targets.shadowAtlasView.isNull() && !m_shadowModule.targets.shadowAtlasImage.isNull()
				&& !getCSMShadowPipelineHandle().isNull();
			const bool shadowAtlasHasScene = m_visibilityInputs.usePersistentCullingObjects
				&& m_sceneView.shadowPackedMeshes != nullptr
				&& m_sceneView.shadowPackedMeshCount > 0
				&& !m_sceneView.shadowPackedVertexBuffer.isNull()
				&& !m_sceneView.shadowPackedIndexBuffer.isNull();
			const uint32_t shadowAtlasExpectedTiles =
				gpuParams.debugOptions.enableShadowAtlas && shadowAtlasReady && shadowAtlasHasScene
					? std::min(shadowAtlasCsm.getCascadeCount(), shadowAtlasCapacity)
					: 0u;
			const std::string shadowAtlasStatus =
				!gpuParams.debugOptions.enableShadowAtlas
					? "Disabled; using CSM fallback"
					: (!shadowAtlasReady
						   ? "Enabled, but atlas image or CSM shadow pipeline is missing; using CSM fallback"
						   : (!shadowAtlasHasScene
							      ? "Enabled and allocated; no packed shadow casters this frame; using CSM fallback"
							      : "Rendering cascade tiles into GPUDriven shadow atlas; lighting still samples CSM fallback"));
			m_shadowModule.shadowAtlasAllocatedTiles = shadowAtlasExpectedTiles;
			m_runtimeStats.shadowAtlasDiagnostics = GPUDrivenShadowAtlasDiagnostics{
				.atlasWidth = m_shadowModule.targets.shadowAtlasExtent.width,
				.atlasHeight = m_shadowModule.targets.shadowAtlasExtent.height,
				.tileSize = shadowAtlasTileSize,
				.tileCapacity = shadowAtlasCapacity,
				.allocatedTiles = shadowAtlasExpectedTiles,
				.estimatedMemoryBytes = estimateImageBytes(m_shadowModule.targets.shadowAtlasExtent, 4u),
				.enabled = gpuParams.debugOptions.enableShadowAtlas,
				.ready = shadowAtlasReady,
				.fallbackToCSM = true,
				.status = shadowAtlasStatus,
			};
			if (m_visibilityInputs.usePersistentCullingObjects
				&& getGPUCullingObjectCount(frameIndex) == safeObjectCount && safeObjectCount > 0u)
			{
				m_runtimeStats.visibilityOwnership = GPUDrivenVisibilityOwnership::gpuOwned;
			}
			updateOwnershipDiagnostics(frameIndex, sceneRenderingSuspended, safeObjectCount);
		}
		if (params.cameraUniforms != nullptr)
		{
			m_reconstructionModule.history.frame.previousCameraUniforms = *params.cameraUniforms;
			m_reconstructionModule.history.frame.previousJitteredViewProjection = m_reconstructionModule.history.frame.temporalCameraUniforms.viewProjection;
			m_reconstructionModule.history.frame.previousCameraValid = true;
		}
		++m_reconstructionModule.history.frame.temporalFrameCounter;
		// Present cannot roll back an already submitted graph, including on exceptions.
		m_renderer.presentFrame();
		return frameSubmitted;
	}

	GltfUploadResult GPUDrivenRenderer::uploadGltfModel(const GltfModel& model, rhi::CommandBuffer& cmd)
	{
		beginSceneReplacement();
		GltfUploadResult result = m_renderer.uploadGltfModel(model, cmd);
		m_activeUploadResultStorage = result;
		rebuildGPUDrivenScene(model, m_activeUploadResultStorage, cmd);
		return result;
	}

	SceneUploadResult GPUDrivenRenderer::commitSceneUploadPlan(const SceneAsset& asset,
	                                                           const SceneUploadPlan& plan,
	                                                           rhi::CommandBuffer& cmd)
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.CommitSceneUploadPlan");
		beginSceneReplacement();
		SceneUploadResult result = m_renderer.commitSceneUploadPlan(asset, plan, cmd);
		m_activeUploadResultStorage = result;
		rebuildGPUDrivenScene(asset, plan, m_activeUploadResultStorage, cmd);
		m_runtimeIndex = std::make_shared<RuntimeSceneIndex>();
		m_runtimeIndex->bind(asset, plan);
		m_runtimeShadowIndices.resize(result.drawRecords.size());
		for (uint32_t i = 0; i < result.shadowPackedMeshes.size(); ++i)
		{
			const auto draw = result.shadowPackedMeshes[i].drawRecordIndex;
			if (draw < m_runtimeShadowIndices.size()) m_runtimeShadowIndices[draw].push_back(i);
		}
		m_runtimeMaterialDraws.resize(result.materials.size());
		for (uint32_t i = 0; i < result.drawRecords.size(); ++i)
		{
			const auto material = result.drawRecords[i].materialIndex;
			if (material < m_runtimeMaterialDraws.size()) m_runtimeMaterialDraws[material].push_back(i);
		}
		result.runtimeIndex = m_runtimeIndex;
		m_activeUploadResultStorage.runtimeIndex = m_runtimeIndex;
		result.runtimeTopology = m_sceneTopologyVersion;
		m_activeUploadResultStorage.runtimeTopology = result.runtimeTopology;
		return result;
	}

	void GPUDrivenRenderer::uploadGltfModelBatch(const GltfModel& model,
	                                             std::span<const uint32_t> textureIndices,
	                                             std::span<const uint32_t> materialIndices,
	                                             std::span<const uint32_t> meshIndices,
	                                             GltfUploadResult& ioResult,
	                                             rhi::CommandBuffer& cmd)
	{
		m_renderer.uploadGltfModelBatch(model, textureIndices, materialIndices, meshIndices, ioResult, cmd);
		m_activeUploadResultStorage = ioResult;
		rebuildGPUDrivenScene(model, m_activeUploadResultStorage, cmd);
	}

	void GPUDrivenRenderer::beginSceneReplacement()
	{
		// The meshlet and registry buffers are shared by every in-flight frame slot.
		// A replace upload must retire all readers before clearGPUDrivenScene destroys
		// or reuses those allocations. Explicit uploadGltfModelBatch remains append-only.
		m_renderer.waitForIdle();
		// A lazy RT build must never reuse the previous scene's instance ordering.
		m_rtSceneModule.shutdown(getRHIDevice());
		clearGPUDrivenScene();
		m_surfaceModule.hiZDepthPyramid.resize(m_renderer.getSceneExtent());
	}

	void GPUDrivenRenderer::destroyGltfResources(const GltfUploadResult& result)
	{
		clearGPUDrivenScene();
		m_activeUploadResultStorage = {};
		m_activeUploadResult = nullptr;
		m_renderer.destroyGltfResources(result);
	}

	void GPUDrivenRenderer::clearShadowPackedBufferMirrors()
	{
		m_shadowModule.shadowPackedVertexBufferRHI = {};
		m_shadowModule.shadowPackedIndexBufferRHI = {};
	}

	void GPUDrivenRenderer::updateMeshTransform(MeshHandle handle, const glm::mat4& transform)
	{
		const uint64_t meshKey = packMeshHandleKey(handle);
		if (const MeshRecord* previousMeshRecord = m_geometryModule.sceneMeshPool.tryGet(handle))
		{
			m_previousTransformByMeshHandle.try_emplace(meshKey, previousMeshRecord->transform);
		}
		m_renderer.updateMeshTransform(handle, transform);

		uint32_t drawIndex = 0;
		const bool hasDrawIndex = tryGetMeshDrawIndex(handle, drawIndex);
		const auto objectHandlesIt = m_objectHandlesByMeshHandle.find(meshKey);
		const auto objectHandleIt = m_objectHandleByMeshHandle.find(meshKey);

		const MeshRecord* meshRecord = m_geometryModule.sceneMeshPool.tryGet(handle);
		if (meshRecord == nullptr)
		{
			return;
		}
		advanceShadowContentVersion();

		const glm::vec4 boundsSphere(meshRecord->worldBoundsCenter, meshRecord->worldBoundsRadius);
		for (SceneUploadResult::SceneDrawRecord& drawRecord : m_sceneDrawRecords)
		{
			if (packMeshHandleKey(drawRecord.meshHandle) != meshKey)
			{
				continue;
			}
			drawRecord.worldTransform = transform;
			drawRecord.boundsSphere = boundsSphere;
		}
		if (m_activeUploadResult == &m_activeUploadResultStorage)
		{
			for (SceneUploadResult::SceneDrawRecord& drawRecord : m_activeUploadResultStorage.drawRecords)
			{
				if (packMeshHandleKey(drawRecord.meshHandle) == meshKey)
				{
					drawRecord.worldTransform = transform;
					drawRecord.boundsSphere = boundsSphere;
				}
			}
			for (ShadowPackedMesh& packedMesh : m_activeUploadResultStorage.shadowPackedMeshes)
			{
				if (packedMesh.meshIndex >= m_activeUploadResultStorage.meshes.size()
					|| m_activeUploadResultStorage.meshes[packedMesh.meshIndex] != handle)
				{
					continue;
				}
				updateShadowPackedMeshRuntimeState(packedMesh, transform, boundsSphere);
			}
		}
		if (objectHandlesIt == m_objectHandlesByMeshHandle.end() && objectHandleIt == m_objectHandleByMeshHandle.end())
		{
			refreshSceneView();
			return;
		}
		if (objectHandlesIt != m_objectHandlesByMeshHandle.end())
		{
			for (const GPUSceneObjectHandle objectHandle : objectHandlesIt->second)
			{
				m_sceneRegistry.updateTransform(objectHandle, transform, boundsSphere);
			}
		}
		else
		{
			m_sceneRegistry.updateTransform(objectHandleIt->second, transform, boundsSphere);
		}
		// [GPU-CULL-SPHERE] meshlet 模式下包围球变换已移至 GPU shader（shader.gpu_culling.slang
		// transformMeshletLocalBoundsSphere）。sceneRegistry.updateTransform 已更新
		// GPUSceneObject.worldMatrixRows，culling shader 会在每帧 dispatch 时实时变换。
		// m_geometryModule.meshletCullObjectsCpu 的 sphereCenterRadius 保留注册时快照（供调试 overlay 使用）。
		m_sceneUploadPending = true;
		if (!m_geometryModule.enableExperimentalMeshletPath)
		{
			bool markedDraws = false;
			for (uint32_t candidateDrawIndex = 0; candidateDrawIndex < static_cast<uint32_t>(m_meshHandleByDrawIndex.
				     size());
			     ++candidateDrawIndex)
			{
				if (packMeshHandleKey(m_meshHandleByDrawIndex[candidateDrawIndex]) == meshKey)
				{
					markPersistentDrawDirty(candidateDrawIndex);
					markedDraws = true;
				}
			}
			if (!markedDraws && hasDrawIndex)
			{
				markPersistentDrawDirty(drawIndex);
			}
		}
		else
		{
			m_persistentDrawDataDirty = true;
		}
		m_runtimeStats.pendingSceneUpdates = 1;
		refreshSceneView();

		// Register scene objects in Global Surface Atlas (FGI-070)
		if (isFlaxStyleDDGIRequested() && getDDGIConfig().enableGlobalSurfaceAtlas && !isRTGIEnabled())
		{
			rebuildSurfaceAtlasObjects();
		}
	}

	void GPUDrivenRenderer::waitForRuntimeSceneReaders()
	{
		if (!m_rtSceneModule.asManager.isValid()) return;
		auto& scheduler = m_renderer.m_runtime.frameScheduler;
		if (scheduler.isRecording()) throw std::logic_error("Cannot retire RT readers during frame recording");
		auto& queue = scheduler.queue();
		for (uint32_t slot = 0; slot < scheduler.frameCount(); ++slot) scheduler.waitForFrame(slot);
		if (m_runtimeRefitToken.isValid() && !queue.isComplete(m_runtimeRefitToken))
			queue.wait(m_runtimeRefitToken);
	}

	const char* GPUDrivenRenderer::applyRuntimeUpdate(SceneAsset& asset, const SceneUploadResult& binding,
	                                                RuntimeSceneUpdate changes)
	{
		const auto& live = m_activeUploadResultStorage;
		if (!m_runtimeIndex || binding.runtimeIndex.lock() != m_runtimeIndex ||
		    m_activeUploadResult != &live || !binding.runtimeTopology ||
		    binding.runtimeTopology != m_sceneTopologyVersion || binding.runtimeTopology != live.runtimeTopology)
			return "Stale runtime scene binding";
		if (m_renderer.m_runtime.frameScheduler.isRecording()) return "Runtime updates require a frame boundary";
		const auto patch = m_runtimeIndex->prepare(asset, changes);
		if (patch.poses.empty() && patch.materials.empty()) return nullptr;

		auto& accel = m_rtSceneModule.asManager;
		auto& db = m_rtSceneModule.geometryMaterialDB;
		const bool hybrid = m_useHybridGraph && accel.isValid();
		if (needsRayTracingScene() && getRHIDevice().getBackendInfo().type == rhi::BackendType::metal && !hybrid)
			return "Requested RT scene is not ready";
		if (hybrid && accel.getInstanceCount() != db.getInstanceCount())
			return "RT geometry and shading tables disagree";
		using ShadingPatch = GPUGeometryMaterialDB::Patch;
		std::unordered_map<uint32_t, ShadingPatch> rows;
		std::vector<AccelerationStructureManager::TransformPatch> refits;
		std::vector<std::pair<uint32_t, const glm::mat4*>> transforms;
		for (const auto& [node, pose] : patch.poses)
		{
			for (const auto instance : m_runtimeIndex->instances(node))
			{
				if (instance >= live.instanceToDrawRecord.size()) return "Invalid runtime instance";
				const auto draw = live.instanceToDrawRecord[instance];
				if (draw == UINT32_MAX) continue;
				if (draw >= live.drawRecords.size() || live.drawRecords[draw].instanceIndex != instance)
					return "Invalid runtime draw mapping";
				const auto& record = live.drawRecords[draw];
				if (record.worldTransform == pose.world) continue;
				uint32_t dense{};
				if (draw >= m_objectHandleByDrawRecord.size() ||
				    !m_sceneRegistry.tryGetDenseIndex(m_objectHandleByDrawRecord[draw], dense) ||
				    !m_geometryModule.sceneMeshPool.tryGet(record.meshHandle))
					return "Runtime transform has no live GPU scene object";
				transforms.emplace_back(instance, &pose.world);
				if (hybrid) rows[draw].transform = &pose.world;
			}
		}
		for (const auto& [slot, material] : patch.materials)
		{
			if (slot >= live.materials.size() || slot >= m_runtimeMaterialDraws.size() ||
			    !m_renderer.setRuntimeMaterialFactors(live.materials[slot], material.baseColor,
			                                          material.metallic, material.roughness,
			                                          material.emissive ? &*material.emissive : nullptr, true))
				return "Runtime material is unavailable or opacity changed";
			if (hybrid)
				for (const auto draw : m_runtimeMaterialDraws[slot])
				{
					auto& row = rows[draw];
					row.baseColor = &material.baseColor;
					row.metallic = material.metallic;
					row.roughness = material.roughness;
					row.emissive = material.emissive ? &*material.emissive : nullptr;
				}
		}

		if (!rows.empty())
		{
			std::vector<ShadingPatch> shading;
			shading.reserve(rows.size());
			for (auto& [draw, row] : rows)
			{
				row.instance = accel.instanceForDraw(draw);
				if (row.instance != db.instanceForDraw(draw)) return "Stale RT draw mapping";
				if (row.instance == UINT32_MAX) continue;
				shading.push_back(row);
				if (row.transform) refits.push_back({row.instance, *row.transform});
			}
			auto& queue = m_renderer.m_runtime.frameScheduler.queue();
			const auto busy = [&](rhi::SubmissionToken t) { return t.isValid() && !queue.isComplete(t); };
			if (busy(m_runtimeRefitToken) || !m_renderer.m_runtime.frameScheduler.allFramesComplete())
				return "RT scene readers pending; retry after waitForRuntimeSceneReaders";
			if (!db.patchInstances(getRHIDevice(), shading, [&] {
				if (refits.empty()) return true;
				bool encoded = false;
				m_runtimeRefitToken = m_renderer.m_runtime.uploadManager.execute([&](rhi::CommandBuffer& cmd) {
					encoded = accel.refitChanged(getRHIDevice(), cmd, refits);
				});
				return encoded;
			})) return "RT update failed: invalid transform, unavailable buffer or TLAS packing failure";
		}

		for (const auto& [instance, world] : transforms)
			updateInstanceTransform(instance, *world, true);
		if (!transforms.empty()) refreshSceneView();
		for (const auto& [slot, material] : patch.materials)
		{
			if (!m_renderer.setRuntimeMaterialFactors(live.materials[slot], material.baseColor,
			                                         material.metallic, material.roughness,
			                                          material.emissive ? &*material.emissive : nullptr, false))
				throw std::logic_error("Runtime material invalidated during publication");
			for (const auto draw : m_runtimeMaterialDraws[slot]) markRuntimeDrawDirty(draw);
		}
		m_runtimeIndex->publish(asset, patch);
		if (!patch.materials.empty() || !transforms.empty())
		{
			m_reconstructionModule.history.frame.reference.restartedThisFrame = true;
			if (hybrid) m_reconstructionModule.history.resetDenoise();
			if (!patch.materials.empty()) m_reconstructionModule.history.resetTAA();
		}
		return nullptr;
	}

	void GPUDrivenRenderer::updateSceneInstanceTransform(uint32_t instanceIndex, const glm::mat4& transform)
	{
		updateInstanceTransform(instanceIndex, transform, false);
	}

	void GPUDrivenRenderer::markRuntimeDrawDirty(uint32_t draw)
	{
		if (draw < m_drawIndicesByDrawRecord.size() && !m_drawIndicesByDrawRecord[draw].empty())
		{
			for (const auto index : m_drawIndicesByDrawRecord[draw]) markPersistentDrawDirty(index);
		}
		else if (draw < m_drawIndexByDrawRecord.size() && m_drawIndexByDrawRecord[draw] != UINT32_MAX)
			markPersistentDrawDirty(m_drawIndexByDrawRecord[draw]);
	}

	void GPUDrivenRenderer::updateInstanceTransform(uint32_t instanceIndex, const glm::mat4& transform, bool batch)
	{
		if (m_activeUploadResult != &m_activeUploadResultStorage
			|| instanceIndex >= m_activeUploadResultStorage.instanceToDrawRecord.size())
		{
			return;
		}

		const uint32_t drawRecordIndex = m_activeUploadResultStorage.instanceToDrawRecord[instanceIndex];
		if (drawRecordIndex == UINT32_MAX || drawRecordIndex >= m_activeUploadResultStorage.drawRecords.size())
		{
			return;
		}

		SceneUploadResult::SceneDrawRecord& drawRecord =
			m_activeUploadResultStorage.drawRecords[drawRecordIndex];
		const MeshHandle meshHandle = drawRecord.meshHandle;
		if (meshHandle.isNull())
		{
			return;
		}

		const MeshRecord* meshRecord = m_geometryModule.sceneMeshPool.tryGet(meshHandle);
		if (meshRecord == nullptr)
		{
			return;
		}
		advanceShadowContentVersion();

		if (drawRecordIndex >= m_reconstructionModule.history.transforms.size())
		{
			m_reconstructionModule.history.transforms.resize(drawRecordIndex + 1u);
			m_reconstructionModule.history.transforms[drawRecordIndex] =
				makeSubmittedTransformHistory(drawRecord.worldTransform);
		}
		SubmittedTransformHistory& transformHistory = m_reconstructionModule.history.transforms[drawRecordIndex];
		updateSubmittedTransformHistory(transformHistory, transform);

		const glm::vec4 boundsSphere = computeTransformedBoundsSphere(*meshRecord, transform);
		drawRecord.worldTransform = transformHistory.currentWorldTransform;
		drawRecord.boundsSphere = boundsSphere;
		if (drawRecordIndex < m_sceneDrawRecords.size())
		{
			m_sceneDrawRecords[drawRecordIndex].worldTransform = transformHistory.currentWorldTransform;
			m_sceneDrawRecords[drawRecordIndex].boundsSphere = boundsSphere;
		}
		const auto updateShadow = [&](ShadowPackedMesh& packed) {
			updateShadowPackedMeshRuntimeState(packed, transformHistory.currentWorldTransform,
			                                  transformHistory.previousWorldTransform, boundsSphere);
		};
		if (m_runtimeIndex && m_activeUploadResultStorage.runtimeTopology == m_sceneTopologyVersion &&
		    drawRecordIndex < m_runtimeShadowIndices.size())
		{
			for (auto i : m_runtimeShadowIndices[drawRecordIndex])
				updateShadow(m_activeUploadResultStorage.shadowPackedMeshes[i]);
			m_runtimeChangedDraws.push_back(drawRecordIndex);
		}
		else
		{
			for (auto& packed : m_activeUploadResultStorage.shadowPackedMeshes)
				if (packed.drawRecordIndex == drawRecordIndex) updateShadow(packed);
		}

		const GPUSceneObjectHandle objectHandle =
			drawRecordIndex < m_objectHandleByDrawRecord.size()
				? m_objectHandleByDrawRecord[drawRecordIndex]
				: kNullGPUSceneObjectHandle;
		const bool registryUpdated = !objectHandle.isNull()
			&& m_sceneRegistry.updateTransform(
				objectHandle, transformHistory.currentWorldTransform, boundsSphere);

		markRuntimeDrawDirty(drawRecordIndex);
		m_sceneUploadPending = m_sceneUploadPending || registryUpdated;
		m_runtimeStats.pendingSceneUpdates = m_sceneUploadPending ? 1u : 0u;
		if (!batch) refreshSceneView();
	}

	bool GPUDrivenRenderer::removeSceneInstance(uint32_t instanceIndex)
	{
		if (m_activeUploadResult != &m_activeUploadResultStorage
			|| instanceIndex >= m_activeUploadResultStorage.instanceToDrawRecord.size())
		{
			return false;
		}

		const uint32_t drawRecordIndex = m_activeUploadResultStorage.instanceToDrawRecord[instanceIndex];
		if (drawRecordIndex == UINT32_MAX
			|| drawRecordIndex >= m_activeUploadResultStorage.drawRecords.size()
			|| drawRecordIndex >= m_objectHandleByDrawRecord.size()
			|| drawRecordIndex >= m_drawIndicesByDrawRecord.size())
		{
			return false;
		}

		const GPUSceneObjectHandle objectHandle = m_objectHandleByDrawRecord[drawRecordIndex];
		const std::vector<uint32_t>& drawIndices = m_drawIndicesByDrawRecord[drawRecordIndex];
		// Single-object removal currently has an exact topology-preserving implementation
		// only for the per-instance meshlet stream. Refuse before mutating the registry on
		// object-level/mixed streams; callers can replace the scene to rebuild topology.
		if (objectHandle.isNull() || !m_geometryModule.enableExperimentalMeshletPath || drawIndices.empty())
		{
			return false;
		}
		for (const uint32_t drawIndex : drawIndices)
		{
			if (drawIndex >= m_geometryModule.meshletDataCpu.size()
				|| drawIndex >= m_geometryModule.meshletCullObjectsCpu.size()
				|| drawIndex >= m_drawIdentityByDrawIndex.size())
			{
				return false;
			}
		}

		const MeshHandle removedMeshHandle =
			m_activeUploadResultStorage.drawRecords[drawRecordIndex].meshHandle;
		const uint64_t removedMeshKey = packMeshHandleKey(removedMeshHandle);
		const GPUSceneRemoveResult removeResult = m_sceneRegistry.removeObject(objectHandle);
		if (!removeResult.removed)
		{
			return false;
		}
		if (!applySceneObjectDenseRemap(removeResult))
		{
			// Registry compaction already happened, but the raster identity graph could not
			// prove a complete remap. Retire the shared buffers and fail closed rather than
			// submit a stale dense index.
			m_renderer.waitForIdle();
			clearGPUDrivenScene();
			m_activeUploadResultStorage = {};
			return false;
		}

		const auto eraseDrawIndex = [](std::vector<uint32_t>& indices, uint32_t drawIndex)
		{
			indices.erase(std::remove(indices.begin(), indices.end(), drawIndex), indices.end());
		};
		for (const uint32_t drawIndex : drawIndices)
		{
			m_geometryModule.meshletDataCpu[drawIndex].objectIndex = UINT32_MAX;
			m_geometryModule.meshletCullObjectsCpu[drawIndex] = {};
			m_drawIdentityByDrawIndex[drawIndex] = {};
			if (drawIndex < m_meshHandleByDrawIndex.size())
			{
				m_meshHandleByDrawIndex[drawIndex] = kNullMeshHandle;
			}
			if (drawIndex < m_persistentDrawData.size())
			{
				m_persistentDrawData[drawIndex] = {};
				markPersistentDrawDirty(drawIndex);
			}
			m_previousTransformByDrawIndex.erase(drawIndex);
			eraseDrawIndex(m_opaqueDrawIndices, drawIndex);
			eraseDrawIndex(m_alphaTestDrawIndices, drawIndex);
			eraseDrawIndex(m_transparentDrawIndices, drawIndex);
		}

		m_drawIndicesByDrawRecord[drawRecordIndex].clear();
		if (drawRecordIndex < m_drawIndexByDrawRecord.size())
		{
			m_drawIndexByDrawRecord[drawRecordIndex] = UINT32_MAX;
		}
		m_objectHandleByDrawRecord[drawRecordIndex] = kNullGPUSceneObjectHandle;
		if (drawRecordIndex < m_reconstructionModule.history.transforms.size())
		{
			m_reconstructionModule.history.transforms[drawRecordIndex] = {};
		}
		if (drawRecordIndex < m_sceneDrawRecords.size())
		{
			m_sceneDrawRecords[drawRecordIndex] = {};
		}
		m_activeUploadResultStorage.drawRecords[drawRecordIndex] = {};
		for (uint32_t& mappedDrawRecord : m_activeUploadResultStorage.instanceToDrawRecord)
		{
			if (mappedDrawRecord == drawRecordIndex)
			{
				mappedDrawRecord = UINT32_MAX;
			}
		}
		for (uint32_t& mappedDrawRecord : m_activeUploadResultStorage.drawCommandToDrawRecord)
		{
			if (mappedDrawRecord == drawRecordIndex)
			{
				mappedDrawRecord = UINT32_MAX;
			}
		}

		const auto eraseDrawRecordIndex = [drawRecordIndex](std::vector<size_t>& indices)
		{
			indices.erase(
				std::remove(indices.begin(), indices.end(), static_cast<size_t>(drawRecordIndex)),
				indices.end());
		};
		eraseDrawRecordIndex(m_activeUploadResultStorage.opaqueDrawIndices);
		eraseDrawRecordIndex(m_activeUploadResultStorage.alphaTestDrawIndices);
		eraseDrawRecordIndex(m_activeUploadResultStorage.shadowCasterDrawIndices);
		for (size_t transparentIndex = 0;
		     transparentIndex < m_activeUploadResultStorage.transparentDrawIndices.size();)
		{
			if (m_activeUploadResultStorage.transparentDrawIndices[transparentIndex] != drawRecordIndex)
			{
				++transparentIndex;
				continue;
			}
			m_activeUploadResultStorage.transparentDrawIndices.erase(
				m_activeUploadResultStorage.transparentDrawIndices.begin()
				+ static_cast<std::ptrdiff_t>(transparentIndex));
			if (transparentIndex < m_activeUploadResultStorage.transparentDrawDistances.size())
			{
				m_activeUploadResultStorage.transparentDrawDistances.erase(
					m_activeUploadResultStorage.transparentDrawDistances.begin()
					+ static_cast<std::ptrdiff_t>(transparentIndex));
			}
		}
		m_activeUploadResultStorage.shadowPackedMeshes.erase(
			std::remove_if(
				m_activeUploadResultStorage.shadowPackedMeshes.begin(),
				m_activeUploadResultStorage.shadowPackedMeshes.end(),
				[drawRecordIndex](const ShadowPackedMesh& packedMesh)
				{
					return packedMesh.drawRecordIndex == drawRecordIndex;
				}),
			m_activeUploadResultStorage.shadowPackedMeshes.end());

		auto objectHandlesIt = m_objectHandlesByMeshHandle.find(removedMeshKey);
		if (objectHandlesIt != m_objectHandlesByMeshHandle.end())
		{
			auto& objectHandles = objectHandlesIt->second;
			objectHandles.erase(
				std::remove(objectHandles.begin(), objectHandles.end(), objectHandle),
				objectHandles.end());
			if (objectHandles.empty())
			{
				m_objectHandlesByMeshHandle.erase(objectHandlesIt);
			}
		}
		auto primaryObjectIt = m_objectHandleByMeshHandle.find(removedMeshKey);
		if (primaryObjectIt != m_objectHandleByMeshHandle.end() && primaryObjectIt->second == objectHandle)
		{
			const auto remainingHandlesIt = m_objectHandlesByMeshHandle.find(removedMeshKey);
			if (remainingHandlesIt != m_objectHandlesByMeshHandle.end() && !remainingHandlesIt->second.empty())
			{
				primaryObjectIt->second = remainingHandlesIt->second.front();
			}
			else
			{
				m_objectHandleByMeshHandle.erase(primaryObjectIt);
			}
		}

		uint32_t replacementDrawIndex = UINT32_MAX;
		for (uint32_t candidateDrawIndex = 0;
		     candidateDrawIndex < static_cast<uint32_t>(m_meshHandleByDrawIndex.size());
		     ++candidateDrawIndex)
		{
			if (!m_meshHandleByDrawIndex[candidateDrawIndex].isNull()
				&& packMeshHandleKey(m_meshHandleByDrawIndex[candidateDrawIndex]) == removedMeshKey)
			{
				replacementDrawIndex = candidateDrawIndex;
				break;
			}
		}
		if (replacementDrawIndex == UINT32_MAX)
		{
			m_drawIndexByMeshHandle.erase(removedMeshKey);
			m_previousTransformByMeshHandle.erase(removedMeshKey);
		}
		else
		{
			m_drawIndexByMeshHandle[removedMeshKey] = replacementDrawIndex;
		}

		markMeshletMetadataForFullRewrite();
		m_sceneUploadPending = m_sceneRegistry.isDirty();
		m_persistentDrawDataDirty = true;
		advanceSceneTopologyVersion();
		m_runtimeStats.pendingSceneUpdates = m_sceneUploadPending ? 1u : 0u;
		refreshSceneView();
		return true;
	}

	void GPUDrivenRenderer::syncActiveSceneRuntimeState(SceneUploadResult& ioResult) const
	{
		if (m_activeUploadResult != &m_activeUploadResultStorage
			|| ioResult.meshes.size() != m_activeUploadResultStorage.meshes.size())
		{
			return;
		}

		for (size_t meshIndex = 0; meshIndex < ioResult.meshes.size(); ++meshIndex)
		{
			if (ioResult.meshes[meshIndex] != m_activeUploadResultStorage.meshes[meshIndex])
			{
				return;
			}
		}

		// CPU metadata only. The GPU-driven scene view already points at the active
		// storage; RenderDevice copies this snapshot into the current shadow frame-slot
		// buffers only after that slot's fence has been waited.
		ioResult.drawRecords = m_activeUploadResultStorage.drawRecords;
		ioResult.instanceToDrawRecord = m_activeUploadResultStorage.instanceToDrawRecord;
		ioResult.drawCommandToDrawRecord = m_activeUploadResultStorage.drawCommandToDrawRecord;
		ioResult.opaqueDrawIndices = m_activeUploadResultStorage.opaqueDrawIndices;
		ioResult.alphaTestDrawIndices = m_activeUploadResultStorage.alphaTestDrawIndices;
		ioResult.transparentDrawIndices = m_activeUploadResultStorage.transparentDrawIndices;
		ioResult.shadowCasterDrawIndices = m_activeUploadResultStorage.shadowCasterDrawIndices;
		ioResult.transparentDrawDistances = m_activeUploadResultStorage.transparentDrawDistances;
		ioResult.shadowPackedMeshes = m_activeUploadResultStorage.shadowPackedMeshes;
	}

	bool GPUDrivenRenderer::tryGetMeshDrawIndex(MeshHandle handle, uint32_t& outDrawIndex) const
	{
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		if (m_sceneTransactionRendererStateLease != nullptr)
		{
			const auto& handles =
				m_sceneTransactionRendererStateLease->upload.drawMeshHandles;
			const auto found = std::find(handles.begin(), handles.end(), handle);
			if (found == handles.end()) return false;
			outDrawIndex = static_cast<uint32_t>(
				std::distance(handles.begin(), found));
			return true;
		}
#endif
		const auto it = m_drawIndexByMeshHandle.find(packMeshHandleKey(handle));
		if (it == m_drawIndexByMeshHandle.end())
		{
			return false;
		}
		outDrawIndex = it->second;
		return true;
	}

	bool GPUDrivenRenderer::tryGetMeshHandleForDrawIndex(uint32_t drawIndex, MeshHandle& outHandle) const
	{
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		if (m_sceneTransactionRendererStateLease != nullptr)
		{
			const auto& handles =
				m_sceneTransactionRendererStateLease->upload.drawMeshHandles;
			if (drawIndex >= handles.size()) return false;
			outHandle = handles[drawIndex];
			return !outHandle.isNull();
		}
#endif
		if (drawIndex >= m_meshHandleByDrawIndex.size())
		{
			return false;
		}
		outHandle = m_meshHandleByDrawIndex[drawIndex];
		return !outHandle.isNull();
	}

	std::span<const uint32_t> GPUDrivenRenderer::getOpaqueDrawIndices() const
	{
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		if (m_sceneTransactionRendererStateLease != nullptr)
		{
			return m_sceneTransactionRendererStateLease->opaqueDrawIndices;
		}
#endif
		return m_opaqueDrawIndices;
	}

	std::span<const uint32_t> GPUDrivenRenderer::getAlphaTestDrawIndices() const
	{
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		if (m_sceneTransactionRendererStateLease != nullptr)
		{
			return m_sceneTransactionRendererStateLease->alphaTestDrawIndices;
		}
#endif
		return m_alphaTestDrawIndices;
	}

	std::span<const uint32_t> GPUDrivenRenderer::getTransparentDrawIndices() const
	{
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		if (m_sceneTransactionRendererStateLease != nullptr)
		{
			return m_sceneTransactionRendererStateLease->transparentDrawIndices;
		}
#endif
		return m_transparentDrawIndices;
	}

	bool GPUDrivenRenderer::hasActiveSceneTransactionState() const noexcept
	{
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		return m_sceneTransactionRendererStateLease != nullptr;
#else
		return false;
#endif
	}

	std::span<const SceneUploadResult::SceneDrawRecord>
	GPUDrivenRenderer::getActiveSceneTransactionDrawRecords() const noexcept
	{
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		if (m_sceneTransactionRendererStateLease != nullptr)
		{
			return m_sceneTransactionRendererStateLease->upload.drawRecords;
		}
#endif
		return {};
	}

	const MeshRecord *GPUDrivenRenderer::tryGetActiveSceneTransactionMesh(
		MeshHandle handle) const noexcept
	{
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		if (m_sceneTransactionRendererStateLease == nullptr || handle.isNull())
		{
			return nullptr;
		}
		const auto &resources = m_sceneTransactionRendererStateLease->deviceResources;
		if (resources == nullptr)
		{
			return nullptr;
		}
		const auto found = resources->meshIndexByHandle.find(packMeshHandleKey(handle));
		if (found != resources->meshIndexByHandle.end() &&
			found->second < resources->meshes.size())
		{
			return &resources->meshes[found->second].record;
		}
#else
		(void)handle;
#endif
		return nullptr;
	}

	std::span<const shaderio::DrawUniforms>
	GPUDrivenRenderer::getActivePersistentDrawUniforms() const noexcept
	{
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		if (m_sceneTransactionRendererStateLease != nullptr)
		{
			return m_persistentDrawData;
		}
#endif
		return {};
	}

	GPUGeometryMaterialDB::MaterialResolve GPUDrivenRenderer::resolveRTMaterialForDraw(
		const SceneUploadResult::SceneDrawRecord& drawRecord, const MeshRecord& mesh,
		const SceneUploadResult* upload) const
	{
		GPUGeometryMaterialDB::MaterialResolve out{};
		if (!drawRecord.materialHandle.isNull())
		{
			const RenderDevice::MaterialTextureIndices mat =
				m_renderer.getMaterialTextureIndices(drawRecord.materialHandle, upload);
			out.baseColorFactor = m_renderer.getMaterialBaseColorFactor(drawRecord.materialHandle);
			out.emissiveFactor = glm::vec4(mat.emissiveFactor, 0.0f);
			out.metallicFactor = mat.metallicFactor;
			out.roughnessFactor = mat.roughnessFactor;
			out.normalScale = mat.normalScale;
			out.occlusionStrength = mat.occlusionStrength;
			out.alphaCutoff = mat.alphaCutoff;
			out.alphaMode = mat.alphaMode;
			out.materialWorkflow = mesh.materialWorkflow;
			out.baseColorTextureIndex = mat.baseColor;
			out.normalTextureIndex = mat.normal;
			out.metallicRoughnessTextureIndex = mat.metallicRoughness;
			out.occlusionTextureIndex = mat.occlusion;
			out.emissiveTextureIndex = mat.emissive;
		}
		else
		{
			out.baseColorFactor = mesh.baseColorFactor;
			out.emissiveFactor = mesh.emissiveFactor;
			out.metallicFactor = mesh.metallicFactor;
			out.roughnessFactor = mesh.roughnessFactor;
			out.normalScale = mesh.normalScale;
			out.occlusionStrength = mesh.occlusionStrength;
			out.alphaCutoff = mesh.alphaCutoff;
			out.alphaMode = mesh.alphaMode;
			out.materialWorkflow = mesh.materialWorkflow;
			out.baseColorTextureIndex = mesh.baseColorTextureIndex;
			out.normalTextureIndex = mesh.normalTextureIndex;
			out.metallicRoughnessTextureIndex = mesh.metallicRoughnessTextureIndex;
			out.occlusionTextureIndex = mesh.occlusionTextureIndex;
			out.emissiveTextureIndex = mesh.emissiveTextureIndex;
		}
		return out;
	}

	bool GPUDrivenRenderer::rebuildRayTracingScene(const SceneUploadResult& upload,
	                                               bool isSceneTransaction, const char* logTag)
	{
		if (!needsRayTracingScene())
		{
			return false;
		}
		// Scene-transaction uploads own a private texture table whose bindless indices
		// start at 0, so the packed material records must resolve against that list.
		std::vector<rhi::TextureViewHandle> txTextureViews;
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		if (isSceneTransaction && m_sceneTransactionRendererStateLease != nullptr
			&& m_sceneTransactionRendererStateLease->deviceResources != nullptr)
		{
			const auto& txTextures = m_sceneTransactionRendererStateLease->deviceResources->textures;
			std::unordered_map<uint64_t, rhi::TextureViewHandle> viewByHandle;
			viewByHandle.reserve(txTextures.size());
			for (const auto& entry : txTextures)
			{
				const uint64_t key = (static_cast<uint64_t>(entry.handle.generation) << 32u)
					| static_cast<uint64_t>(entry.handle.index);
				viewByHandle.emplace(key, entry.record.cold.ownedTextureView);
			}
			txTextureViews.resize(upload.textures.size());
			for (size_t i = 0; i < upload.textures.size(); ++i)
			{
				const TextureHandle h = upload.textures[i];
				const uint64_t key = (static_cast<uint64_t>(h.generation) << 32u)
					| static_cast<uint64_t>(h.index);
				if (const auto it = viewByHandle.find(key); it != viewByHandle.end())
				{
					txTextureViews[i] = it->second;
				}
			}
		}

#endif
		const SceneUploadResult* uploadRef = isSceneTransaction ? &upload : m_activeUploadResult;
		const std::function<const MeshRecord*(MeshHandle)> meshLookup =
			[this, isSceneTransaction](MeshHandle h) -> const MeshRecord*
		{
			return isSceneTransaction ? tryGetActiveSceneTransactionMesh(h)
			                          : getMeshPool().tryGet(h);
		};
		const std::function<GPUGeometryMaterialDB::MaterialResolve(
			const SceneUploadResult::SceneDrawRecord&, const MeshRecord&)> materialLookup =
			[this, uploadRef](const SceneUploadResult::SceneDrawRecord& rec,
			                  const MeshRecord& mesh) -> GPUGeometryMaterialDB::MaterialResolve
		{
			return resolveRTMaterialForDraw(rec, mesh, uploadRef);
		};
		const std::function<void(std::function<void(rhi::CommandBuffer&)>)> executeUpload =
			[this](std::function<void(rhi::CommandBuffer&)> fn) { executeUploadCommand(std::move(fn)); };

		const bool rtBuilt = m_rtSceneModule.rebuild(getRHIDevice(), executeUpload, upload.drawRecords,
			meshLookup, materialLookup, getMeshPool().getSharedVertexBufferRHIHandle(),
			getMeshPool().getSharedIndexBufferRHIHandle(), std::span<const rhi::TextureViewHandle>(txTextureViews));
		LOGI("[SceneRT] %s rebuilt=%d tlasID=%llu draws=%zu", logTag, rtBuilt ? 1 : 0,
		     static_cast<unsigned long long>(m_rtSceneModule.asManager.getTlasGpuId(getRHIDevice())),
		     upload.drawRecords.size());
		return rtBuilt;
	}


	void GPUDrivenRenderer::rebuildGPUDrivenScene(const GltfModel& model, const GltfUploadResult& uploadResult,
	                                              rhi::CommandBuffer& cmd)
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.RebuildGltfScene");
		m_activeUploadResult = &uploadResult;

		bool appendedObjects = false;
		bool appendedMeshlets = false;

		for (size_t meshIndex = 0; meshIndex < uploadResult.meshes.size() && meshIndex < model.meshes.size(); ++
		     meshIndex)
		{
			const MeshHandle meshHandle = uploadResult.meshes[meshIndex];
			const uint64_t meshKey = packMeshHandleKey(meshHandle);
			if (m_objectHandleByMeshHandle.find(meshKey) != m_objectHandleByMeshHandle.end())
			{
				continue;
			}

			const MeshRecord* meshRecord = m_geometryModule.sceneMeshPool.tryGet(meshHandle);
			if (meshRecord == nullptr)
			{
				continue;
			}

			GPUSceneRegistrationDesc desc{};
			desc.meshHandle = meshHandle;
			desc.meshIndex = static_cast<uint32_t>(meshIndex);
			desc.materialIndex = meshRecord->materialIndex >= 0
				                     ? static_cast<uint32_t>(meshRecord->materialIndex)
				                     : UINT32_MAX;
			desc.transform = meshRecord->transform;
			desc.boundsSphere = glm::vec4(meshRecord->worldBoundsCenter, meshRecord->worldBoundsRadius);
			desc.flags = buildGPUDrivenFlags(*meshRecord);
			desc.indexCount = meshRecord->indexCount;
			desc.firstIndex = meshRecord->firstIndex;
			desc.vertexOffset = meshRecord->vertexOffset;

			const uint32_t objectDrawIndex = m_sceneRegistry.getObjectCount();
			const GPUSceneObjectHandle objectHandle = m_sceneRegistry.registerObject(desc);
			m_objectHandleByMeshHandle[meshKey] = objectHandle;
			appendedObjects = true;

			if (m_geometryModule.enableExperimentalMeshletPath)
			{
				MeshletConversionResult meshlets = MeshletConverter::convert(model.meshes[meshIndex]);
				const uint32_t baseMeshletIndex = static_cast<uint32_t>(m_geometryModule.meshletDataCpu.size());
				const uint32_t baseIndexOffset = static_cast<uint32_t>(m_geometryModule.meshletIndicesCpu.size());
				const uint32_t flags = buildMeshletGPUDrivenFlags(*meshRecord);
				for (uint32_t localMeshletIndex = 0; localMeshletIndex < static_cast<uint32_t>(meshlets.meshlets.size())
				     ;
				     ++localMeshletIndex)
				{
					shaderio::Meshlet& meshlet = meshlets.meshlets[localMeshletIndex];
					meshlet.materialIndex = desc.materialIndex;
					meshlet.objectIndex = objectDrawIndex;
					meshlet.flags = flags;
					meshlet.localIndex = localMeshletIndex;
					meshlet.indexOffset += baseIndexOffset;
				}
				if (!meshlets.meshlets.empty())
				{
					m_drawIndexByMeshHandle.emplace(meshKey, baseMeshletIndex);
					m_geometryModule.meshletDataCpu.insert(m_geometryModule.meshletDataCpu.end(), meshlets.meshlets.begin(), meshlets.meshlets.end());
					appendedMeshlets = true;
					if (m_meshHandleByDrawIndex.size() < m_geometryModule.meshletDataCpu.size())
					{
						m_meshHandleByDrawIndex.resize(m_geometryModule.meshletDataCpu.size(), kNullMeshHandle);
					}
					for (uint32_t localMeshletIndex = 0; localMeshletIndex < static_cast<uint32_t>(meshlets.meshlets.
						     size());
					     ++localMeshletIndex)
					{
						const shaderio::Meshlet& meshlet = meshlets.meshlets[localMeshletIndex];
						const uint32_t drawIndex = baseMeshletIndex + localMeshletIndex;
						m_meshHandleByDrawIndex[drawIndex] = meshHandle;
						bindPersistentDrawIdentity(drawIndex, UINT32_MAX, objectHandle, objectDrawIndex);
						if (meshRecord->alphaMode == shaderio::LAlphaBlend)
						{
							m_transparentDrawIndices.push_back(drawIndex);
						}
						else if (meshRecord->alphaMode == shaderio::LAlphaMask)
						{
							m_alphaTestDrawIndices.push_back(drawIndex);
						}
						else
						{
							m_opaqueDrawIndices.push_back(drawIndex);
						}

						if (std::getenv("MGIP_MESHLET_TRACE") != nullptr
						    && m_geometryModule.meshletCullObjectsCpu.size() < 4u)
						{
							LOGI("[MeshletTrace] draw=%u indexCount=%u firstIndex=%u vertexOffset=%d "
							     "sphere=(%.2f,%.2f,%.2f) r=%.2f alphaMode=%d",
							     drawIndex, meshlet.indexCount, meshlet.indexOffset, meshRecord->vertexOffset,
							     meshlet.boundsSphere.x, meshlet.boundsSphere.y, meshlet.boundsSphere.z,
							     meshlet.boundsSphere.w, meshRecord->alphaMode);
						}
						m_geometryModule.meshletCullObjectsCpu.push_back(shaderio::GPUCullObject{
							.sphereCenterRadius = transformBoundsSphere(meshRecord->transform, meshlet.boundsSphere),
							.indexCount = meshlet.indexCount,
							.firstIndex = meshlet.indexOffset,
							.vertexOffset = meshRecord->vertexOffset,
							.flags = flags,
						});
					}
				}
				if (!meshlets.packedIndices.empty())
				{
					m_geometryModule.meshletIndicesCpu.insert(m_geometryModule.meshletIndicesCpu.end(), meshlets.packedIndices.begin(),
					                           meshlets.packedIndices.end());
				}
				m_runtimeStats.meshletTriangleCount += meshlets.triangleCount;
				if (!meshlets.meshlets.empty())
				{
					continue;
				}
			}

			m_drawIndexByMeshHandle[meshKey] = objectDrawIndex;
			if (objectDrawIndex >= m_meshHandleByDrawIndex.size())
			{
				m_meshHandleByDrawIndex.resize(objectDrawIndex + 1u, kNullMeshHandle);
			}
			m_meshHandleByDrawIndex[objectDrawIndex] = meshHandle;
			bindPersistentDrawIdentity(objectDrawIndex, UINT32_MAX, objectHandle, objectDrawIndex);
			if (meshRecord->alphaMode == shaderio::LAlphaBlend)
			{
				m_transparentDrawIndices.push_back(objectDrawIndex);
			}
			else if (meshRecord->alphaMode == shaderio::LAlphaMask)
			{
				m_alphaTestDrawIndices.push_back(objectDrawIndex);
			}
			else
			{
				m_opaqueDrawIndices.push_back(objectDrawIndex);
			}
		}

		if (appendedObjects)
		{
			advanceSceneTopologyVersion();
			recordSceneUpload(cmd);
		}
		if (m_geometryModule.enableExperimentalMeshletPath && appendedMeshlets)
		{
			m_geometryModule.meshletUploadDirty = true;
		}
		m_sceneUploadPending = false;
		m_persistentDrawDataDirty = true;
		m_dirtyPersistentDrawIndices.clear();
		m_runtimeStats.sceneUploadCount += 1;
		m_runtimeStats.pendingSceneUpdates = 0;
		m_runtimeStats.objectCount = m_sceneRegistry.getObjectCount();
		m_runtimeStats.meshletCount = m_geometryModule.enableExperimentalMeshletPath ? m_geometryModule.meshletBuffer.getMeshletCount() : 0u;
		refreshSceneView();
	}

	void GPUDrivenRenderer::appendSceneObjectDraw(uint64_t meshKey, MeshHandle meshHandle, uint32_t drawIndex,
	                                              SceneDrawBucket bucket)
	{
		m_drawIndexByMeshHandle[meshKey] = drawIndex;
		if (drawIndex >= m_meshHandleByDrawIndex.size())
		{
			m_meshHandleByDrawIndex.resize(drawIndex + 1u, kNullMeshHandle);
		}
		m_meshHandleByDrawIndex[drawIndex] = meshHandle;

		switch (bucket)
		{
		case SceneDrawBucket::Transparent:
			m_transparentDrawIndices.push_back(drawIndex);
			break;
		case SceneDrawBucket::AlphaMask:
			m_alphaTestDrawIndices.push_back(drawIndex);
			break;
		case SceneDrawBucket::Opaque:
		default:
			m_opaqueDrawIndices.push_back(drawIndex);
			break;
		}
	}

	void GPUDrivenRenderer::bindPersistentDrawIdentity(
		uint32_t drawIndex,
		uint32_t drawRecordIndex,
		GPUSceneObjectHandle registryObjectHandle,
		uint32_t sceneObjectIndex)
	{
		if (drawIndex >= m_drawIdentityByDrawIndex.size())
		{
			m_drawIdentityByDrawIndex.resize(drawIndex + 1u);
		}
		m_drawIdentityByDrawIndex[drawIndex] = PersistentDrawIdentity{
			.drawRecordIndex = drawRecordIndex,
			.registryObjectHandle = registryObjectHandle,
			.sceneObjectIndex = sceneObjectIndex,
		};

		if (drawRecordIndex == UINT32_MAX)
		{
			return;
		}
		if (drawRecordIndex >= m_drawIndicesByDrawRecord.size())
		{
			m_drawIndicesByDrawRecord.resize(drawRecordIndex + 1u);
		}
		m_drawIndicesByDrawRecord[drawRecordIndex].push_back(drawIndex);
		if (drawRecordIndex >= m_drawIndexByDrawRecord.size())
		{
			m_drawIndexByDrawRecord.resize(drawRecordIndex + 1u, UINT32_MAX);
		}
		if (m_drawIndexByDrawRecord[drawRecordIndex] == UINT32_MAX)
		{
			m_drawIndexByDrawRecord[drawRecordIndex] = drawIndex;
		}
	}

	void GPUDrivenRenderer::markMeshletMetadataForFullRewrite()
	{
		m_geometryModule.meshletUploadDirty = true;
		m_geometryModule.meshletMetadataFullRewriteDirty = true;
	}

	bool GPUDrivenRenderer::applySceneObjectDenseRemap(const GPUSceneRemoveResult& removeResult)
	{
		if (!removeResult.hasDenseRemap())
		{
			return true;
		}

		bool remappedAnyDraw = false;
		for (uint32_t drawIndex = 0;
		     drawIndex < static_cast<uint32_t>(m_drawIdentityByDrawIndex.size());
		     ++drawIndex)
		{
			PersistentDrawIdentity& identity = m_drawIdentityByDrawIndex[drawIndex];
			if (identity.registryObjectHandle != removeResult.movedObject)
			{
				continue;
			}
			if (drawIndex >= m_geometryModule.meshletDataCpu.size()
				|| (identity.sceneObjectIndex != removeResult.movedFromDenseIndex
					&& identity.sceneObjectIndex != removeResult.movedToDenseIndex)
				|| (m_geometryModule.meshletDataCpu[drawIndex].objectIndex != removeResult.movedFromDenseIndex
					&& m_geometryModule.meshletDataCpu[drawIndex].objectIndex != removeResult.movedToDenseIndex))
			{
				return false;
			}

			identity.sceneObjectIndex = removeResult.movedToDenseIndex;
			m_geometryModule.meshletDataCpu[drawIndex].objectIndex = removeResult.movedToDenseIndex;
			remappedAnyDraw = true;
		}
		if (remappedAnyDraw)
		{
			markMeshletMetadataForFullRewrite();
		}
		return remappedAnyDraw;
	}

	void GPUDrivenRenderer::commitSubmittedSceneTransformHistory()
	{
		if (m_runtimeIndex && m_activeUploadResult == &m_activeUploadResultStorage &&
		    m_activeUploadResultStorage.runtimeTopology == m_sceneTopologyVersion &&
		    m_previousTransformByMeshHandle.empty() && m_previousTransformByDrawIndex.empty())
		{
			// Advance motion only for records actually submitted. Queue the same
			// ranges again so a stationary next frame sees zero velocity.
			for (const auto draw : m_runtimeChangedDraws)
			{
				commitSubmittedTransformHistory(m_reconstructionModule.history.transforms.at(draw));
				for (const auto i : m_runtimeShadowIndices.at(draw))
					commitShadowPackedMeshSubmittedState(m_activeUploadResultStorage.shadowPackedMeshes[i]);
				markRuntimeDrawDirty(draw);
			}
			m_runtimeChangedDraws.clear();
			m_previousTransformResetPending = false;
			return;
		}
		m_runtimeChangedDraws.clear();
		bool committedTransformHistory = false;
		for (SubmittedTransformHistory& history : m_reconstructionModule.history.transforms)
		{
			if (!history.updatedSinceLastSubmit)
			{
				continue;
			}
			commitSubmittedTransformHistory(history);
			committedTransformHistory = true;
		}
		for (ShadowPackedMesh& packedMesh : m_activeUploadResultStorage.shadowPackedMeshes)
		{
			commitShadowPackedMeshSubmittedState(packedMesh);
		}
		if (committedTransformHistory)
		{
			for (shaderio::DrawUniforms& drawData : m_persistentDrawData)
			{
				drawData.prevModelMatrix = drawData.modelMatrix;
			}
		}

		const bool committedLegacyTransformHistory =
			!m_previousTransformByMeshHandle.empty() || !m_previousTransformByDrawIndex.empty();
		if (committedTransformHistory || committedLegacyTransformHistory)
		{
			m_previousTransformByMeshHandle.clear();
			m_previousTransformByDrawIndex.clear();
			m_previousTransformResetPending = true;
		}
	}

	void GPUDrivenRenderer::rebuildGPUDrivenScene(const SceneAsset& asset,
	                                              const SceneUploadPlan& plan,
	                                              const SceneUploadResult& uploadResult,
	                                              rhi::CommandBuffer& cmd)
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.RebuildAssetScene");
		m_activeUploadResult = &uploadResult;

		bool appendedObjects = false;
		bool appendedMeshlets = false;

		std::vector<SceneDrawBucket> primaryBucketByMeshIndex(asset.meshes.size(), SceneDrawBucket::Opaque);
		std::vector<bool> hasPrimaryBucketByMeshIndex(asset.meshes.size(), false);
		std::vector<glm::vec4> primaryBoundsSphereByMeshIndex(asset.meshes.size(), glm::vec4(0.0f));
		std::vector<bool> hasPrimaryBoundsSphereByMeshIndex(asset.meshes.size(), false);

		for (const DrawCommandBuildPlan& draw : plan.drawCommands)
		{
			if (draw.meshIndex < primaryBucketByMeshIndex.size() && !hasPrimaryBucketByMeshIndex[draw.meshIndex])
			{
				primaryBucketByMeshIndex[draw.meshIndex] = draw.bucket;
				hasPrimaryBucketByMeshIndex[draw.meshIndex] = true;
			}
		}
		for (const InstanceCullRecord& cullRecord : plan.cullRecords)
		{
			if (cullRecord.meshIndex < primaryBoundsSphereByMeshIndex.size() && !hasPrimaryBoundsSphereByMeshIndex[
				cullRecord.meshIndex])
			{
				primaryBoundsSphereByMeshIndex[cullRecord.meshIndex] = cullRecord.boundingSphere;
				hasPrimaryBoundsSphereByMeshIndex[cullRecord.meshIndex] = true;
			}
		}

		m_sceneDrawRecords = uploadResult.drawRecords;
		m_objectHandleByDrawRecord.assign(m_sceneDrawRecords.size(), kNullGPUSceneObjectHandle);
		m_drawIndexByDrawRecord.assign(m_sceneDrawRecords.size(), UINT32_MAX);
		m_drawIndicesByDrawRecord.assign(m_sceneDrawRecords.size(), {});
		m_reconstructionModule.history.transforms.clear();
		m_reconstructionModule.history.transforms.reserve(m_sceneDrawRecords.size());
		for (const SceneUploadResult::SceneDrawRecord& drawRecord : m_sceneDrawRecords)
		{
			m_reconstructionModule.history.transforms.push_back(makeSubmittedTransformHistory(drawRecord.worldTransform));
		}

		// Hardware-RT scene acceleration structure + unified GPU geometry/material DB.
		// Only built once a ray tracing feature is (or becomes) active: BLAS compaction
		// plus RT geometry/material packing cost ~8 s and ~30 MiB on Sponza even when
		// nothing traces rays. updateGPUDrivenLights() rebuilds lazily if RT is enabled
		// later, so the raster / software-GI path never pays this cost.
		if (getRHIDevice().getBackendInfo().type == rhi::BackendType::metal && needsRayTracingScene())
		{
			rebuildRayTracingScene(uploadResult, false, "acceleration structure");
		}

		bool hasCompleteInstanceMeshletPayload =
			m_geometryModule.enableExperimentalMeshletPath && !uploadResult.drawRecords.empty();
		for (const SceneUploadResult::SceneDrawRecord& drawRecord : uploadResult.drawRecords)
		{
			if (!hasCompleteInstanceMeshletPayload)
			{
				break;
			}
			if (drawRecord.meshIndex >= uploadResult.meshes.size()
				|| drawRecord.meshIndex >= asset.meshes.size()
				|| drawRecord.meshIndex >= asset.meshletPayloads.size())
			{
				hasCompleteInstanceMeshletPayload = false;
				break;
			}
			const SceneAsset::MeshletPayload& payload = asset.meshletPayloads[drawRecord.meshIndex];
			hasCompleteInstanceMeshletPayload =
				!payload.meshletData.empty()
				&& payload.meshletData.size() % sizeof(shaderio::Meshlet) == 0u;
		}

		if (!hasCompleteInstanceMeshletPayload && !uploadResult.drawRecords.empty())
		{
			for (uint32_t drawRecordIndex = 0; drawRecordIndex < static_cast<uint32_t>(uploadResult.drawRecords.size());
			     ++drawRecordIndex)
			{
				const SceneUploadResult::SceneDrawRecord& drawRecord = uploadResult.drawRecords[drawRecordIndex];
				if (drawRecord.meshIndex >= uploadResult.meshes.size() || drawRecord.meshIndex >= asset.meshes.size())
				{
					continue;
				}

				const MeshHandle meshHandle = drawRecord.meshHandle;
				const uint64_t meshKey = packMeshHandleKey(meshHandle);
				const MeshRecord* meshRecord = m_geometryModule.sceneMeshPool.tryGet(meshHandle);
				if (meshRecord == nullptr)
				{
					continue;
				}

				GPUSceneRegistrationDesc desc{};
				desc.meshHandle = meshHandle;
				desc.meshIndex = drawRecord.meshIndex;
				desc.materialIndex = drawRecord.materialIndex;
				desc.transform = drawRecord.worldTransform;
				desc.boundsSphere = glm::vec4(meshRecord->worldBoundsCenter, meshRecord->worldBoundsRadius);
				desc.flags = buildGPUDrivenFlags(*meshRecord);
				desc.indexCount = meshRecord->indexCount;
				desc.firstIndex = meshRecord->firstIndex;
				desc.vertexOffset = meshRecord->vertexOffset;
				if (drawRecord.boundsSphere.w > 0.0f)
				{
					desc.boundsSphere = drawRecord.boundsSphere;
				}

				const uint32_t objectDrawIndex = m_sceneRegistry.getObjectCount();
				const GPUSceneObjectHandle objectHandle = m_sceneRegistry.registerObject(desc);
				if (m_objectHandleByMeshHandle.find(meshKey) == m_objectHandleByMeshHandle.end())
				{
					m_objectHandleByMeshHandle[meshKey] = objectHandle;
				}
				if (drawRecordIndex < m_objectHandleByDrawRecord.size())
				{
					m_objectHandleByDrawRecord[drawRecordIndex] = objectHandle;
				}
				if (drawRecordIndex < m_drawIndexByDrawRecord.size())
				{
					m_drawIndexByDrawRecord[drawRecordIndex] = objectDrawIndex;
				}
				m_objectHandlesByMeshHandle[meshKey].push_back(objectHandle);

				SceneDrawBucket bucket = SceneDrawBucket::Opaque;
				if (drawRecord.alphaMode == shaderio::LAlphaBlend)
				{
					bucket = SceneDrawBucket::Transparent;
				}
				else if (drawRecord.alphaMode == shaderio::LAlphaMask)
				{
					bucket = SceneDrawBucket::AlphaMask;
				}
				appendSceneObjectDraw(meshKey, meshHandle, objectDrawIndex, bucket);
				bindPersistentDrawIdentity(objectDrawIndex, drawRecordIndex, objectHandle, objectDrawIndex);
				appendedObjects = true;
			}

			if (appendedObjects)
			{
				advanceSceneTopologyVersion();
				recordSceneUpload(cmd);
			}
			m_sceneUploadPending = false;
			m_persistentDrawDataDirty = true;
			m_dirtyPersistentDrawIndices.clear();
			m_runtimeStats.sceneUploadCount += 1;
			m_runtimeStats.pendingSceneUpdates = 0;
			m_runtimeStats.objectCount = m_sceneRegistry.getObjectCount();
			m_runtimeStats.meshletCount = 0u;
			refreshSceneView();
			return;
		}

		if (hasCompleteInstanceMeshletPayload)
		{
			std::vector<uint32_t> packedIndexBaseByMesh(asset.meshletPayloads.size(), UINT32_MAX);
			for (uint32_t drawRecordIndex = 0;
			     drawRecordIndex < static_cast<uint32_t>(uploadResult.drawRecords.size());
			     ++drawRecordIndex)
			{
				const SceneUploadResult::SceneDrawRecord& drawRecord = uploadResult.drawRecords[drawRecordIndex];
				if (drawRecord.meshIndex >= uploadResult.meshes.size()
					|| drawRecord.meshIndex >= asset.meshes.size()
					|| drawRecord.meshIndex >= asset.meshletPayloads.size())
				{
					continue;
				}

				const MeshHandle meshHandle = drawRecord.meshHandle;
				const MeshRecord* meshRecord = m_geometryModule.sceneMeshPool.tryGet(meshHandle);
				if (meshRecord == nullptr)
				{
					continue;
				}
				const uint64_t meshKey = packMeshHandleKey(meshHandle);
				const SceneAsset::MeshletPayload& meshletPayload = asset.meshletPayloads[drawRecord.meshIndex];
				const uint32_t meshletCount = static_cast<uint32_t>(
					meshletPayload.meshletData.size() / sizeof(shaderio::Meshlet));
				const shaderio::Meshlet* sourceMeshlets =
					reinterpret_cast<const shaderio::Meshlet*>(meshletPayload.meshletData.data());
				const uint32_t* sourcePackedIndices =
					reinterpret_cast<const uint32_t*>(meshletPayload.indexData.data());
				const uint32_t packedIndexCount = static_cast<uint32_t>(
					meshletPayload.indexData.size() / sizeof(uint32_t));

				uint32_t flags = shaderio::LGPUCullFlagFrustumCulling | shaderio::LGPUCullFlagOcclusionCulling;
				SceneDrawBucket bucket = SceneDrawBucket::Opaque;
				if (drawRecord.alphaMode == shaderio::LAlphaBlend)
				{
					flags = shaderio::LGPUCullFlagFrustumCulling | shaderio::LGPUCullFlagTransparent;
					bucket = SceneDrawBucket::Transparent;
				}
				else if (drawRecord.alphaMode == shaderio::LAlphaMask)
				{
					flags |= shaderio::LGPUCullFlagAlphaMask;
					bucket = SceneDrawBucket::AlphaMask;
				}

				GPUSceneRegistrationDesc desc{};
				desc.meshHandle = meshHandle;
				desc.meshIndex = drawRecord.meshIndex;
				desc.materialIndex = drawRecord.materialIndex;
				desc.transform = drawRecord.worldTransform;
				desc.boundsSphere = drawRecord.boundsSphere.w > 0.0f
					                    ? drawRecord.boundsSphere
					                    : computeTransformedBoundsSphere(*meshRecord, drawRecord.worldTransform);
				desc.flags = flags;
				desc.indexCount = meshRecord->indexCount;
				desc.firstIndex = meshRecord->firstIndex;
				desc.vertexOffset = meshRecord->vertexOffset;

				const uint32_t sceneObjectIndex = m_sceneRegistry.getObjectCount();
				const GPUSceneObjectHandle objectHandle = m_sceneRegistry.registerObject(desc);
				m_objectHandleByMeshHandle.emplace(meshKey, objectHandle);
				m_objectHandlesByMeshHandle[meshKey].push_back(objectHandle);
				m_objectHandleByDrawRecord[drawRecordIndex] = objectHandle;
				appendedObjects = true;

				uint32_t& packedIndexBase = packedIndexBaseByMesh[drawRecord.meshIndex];
				if (packedIndexBase == UINT32_MAX)
				{
					packedIndexBase = static_cast<uint32_t>(m_geometryModule.meshletIndicesCpu.size());
					if (sourcePackedIndices != nullptr && packedIndexCount > 0u)
					{
						m_geometryModule.meshletIndicesCpu.insert(
							m_geometryModule.meshletIndicesCpu.end(), sourcePackedIndices, sourcePackedIndices + packedIndexCount);
					}
					m_runtimeStats.meshletTriangleCount += packedIndexCount / 3u;
				}

				const uint32_t baseMeshletDrawIndex = static_cast<uint32_t>(m_geometryModule.meshletDataCpu.size());
				m_drawIndexByMeshHandle.emplace(meshKey, baseMeshletDrawIndex);
				if (m_meshHandleByDrawIndex.size() < baseMeshletDrawIndex + meshletCount)
				{
					m_meshHandleByDrawIndex.resize(baseMeshletDrawIndex + meshletCount, kNullMeshHandle);
				}
				for (uint32_t localMeshletIndex = 0; localMeshletIndex < meshletCount; ++localMeshletIndex)
				{
					shaderio::Meshlet meshlet = sourceMeshlets[localMeshletIndex];
					meshlet.materialIndex = drawRecord.materialIndex;
					meshlet.objectIndex = sceneObjectIndex;
					meshlet.flags = flags;
					meshlet.localIndex = localMeshletIndex;
					meshlet.indexOffset += packedIndexBase;

					const uint32_t drawIndex = static_cast<uint32_t>(m_geometryModule.meshletDataCpu.size());
					m_geometryModule.meshletDataCpu.push_back(meshlet);
					m_meshHandleByDrawIndex[drawIndex] = meshHandle;
					bindPersistentDrawIdentity(drawIndex, drawRecordIndex, objectHandle, sceneObjectIndex);
					switch (bucket)
					{
					case SceneDrawBucket::Transparent:
						m_transparentDrawIndices.push_back(drawIndex);
						break;
					case SceneDrawBucket::AlphaMask:
						m_alphaTestDrawIndices.push_back(drawIndex);
						break;
					case SceneDrawBucket::Opaque:
					default:
						m_opaqueDrawIndices.push_back(drawIndex);
						break;
					}
					m_geometryModule.meshletCullObjectsCpu.push_back(shaderio::GPUCullObject{
						.sphereCenterRadius = transformBoundsSphere(drawRecord.worldTransform, meshlet.boundsSphere),
						.indexCount = meshlet.indexCount,
						.firstIndex = meshlet.indexOffset,
						.vertexOffset = meshRecord->vertexOffset,
						.flags = flags,
					});
				}
				appendedMeshlets = appendedMeshlets || meshletCount > 0u;
			}

			if (appendedObjects)
			{
				advanceSceneTopologyVersion();
				recordSceneUpload(cmd);
			}
			if (appendedMeshlets)
			{
				m_geometryModule.meshletUploadDirty = true;
			}
			m_sceneUploadPending = false;
			m_persistentDrawDataDirty = true;
			m_dirtyPersistentDrawIndices.clear();
			m_runtimeStats.sceneUploadCount += 1;
			m_runtimeStats.pendingSceneUpdates = 0;
			m_runtimeStats.objectCount = m_sceneRegistry.getObjectCount();
			m_runtimeStats.meshletCount = m_geometryModule.meshletBuffer.getMeshletCount();
			refreshSceneView();
			return;
		}

		for (size_t meshIndex = 0; meshIndex < uploadResult.meshes.size() && meshIndex < asset.meshes.size(); ++
		     meshIndex)
		{
			const MeshHandle meshHandle = uploadResult.meshes[meshIndex];
			const uint64_t meshKey = packMeshHandleKey(meshHandle);
			if (m_objectHandleByMeshHandle.find(meshKey) != m_objectHandleByMeshHandle.end())
			{
				continue;
			}

			const MeshRecord* meshRecord = m_geometryModule.sceneMeshPool.tryGet(meshHandle);
			if (meshRecord == nullptr)
			{
				continue;
			}

			GPUSceneRegistrationDesc desc{};
			desc.meshHandle = meshHandle;
			desc.meshIndex = static_cast<uint32_t>(meshIndex);
			desc.materialIndex = meshRecord->materialIndex >= 0
				                     ? static_cast<uint32_t>(meshRecord->materialIndex)
				                     : UINT32_MAX;
			desc.transform = meshRecord->transform;
			desc.boundsSphere = glm::vec4(meshRecord->worldBoundsCenter, meshRecord->worldBoundsRadius);
			desc.flags = buildGPUDrivenFlags(*meshRecord);
			desc.indexCount = meshRecord->indexCount;
			desc.firstIndex = meshRecord->firstIndex;
			desc.vertexOffset = meshRecord->vertexOffset;

			const uint32_t objectDrawIndex = m_sceneRegistry.getObjectCount();
			SceneDrawBucket bucket = SceneDrawBucket::Opaque;
			if (meshIndex < primaryBucketByMeshIndex.size() && hasPrimaryBucketByMeshIndex[meshIndex])
			{
				bucket = primaryBucketByMeshIndex[meshIndex];
			}

			if (meshIndex < primaryBoundsSphereByMeshIndex.size() && hasPrimaryBoundsSphereByMeshIndex[meshIndex])
			{
				desc.boundsSphere = primaryBoundsSphereByMeshIndex[meshIndex];
			}

			const GPUSceneObjectHandle objectHandle = m_sceneRegistry.registerObject(desc);
			m_objectHandleByMeshHandle[meshKey] = objectHandle;
			appendedObjects = true;

			if (m_geometryModule.enableExperimentalMeshletPath && meshIndex < asset.meshletPayloads.size())
			{
				const SceneAsset::MeshletPayload& meshletPayload = asset.meshletPayloads[meshIndex];
				const size_t meshletStride = sizeof(shaderio::Meshlet);
				const uint32_t meshletCount =
					meshletStride > 0 ? static_cast<uint32_t>(meshletPayload.meshletData.size() / meshletStride) : 0u;
				if (meshletCount > 0)
				{
					const uint32_t baseMeshletIndex = static_cast<uint32_t>(m_geometryModule.meshletDataCpu.size());
					const uint32_t baseIndexOffset = static_cast<uint32_t>(m_geometryModule.meshletIndicesCpu.size());
					const uint32_t flags = buildMeshletGPUDrivenFlags(*meshRecord);
					const shaderio::Meshlet* sourceMeshlets =
						reinterpret_cast<const shaderio::Meshlet*>(meshletPayload.meshletData.data());
					const uint32_t* sourcePackedIndices =
						reinterpret_cast<const uint32_t*>(meshletPayload.indexData.data());
					const uint32_t packedIndexCount = static_cast<uint32_t>(meshletPayload.indexData.size() / sizeof(
						uint32_t));

					m_drawIndexByMeshHandle.emplace(meshKey, baseMeshletIndex);
					if (m_meshHandleByDrawIndex.size() < baseMeshletIndex + meshletCount)
					{
						m_meshHandleByDrawIndex.resize(baseMeshletIndex + meshletCount, kNullMeshHandle);
					}
					appendedMeshlets = true;

					for (uint32_t localMeshletIndex = 0; localMeshletIndex < meshletCount; ++localMeshletIndex)
					{
						shaderio::Meshlet meshlet = sourceMeshlets[localMeshletIndex];
						meshlet.materialIndex = desc.materialIndex;
						meshlet.objectIndex = objectDrawIndex;
						meshlet.flags = flags;
						meshlet.localIndex = localMeshletIndex;
						meshlet.indexOffset += baseIndexOffset;

						const uint32_t drawIndex = baseMeshletIndex + localMeshletIndex;
						m_geometryModule.meshletDataCpu.push_back(meshlet);
						m_meshHandleByDrawIndex[drawIndex] = meshHandle;
						bindPersistentDrawIdentity(drawIndex, UINT32_MAX, objectHandle, objectDrawIndex);

						switch (bucket)
						{
						case SceneDrawBucket::Transparent:
							m_transparentDrawIndices.push_back(drawIndex);
							break;
						case SceneDrawBucket::AlphaMask:
							m_alphaTestDrawIndices.push_back(drawIndex);
							break;
						case SceneDrawBucket::Opaque:
						default:
							m_opaqueDrawIndices.push_back(drawIndex);
							break;
						}

						m_geometryModule.meshletCullObjectsCpu.push_back(shaderio::GPUCullObject{
							.sphereCenterRadius = transformBoundsSphere(meshRecord->transform, meshlet.boundsSphere),
							.indexCount = meshlet.indexCount,
							.firstIndex = meshlet.indexOffset,
							.vertexOffset = meshRecord->vertexOffset,
							.flags = flags,
						});
					}

					if (sourcePackedIndices != nullptr && packedIndexCount > 0)
					{
						m_geometryModule.meshletIndicesCpu.insert(m_geometryModule.meshletIndicesCpu.end(),
						                           sourcePackedIndices,
						                           sourcePackedIndices + packedIndexCount);
					}
					m_runtimeStats.meshletTriangleCount += packedIndexCount / 3u;
					continue;
				}
			}

			appendSceneObjectDraw(meshKey, meshHandle, objectDrawIndex, bucket);
			bindPersistentDrawIdentity(objectDrawIndex, UINT32_MAX, objectHandle, objectDrawIndex);
		}

		if (appendedObjects)
		{
			advanceSceneTopologyVersion();
			recordSceneUpload(cmd);
		}
		if (m_geometryModule.enableExperimentalMeshletPath && appendedMeshlets)
		{
			m_geometryModule.meshletUploadDirty = true;
		}
		m_sceneUploadPending = false;
		m_persistentDrawDataDirty = true;
		m_dirtyPersistentDrawIndices.clear();
		m_runtimeStats.sceneUploadCount += 1;
		m_runtimeStats.pendingSceneUpdates = 0;
		m_runtimeStats.objectCount = m_sceneRegistry.getObjectCount();
		m_runtimeStats.meshletCount = m_geometryModule.enableExperimentalMeshletPath ? m_geometryModule.meshletBuffer.getMeshletCount() : 0u;
		refreshSceneView();
	}

	void GPUDrivenRenderer::clearGPUDrivenScene()
	{
		m_runtimeIndex.reset();
		m_runtimeMaterialDraws.clear();
		m_runtimeShadowIndices.clear();
		m_runtimeChangedDraws.clear();
		m_runtimeRefitToken = {};
		advanceSceneTopologyVersion();
		clearShadowPackedBufferMirrors();
		m_sceneRegistry.clear();
		if (m_geometryModule.enableExperimentalMeshletPath)
		{
			m_geometryModule.meshletBuffer.clear();
		}
		m_geometryModule.meshletDataCpu.clear();
		m_geometryModule.meshletIndicesCpu.clear();
		m_geometryModule.meshletCullObjectsCpu.clear();
		m_sceneDrawRecords.clear();
		m_reconstructionModule.history.transforms.clear();
		m_drawIdentityByDrawIndex.clear();
		m_drawIndicesByDrawRecord.clear();
		m_persistentDrawData.clear();
		m_persistentDrawFrameUploads.clear();
		m_visibilitySortInputObjects.clear();
		m_visibilitySortInputSceneObjects.clear();
		m_objectHandleByMeshHandle.clear();
		m_objectHandlesByMeshHandle.clear();
		m_drawIndexByMeshHandle.clear();
		m_previousTransformByMeshHandle.clear();
		m_previousTransformByDrawIndex.clear();
		m_objectHandleByDrawRecord.clear();
		m_drawIndexByDrawRecord.clear();
		m_meshHandleByDrawIndex.clear();
		m_opaqueDrawIndices.clear();
		m_alphaTestDrawIndices.clear();
		m_transparentDrawIndices.clear();
		if (m_surfaceModule.depthPrepass != nullptr)
		{
			m_surfaceModule.depthPrepass->setView({});
		}
		if (m_surfaceModule.gbufferPass != nullptr)
		{
			m_surfaceModule.gbufferPass->setView({});
		}
		m_sceneView = {};
		m_visibilityInputs = {};
		m_frameTargets = {};
		m_postProcessModule.postProcessTargets = {};
		m_runtimeStats = {};
		m_activeUploadResult = nullptr;
		m_geometryModule.meshletUploadDirty = false;
		m_geometryModule.meshletMetadataFullRewriteDirty = false;
		m_sceneUploadPending = false;
		m_persistentDrawDataDirty = false;
		m_previousTransformResetPending = false;
		m_dirtyPersistentDrawIndices.clear();
		const auto reference = m_reconstructionModule.history.frame.reference;
		const auto initializedImage = m_reconstructionModule.history.frame.initializedReferenceImage;
		m_reconstructionModule.history.frame = {};
		m_reconstructionModule.history.frame.reference = reference;
		m_reconstructionModule.history.frame.initializedReferenceImage = initializedImage;
		m_reconstructionModule.history.invalidateContent();
		syncPostProcessTemporalBindings();
	}

	void GPUDrivenRenderer::flushPendingMeshletUpload()
	{
		if (!m_geometryModule.enableExperimentalMeshletPath || !m_geometryModule.meshletUploadDirty)
		{
			return;
		}

		// GPUMeshletBuffer owns one persistently mapped GPU-visible allocation shared
		// by every frame slot. RenderDevice's normal current-slot wait only retires the
		// slot being reused; another slot may still be reading these bytes. Drain all
		// in-flight work before uploadMeshlets rewrites or reallocates the shared buffers.
		m_renderer.waitForIdle();
		uploadPendingMeshletsAfterIdle();
	}

	void GPUDrivenRenderer::uploadPendingMeshletsAfterIdle()
	{
		if (m_geometryModule.uploadPendingMeshlets())
			m_runtimeStats.meshletCount = m_geometryModule.meshletBuffer.getMeshletCount();
	}

	bool GPUDrivenRenderer::rebuildMeshletsFromTransactionAsset(
		const SceneAsset& asset,
		const std::vector<glm::mat4>& objectTransforms,
		const std::vector<shaderio::GPUCullObject>& objectCullObjects)
	{
		if (!m_geometryModule.enableExperimentalMeshletPath)
		{
			return false;
		}
		if (asset.meshletPayloads.size() != asset.meshes.size() || asset.meshletPayloads.empty())
		{
			return false;
		}

		m_geometryModule.meshletDataCpu.clear();
		m_geometryModule.meshletIndicesCpu.clear();
		m_geometryModule.meshletCullObjectsCpu.clear();
		m_runtimeStats.meshletTriangleCount = 0u;

		const std::size_t objectCount =
			std::min(objectTransforms.size(), objectCullObjects.size());

		for (std::size_t meshIndex = 0; meshIndex < asset.meshletPayloads.size(); ++meshIndex)
		{
			const SceneAsset::MeshletPayload& payload = asset.meshletPayloads[meshIndex];
			const std::size_t meshletStride = sizeof(shaderio::Meshlet);
			if (meshletStride == 0u || payload.meshletData.empty()
				|| (payload.meshletData.size() % meshletStride) != 0u)
			{
				continue;
			}
			// The cull object order matches the draw order, not necessarily the mesh order, so a
			// mesh without a matching object cannot be given cluster draws.
			if (meshIndex >= objectCount)
			{
				continue;
			}

			const uint32_t meshletCount =
				static_cast<uint32_t>(payload.meshletData.size() / meshletStride);
			const shaderio::Meshlet* sourceMeshlets =
				reinterpret_cast<const shaderio::Meshlet*>(payload.meshletData.data());
			const uint32_t* sourcePackedIndices =
				reinterpret_cast<const uint32_t*>(payload.indexData.data());
			const uint32_t packedIndexCount =
				static_cast<uint32_t>(payload.indexData.size() / sizeof(uint32_t));

			const glm::mat4& objectTransform = objectTransforms[meshIndex];
			const shaderio::GPUCullObject& objectCull = objectCullObjects[meshIndex];
			const uint32_t baseIndexOffset = static_cast<uint32_t>(m_geometryModule.meshletIndicesCpu.size());

			for (uint32_t localMeshletIndex = 0; localMeshletIndex < meshletCount; ++localMeshletIndex)
			{
				shaderio::Meshlet meshlet = sourceMeshlets[localMeshletIndex];
				// The cluster sphere is authored in mesh-local space, so it has to go through the
				// object's world transform. Using the object centre as an offset would ignore
				// rotation and scale and would cull the wrong clusters.
				const glm::vec4 worldClusterSphere =
					transformBoundsSphere(objectTransform, meshlet.boundsSphere);
				meshlet.indexOffset += baseIndexOffset;
				meshlet.objectIndex = static_cast<uint32_t>(meshIndex);
				meshlet.flags = objectCull.flags;
				meshlet.localIndex = localMeshletIndex;
				m_geometryModule.meshletDataCpu.push_back(meshlet);
				m_geometryModule.meshletCullObjectsCpu.push_back(shaderio::GPUCullObject{
					.sphereCenterRadius = worldClusterSphere,
					.indexCount = meshlet.indexCount,
					.firstIndex = meshlet.indexOffset,
					.vertexOffset = objectCull.vertexOffset,
					.flags = objectCull.flags,
				});
			}

			if (sourcePackedIndices != nullptr && packedIndexCount > 0u)
			{
				m_geometryModule.meshletIndicesCpu.insert(m_geometryModule.meshletIndicesCpu.end(),
				                           sourcePackedIndices,
				                           sourcePackedIndices + packedIndexCount);
			}
			m_runtimeStats.meshletTriangleCount += packedIndexCount / 3u;
		}

		if (m_geometryModule.meshletDataCpu.empty())
		{
			return false;
		}
		m_geometryModule.meshletUploadDirty = true;
		m_geometryModule.meshletMetadataFullRewriteDirty = true;
		return true;
	}

	void GPUDrivenRenderer::recordSceneUpload(rhi::CommandBuffer& cmd)
	{
		const auto slot = m_renderer.m_runtime.uploadManager.graphicsRecordingSlot(cmd);
		if (!slot)
			throw std::logic_error("Scene uploads require a graphics executeUploadCommand slot");
		ASSERT(!m_sceneUploadRecorded, "Only one registry upload per graphics upload slot");
		m_sceneRegistry.recordUpdates(cmd, *slot);
		m_sceneUploadRecorded = true;
	}

	void GPUDrivenRenderer::flushPendingSceneUploads()
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.FlushSceneUploads");
		if (!m_sceneUploadPending)
		{
			return;
		}
		if (!m_sceneRegistry.isDirty())
		{
			m_sceneUploadPending = false;
			m_runtimeStats.pendingSceneUpdates = 0;
			return;
		}

		executeUploadCommand([this](rhi::CommandBuffer& cmdBuffer)
		{
			recordSceneUpload(cmdBuffer);
		});
		m_sceneUploadPending = false;
		m_persistentDrawDataDirty = true;
		if (m_runtimeChangedDraws.empty() || m_activeUploadResultStorage.runtimeTopology != m_sceneTopologyVersion)
			m_dirtyPersistentDrawIndices.clear();
		m_runtimeStats.sceneUploadCount += 1;
		m_runtimeStats.pendingSceneUpdates = 0;
		m_runtimeStats.objectCount = m_sceneRegistry.getObjectCount();
	}

	void GPUDrivenRenderer::advanceSceneTopologyVersion()
	{
		++m_sceneTopologyVersion;
		advanceShadowContentVersion();
		invalidateSortedBootstrapStates();
		invalidateRawCullingBootstrapStates();
	}

	void GPUDrivenRenderer::advanceShadowContentVersion()
	{
		++m_shadowModule.shadowContentVersion;
		if (m_shadowModule.shadowContentVersion == 0u)
		{
			++m_shadowModule.shadowContentVersion;
		}
	}

	void GPUDrivenRenderer::invalidateSortedBootstrapStates()
	{
		m_visibilityResources.bootstrap.invalidateAllSorted();
	}

	void GPUDrivenRenderer::invalidateSortedBootstrapState(uint32_t frameIndex)
	{
		m_visibilityResources.bootstrap.invalidateSorted(frameIndex);
	}

	void GPUDrivenRenderer::recordSortedBootstrapState(uint32_t frameIndex, uint32_t opaqueCapacity,
	                                                   uint32_t alphaCapacity)
	{
		const uint32_t frameSlotCount = getFrameSlotCount();
		ASSERT(frameSlotCount > 0u && frameIndex < frameSlotCount,
		       "Sorted bootstrap state must target the authoritative frame ring");
		if (frameSlotCount == 0u || frameIndex >= frameSlotCount)
		{
			return;
		}
		m_visibilityResources.bootstrap.ensureSlots(frameSlotCount);
		m_visibilityResources.bootstrap.recordSorted(frameIndex, opaqueCapacity, alphaCapacity,
		                                             m_sceneTopologyVersion);
	}

	bool GPUDrivenRenderer::getPreviousSortedBootstrapState(uint32_t frameIndex,
	                                                        uint32_t& outOpaqueCapacity,
	                                                        uint32_t& outAlphaCapacity) const
	{
		outOpaqueCapacity = 0u;
		outAlphaCapacity = 0u;
		const uint32_t previousFrameIndex = getPreviousFrameIndex(frameIndex);
		return m_visibilityResources.bootstrap.previousSorted(previousFrameIndex, m_sceneTopologyVersion,
		                                                      outOpaqueCapacity, outAlphaCapacity);
	}

	void GPUDrivenRenderer::invalidateRawCullingBootstrapStates()
	{
		m_visibilityResources.bootstrap.invalidateAllRaw();
	}

	void GPUDrivenRenderer::invalidateRawCullingBootstrapState(uint32_t frameIndex)
	{
		m_visibilityResources.bootstrap.invalidateRaw(frameIndex);
	}

	void GPUDrivenRenderer::recordRawCullingBootstrapState(uint32_t frameIndex, uint32_t objectCount)
	{
		const uint32_t frameSlotCount = getFrameSlotCount();
		ASSERT(frameSlotCount > 0u && frameIndex < frameSlotCount,
		       "Raw culling bootstrap state must target the authoritative frame ring");
		if (frameSlotCount == 0u || frameIndex >= frameSlotCount)
		{
			return;
		}
		if (objectCount == 0u)
		{
			invalidateRawCullingBootstrapState(frameIndex);
			return;
		}
		m_visibilityResources.bootstrap.ensureSlots(frameSlotCount);
		m_visibilityResources.bootstrap.recordRaw(frameIndex, objectCount, m_sceneTopologyVersion);
	}

	GPUDrivenRenderer::PreviousRawCullingBootstrap GPUDrivenRenderer::getPreviousRawCullingBootstrap(
		uint32_t frameIndex) const
	{
		PreviousRawCullingBootstrap bootstrap{};
		const uint32_t frameSlotCount = getFrameSlotCount();
		// Resize-safety gate: the raw ring must describe exactly the current frame ring.
		// A stale ring from a different depth would map previousSlot onto the wrong entry.
		if (frameSlotCount == 0u || frameIndex >= frameSlotCount
			|| m_visibilityResources.bootstrap.rawSlots() != frameSlotCount)
		{
			return bootstrap;
		}

		const uint32_t previousFrameIndex = getPreviousFrameIndex(frameIndex);
		uint32_t previousObjectCount = 0u;
		if (!m_visibilityResources.bootstrap.previousRaw(previousFrameIndex, m_sceneTopologyVersion,
		                                                 previousObjectCount))
		{
			return bootstrap;
		}
		// Resolve the previous ring slot only after generation identity matches.
		// A topology transition therefore cannot expose stale draw-stream handles.
		const rhi::BufferHandle indirectBuffer =
			m_renderer.getPreviousGPUCullingIndirectBufferRHIHandle(frameIndex);
		const rhi::BufferHandle countBuffer =
			m_renderer.getPreviousGPUCullingDrawCountBufferRHIHandle(frameIndex);
		if (indirectBuffer.isNull() || countBuffer.isNull())
		{
			return bootstrap;
		}

		bootstrap = PreviousRawCullingBootstrap{
			.indirectBuffer = indirectBuffer,
			.countBuffer = countBuffer,
			.objectCount = previousObjectCount,
			.valid = true,
		};
		return bootstrap;
	}

	void GPUDrivenRenderer::markPersistentDrawDirty(uint32_t drawIndex)
	{
		m_persistentDrawDataDirty = true;
		m_dirtyPersistentDrawIndices.push_back(drawIndex);
	}

	std::vector<GPUDrivenRenderer::DirtyRange> GPUDrivenRenderer::buildPersistentDrawDirtyRanges() const
	{
		if (m_dirtyPersistentDrawIndices.empty())
		{
			return {};
		}

		std::vector<uint32_t> sortedIndices = m_dirtyPersistentDrawIndices;
		std::sort(sortedIndices.begin(), sortedIndices.end());
		sortedIndices.erase(std::unique(sortedIndices.begin(), sortedIndices.end()), sortedIndices.end());

		std::vector<DirtyRange> ranges;
		ranges.reserve(sortedIndices.size());

		DirtyRange currentRange{sortedIndices.front(), 1u};
		for (size_t i = 1; i < sortedIndices.size(); ++i)
		{
			const uint32_t drawIndex = sortedIndices[i];
			if (drawIndex == currentRange.first + currentRange.count)
			{
				currentRange.count += 1u;
				continue;
			}

			ranges.push_back(currentRange);
			currentRange = DirtyRange{drawIndex, 1u};
		}

		ranges.push_back(currentRange);
		return ranges;
	}

	void GPUDrivenRenderer::preparePersistentDrawData()
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.PreparePersistentDrawData");
		if (!m_visibilityInputs.usePersistentCullingObjects)
		{
			return;
		}

		if (!m_persistentDrawDataDirty && !m_previousTransformResetPending && !m_persistentDrawData.empty())
		{
			return;
		}

		const bool resetPreviousTransforms = m_previousTransformResetPending && !m_persistentDrawDataDirty;
		const bool needsFullUpload = m_persistentDrawData.size() != m_visibilityInputs.objectCount || m_persistentDrawData.
			empty()
			|| m_dirtyPersistentDrawIndices.empty() || resetPreviousTransforms;
		if (needsFullUpload)
		{
			m_persistentDrawData.assign(m_visibilityInputs.objectCount, shaderio::DrawUniforms{});
		}
		if (resetPreviousTransforms)
		{
			m_previousTransformByMeshHandle.clear();
			m_previousTransformByDrawIndex.clear();
		}

		const auto updateDrawPayload = [this](uint32_t drawIndex)
		{
			if (drawIndex >= m_persistentDrawData.size())
			{
				return;
			}

			MeshHandle meshHandle = kNullMeshHandle;
			if (!tryGetMeshHandleForDrawIndex(drawIndex, meshHandle))
			{
				m_persistentDrawData[drawIndex] = shaderio::DrawUniforms{};
				return;
			}

			const MeshRecord* mesh = nullptr;
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
			mesh = m_renderer.tryGetSceneTransactionMesh(meshHandle);
#endif
			if (mesh == nullptr) mesh = m_geometryModule.sceneMeshPool.tryGet(meshHandle);
			if (mesh == nullptr)
			{
				m_persistentDrawData[drawIndex] = shaderio::DrawUniforms{};
				return;
			}

			const PersistentDrawIdentity* drawIdentity =
				drawIndex < m_drawIdentityByDrawIndex.size() ? &m_drawIdentityByDrawIndex[drawIndex] : nullptr;
			uint32_t drawRecordIndex =
				drawIdentity != nullptr ? drawIdentity->drawRecordIndex : UINT32_MAX;
			const std::vector<SceneUploadResult::SceneDrawRecord>* drawRecords =
				&m_sceneDrawRecords;
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
			if (m_sceneTransactionRendererStateLease != nullptr)
			{
				drawRecords = &m_sceneTransactionRendererStateLease->upload.drawRecords;
				drawRecordIndex = drawIndex;
			}
#endif
			const SceneUploadResult::SceneDrawRecord* drawRecord =
				drawRecordIndex < drawRecords->size()
					? &(*drawRecords)[drawRecordIndex] : nullptr;
			const SubmittedTransformHistory* transformHistory =
				drawRecordIndex < m_reconstructionModule.history.transforms.size()
					? &m_reconstructionModule.history.transforms[drawRecordIndex]
					: nullptr;
			const MaterialHandle drawMaterialHandle =
				drawRecord != nullptr ? drawRecord->materialHandle : kNullMaterialHandle;
			const RenderDevice::MaterialTextureIndices drawMaterialTextures =
				drawMaterialHandle.isNull()
					? RenderDevice::MaterialTextureIndices{}
					: m_renderer.getMaterialTextureIndices(drawMaterialHandle, m_activeUploadResult);
			shaderio::DrawUniforms drawData{};
			drawData.modelMatrix = transformHistory != nullptr
				                       ? transformHistory->currentWorldTransform
				                       : (drawRecord != nullptr ? drawRecord->worldTransform : mesh->transform);
			drawData.prevModelMatrix = transformHistory != nullptr
				                           ? transformHistory->previousWorldTransform
				                           : drawData.modelMatrix;
			if (drawRecord == nullptr)
			{
				const uint64_t meshKey = packMeshHandleKey(meshHandle);
				const auto previousDrawTransformIt = m_previousTransformByDrawIndex.find(drawIndex);
				const auto previousTransformIt = m_previousTransformByMeshHandle.find(meshKey);
				if (previousDrawTransformIt != m_previousTransformByDrawIndex.end())
				{
					drawData.prevModelMatrix = previousDrawTransformIt->second;
				}
				else if (previousTransformIt != m_previousTransformByMeshHandle.end())
				{
					drawData.prevModelMatrix = previousTransformIt->second;
				}
			}
			const MeshRecord* materialSource = mesh;
			drawData.baseColorFactor = drawMaterialHandle.isNull()
			                           ? mesh->baseColorFactor
			                           : m_renderer.getMaterialBaseColorFactor(drawMaterialHandle);
			drawData.baseColorTextureIndex = drawMaterialHandle.isNull()
				                                 ? mesh->baseColorTextureIndex
				                                 : drawMaterialTextures.baseColor;
			drawData.normalTextureIndex = drawMaterialHandle.isNull()
				                              ? mesh->normalTextureIndex
				                              : drawMaterialTextures.normal;
			drawData.metallicRoughnessTextureIndex = drawMaterialHandle.isNull()
				                                         ? mesh->metallicRoughnessTextureIndex
				                                         : drawMaterialTextures.metallicRoughness;
			drawData.occlusionTextureIndex = drawMaterialHandle.isNull()
				                                 ? mesh->occlusionTextureIndex
				                                 : drawMaterialTextures.occlusion;
			drawData.emissiveTextureIndex = drawMaterialHandle.isNull()
				? mesh->emissiveTextureIndex : drawMaterialTextures.emissive;
			drawData.metallicFactor = drawMaterialHandle.isNull()
				? mesh->metallicFactor : drawMaterialTextures.metallicFactor;
			drawData.roughnessFactor = drawMaterialHandle.isNull()
				? mesh->roughnessFactor : drawMaterialTextures.roughnessFactor;
			drawData.normalScale = drawMaterialHandle.isNull()
				? mesh->normalScale : drawMaterialTextures.normalScale;
			drawData.occlusionStrength = drawMaterialHandle.isNull()
				? mesh->occlusionStrength : drawMaterialTextures.occlusionStrength;
			drawData.emissiveFactor = drawMaterialHandle.isNull()
				? mesh->emissiveFactor
				: glm::vec4(drawMaterialTextures.emissiveFactor, 0.0f);
			drawData.materialWorkflow = mesh->materialWorkflow;
			drawData.alphaMode = drawMaterialHandle.isNull()
				                     ? materialSource->alphaMode
				                     : drawMaterialTextures.alphaMode;
			drawData.alphaCutoff = drawMaterialHandle.isNull()
			                       ? materialSource->alphaCutoff
			                       : drawMaterialTextures.alphaCutoff;
			if (m_editorMaterialColorPreview &&
			    m_editorMaterialColorPreview->valid() &&
			    drawRecord != nullptr &&
			    drawRecord->materialIndex ==
			        m_editorMaterialColorPreview->materialIndex)
			{
				if (m_editorMaterialColorPreview->baseColorOverridden)
					drawData.baseColorFactor = glm::vec4(
						m_editorMaterialColorPreview->baseColor[0],
						m_editorMaterialColorPreview->baseColor[1],
						m_editorMaterialColorPreview->baseColor[2],
						m_editorMaterialColorPreview->baseColor[3]);
				if (m_editorMaterialColorPreview->metallic)
					drawData.metallicFactor = *m_editorMaterialColorPreview->metallic;
				if (m_editorMaterialColorPreview->roughness)
					drawData.roughnessFactor = *m_editorMaterialColorPreview->roughness;
				if (m_editorMaterialColorPreview->emissiveColor)
					drawData.emissiveFactor = glm::vec4(
						(*m_editorMaterialColorPreview->emissiveColor)[0],
						(*m_editorMaterialColorPreview->emissiveColor)[1],
						(*m_editorMaterialColorPreview->emissiveColor)[2], 0.0f);
				if (m_editorMaterialColorPreview->alphaCutoff)
					drawData.alphaCutoff = *m_editorMaterialColorPreview->alphaCutoff;
				if (m_editorMaterialColorPreview->normalScale)
					drawData.normalScale = *m_editorMaterialColorPreview->normalScale;
				if (m_editorMaterialColorPreview->occlusionStrength)
					drawData.occlusionStrength = *m_editorMaterialColorPreview->occlusionStrength;
			}
			m_persistentDrawData[drawIndex] = drawData;
		};

		std::vector<DirtyRange> dirtyRanges;
		if (needsFullUpload)
		{
			for (uint32_t drawIndex = 0; drawIndex < static_cast<uint32_t>(m_persistentDrawData.size()); ++drawIndex)
			{
				updateDrawPayload(drawIndex);
			}
		}
		else
		{
			dirtyRanges = buildPersistentDrawDirtyRanges();
			for (const DirtyRange& range : dirtyRanges)
			{
				for (uint32_t drawIndex = range.first; drawIndex < range.first + range.count; ++drawIndex)
				{
					updateDrawPayload(drawIndex);
				}
			}
		}

		const uint32_t frameCount = getFrameSlotCount();
		ASSERT(frameCount > 0u, "Persistent draw upload state requires a non-empty frame ring");
		if (frameCount == 0u)
		{
			return;
		}
		m_persistentDrawFrameUploads.resize(frameCount);
		if (needsFullUpload)
		{
			for (PersistentDrawFrameUploadState& frameUpload : m_persistentDrawFrameUploads)
			{
				frameUpload.fullUploadPending = true;
				frameUpload.dirtyRanges.clear();
			}
		}
		else if (!dirtyRanges.empty())
		{
			const auto mergeDirtyRanges = [](std::vector<DirtyRange>& pendingRanges,
			                                 const std::vector<DirtyRange>& incomingRanges)
			{
				pendingRanges.insert(pendingRanges.end(), incomingRanges.begin(), incomingRanges.end());
				std::sort(pendingRanges.begin(), pendingRanges.end(), [](const DirtyRange& lhs, const DirtyRange& rhs)
				{
					return lhs.first < rhs.first;
				});

				size_t mergedCount = 0;
				for (const DirtyRange range : pendingRanges)
				{
					if (range.count == 0u)
					{
						continue;
					}
					if (mergedCount == 0u)
					{
						pendingRanges[mergedCount++] = range;
						continue;
					}

					DirtyRange& merged = pendingRanges[mergedCount - 1u];
					const uint64_t mergedEnd = static_cast<uint64_t>(merged.first) + merged.count;
					const uint64_t rangeEnd = static_cast<uint64_t>(range.first) + range.count;
					if (static_cast<uint64_t>(range.first) <= mergedEnd)
					{
						merged.count = static_cast<uint32_t>(std::max(mergedEnd, rangeEnd) - merged.first);
					}
					else
					{
						pendingRanges[mergedCount++] = range;
					}
				}
				pendingRanges.resize(mergedCount);
			};

			for (PersistentDrawFrameUploadState& frameUpload : m_persistentDrawFrameUploads)
			{
				if (!frameUpload.fullUploadPending)
				{
					mergeDirtyRanges(frameUpload.dirtyRanges, dirtyRanges);
				}
			}
		}
		bool hasMotionPreviousTransforms =
			!m_previousTransformByDrawIndex.empty() || !m_previousTransformByMeshHandle.empty();
		if (m_runtimeIndex && m_activeUploadResult == &m_activeUploadResultStorage &&
		    m_activeUploadResultStorage.runtimeTopology == m_sceneTopologyVersion)
			hasMotionPreviousTransforms = hasMotionPreviousTransforms || !m_runtimeChangedDraws.empty();
		else
		{
			for (const SubmittedTransformHistory& history : m_reconstructionModule.history.transforms)
				hasMotionPreviousTransforms = hasMotionPreviousTransforms || history.updatedSinceLastSubmit;
		}
		m_previousTransformResetPending = hasMotionPreviousTransforms && !resetPreviousTransforms;
		m_persistentDrawDataDirty = false;
		m_dirtyPersistentDrawIndices.clear();
	}

	void GPUDrivenRenderer::uploadPersistentDrawData(uint32_t frameIndex)
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.UploadPersistentDrawData");
		if (!m_visibilityInputs.usePersistentCullingObjects)
		{
			return;
		}

		ASSERT(frameIndex == getCurrentFrameIndexHint(),
		       "Persistent draw uploads must target the authoritative current frame slot");
		const uint32_t frameCount = getFrameSlotCount();
		ASSERT(frameCount > 0u && frameIndex < frameCount,
		       "Persistent draw uploads must target the authoritative frame ring");
		if (frameCount == 0u || frameIndex >= frameCount)
		{
			return;
		}
		m_persistentDrawFrameUploads.resize(frameCount);
		ASSERT(frameIndex < m_persistentDrawFrameUploads.size(),
		       "Persistent draw upload state must match the RenderDevice frame ring");

		PersistentDrawFrameUploadState& frameUpload = m_persistentDrawFrameUploads[frameIndex];
		if (m_persistentDrawData.empty())
		{
			frameUpload.fullUploadPending = false;
			frameUpload.dirtyRanges.clear();
			return;
		}

		if (frameUpload.fullUploadPending)
		{
			m_renderer.uploadMDIDrawData(frameIndex, m_persistentDrawData);
			m_renderer.uploadGBufferMDIDrawData(frameIndex, m_persistentDrawData);
			m_renderer.uploadDepthMDIDrawData(frameIndex, m_persistentDrawData);
		}
		else
		{
			for (const DirtyRange& range : frameUpload.dirtyRanges)
			{
				if (range.first >= m_persistentDrawData.size())
				{
					continue;
				}
				const uint32_t safeCount = std::min<uint32_t>(
					range.count, static_cast<uint32_t>(m_persistentDrawData.size()) - range.first);
				const std::span<const shaderio::DrawUniforms> drawRange{
					m_persistentDrawData.data() + range.first, safeCount
				};
				m_renderer.uploadMDIDrawDataRange(frameIndex, range.first, drawRange);
				m_renderer.uploadGBufferMDIDrawDataRange(frameIndex, range.first, drawRange);
				m_renderer.uploadDepthMDIDrawDataRange(frameIndex, range.first, drawRange);
			}
		}

		frameUpload.fullUploadPending = false;
		frameUpload.dirtyRanges.clear();
	}

	void GPUDrivenRenderer::refreshSceneView()
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.RefreshSceneView");
		const SceneTransactionRendererState* transactionState = nullptr;
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		std::shared_ptr<const SceneTransactionRendererState> publishedState;
		for (;;)
		{
			const uint64_t generationBefore =
				m_renderer.m_sceneTransactionPublishedGeneration.load(
					std::memory_order_acquire);
			publishedState = m_sceneTransactionRendererState.load(
				std::memory_order_acquire);
			const uint64_t generationAfter =
				m_renderer.m_sceneTransactionPublishedGeneration.load(
					std::memory_order_acquire);
			if (generationBefore != generationAfter) continue;
			if (publishedState == nullptr)
			{
				if (generationAfter == 0u) break;
				continue;
			}
			if (publishedState->generation == generationAfter) break;
		}
		if (publishedState != m_sceneTransactionRendererStateLease)
		{
			const uint64_t generation = publishedState != nullptr
				? publishedState->generation : 0u;
			if (generation != m_sceneTransactionRendererStateGeneration)
			{
				m_sceneTransactionRendererStateGeneration = generation;
				m_persistentDrawDataDirty = true;
				m_previousTransformResetPending = true;
				++m_sceneTopologyVersion;
			}
			m_sceneTransactionRendererStateLease = std::move(publishedState);
			// Hardware-RT scene acceleration structure + unified GPU geometry/material DB.
			if (m_sceneTransactionRendererStateLease != nullptr &&
				getRHIDevice().getBackendInfo().type == rhi::BackendType::metal &&
				needsRayTracingScene())
			{
				rebuildRayTracingScene(m_sceneTransactionRendererStateLease->upload, true, "TLAS");
			}
		}
		if (m_sceneTransactionRendererStateLease != nullptr &&
			m_sceneTransactionRendererStateLease->registry != nullptr &&
			m_sceneTransactionAppliedRegistryGeneration !=
				m_sceneTransactionRendererStateLease->generation)
		{
			GPUSceneRegistry& registry =
				*m_sceneTransactionRendererStateLease->registry;
			for (const auto& update : m_sceneTransactionRendererStateLease->registryUpdates)
			{
				const bool applied = registry.applyDelta(update);
				ASSERT(applied, "published scene registry update references a stale handle");
			}
			m_sceneTransactionAppliedRegistryGeneration =
				m_sceneTransactionRendererStateLease->generation;
		}
		transactionState = m_sceneTransactionRendererStateLease.get();
#endif
		m_sceneView.gpuSceneObjectBufferAddress = transactionState != nullptr
			? transactionState->objectBufferAddress : m_sceneRegistry.getBufferAddress();
		m_visibilityInputs.gpuCullObjectBufferAddress = transactionState != nullptr
			? transactionState->cullBufferAddress : m_sceneRegistry.getCullBufferAddress();
		m_visibilityInputs.gpuCullObjectBuffer = transactionState != nullptr
			? transactionState->cullBuffer : m_sceneRegistry.getCullBufferHandle();
		m_visibilityInputs.gpuCullSceneObjectBuffer = transactionState != nullptr
			? transactionState->objectBuffer : m_sceneRegistry.getBufferHandle();
		m_visibilityInputs.gpuCullMeshletBuffer = {};
		// The cluster draw path needs the meshlet buffers, which are global. Rebuild them when
		// the published generation changes, then expose them through the scene view so the
		// culling shader sees a cluster-level cull object stream.
		bool meshletViewActive = false;
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		if (transactionState != nullptr && transactionState->meshletsRequested
			&& transactionState->meshletSourceAsset != nullptr
			&& transactionState->generation != m_geometryModule.meshletSourceGeneration)
		{
			if (rebuildMeshletsFromTransactionAsset(*transactionState->meshletSourceAsset,
			                                        transactionState->meshletObjectTransforms,
			                                        transactionState->overlayObjects))
			{
				m_geometryModule.meshletSourceGeneration = transactionState->generation;
				// The shared buffers are about to be rewritten; every slot must be idle.
				m_renderer.waitForIdle();
				uploadPendingMeshletsAfterIdle();
			}
		}
		if (transactionState != nullptr && m_geometryModule.meshletBuffer.getMeshletCount() > 0u
			&& m_geometryModule.meshletBuffer.getMeshletCullObjectBuffer().isValid())
		{
			meshletViewActive = true;
		}
		// Build the packed shadow-caster vertex/index buffers once per published scene-transaction
		// generation. GPUDrivenSceneTransactionBridge populates `upload.shadowCasterDrawIndices`
		// but never invokes `rebuildShadowPackedBuffers`, so GPUDrivenCSMShadowPass previously saw
		// zero shadow casters and cleared every cascade to 0 (unshadowed sun in Steps 0-3).
		if (transactionState != nullptr && transactionState->meshletSourceAsset != nullptr
			&& transactionState->generation != m_transactionShadowPackedGeneration)
		{
			m_transactionShadowPackedStorage.meshes = transactionState->upload.meshes;
			m_transactionShadowPackedStorage.textures = transactionState->upload.textures;
			m_transactionShadowPackedStorage.drawRecords = transactionState->upload.drawRecords;
			m_transactionShadowPackedStorage.shadowCasterDrawIndices =
				transactionState->upload.shadowCasterDrawIndices;
			m_transactionShadowPackedStorage.shadowCasterIndices =
				transactionState->upload.shadowCasterIndices;
			m_renderer.waitForIdle();
			executeUploadCommand([&](rhi::CommandBuffer& cmd)
			{
				m_renderer.rebuildShadowPackedBuffers(
					*transactionState->meshletSourceAsset,
					m_transactionShadowPackedStorage,
					cmd);
			});
			m_transactionShadowPackedStorage.meshes.clear();
			m_transactionShadowPackedStorage.textures.clear();
			m_transactionShadowPackedStorage.drawRecords.clear();
			m_transactionShadowPackedStorage.shadowCasterDrawIndices.clear();
			m_transactionShadowPackedStorage.shadowCasterIndices.clear();
			m_transactionShadowPackedGeneration = transactionState->generation;
			++m_shadowModule.shadowContentVersion;
		}
#endif
		const std::span<const shaderio::GPUCullObject> overlayObjects =
			transactionState != nullptr
				? std::span<const shaderio::GPUCullObject>{transactionState->overlayObjects}
				: std::span<const shaderio::GPUCullObject>{m_sceneRegistry.getOverlayObjects()};
		m_visibilityInputs.objectCount = transactionState != nullptr
			? static_cast<uint32_t>(transactionState->overlayObjects.size())
			: m_sceneRegistry.getObjectCount();
		m_visibilityInputs.overlayObjects = overlayObjects.empty() ? nullptr : overlayObjects.data();
		m_visibilityInputs.overlayObjectCount = static_cast<uint32_t>(overlayObjects.size());
		if (m_visibilityInputs.overlayObjectCount > m_visibilityInputs.objectCount)
		{
			m_visibilityInputs.overlayObjectCount = m_visibilityInputs.objectCount;
		}
		m_visibilityInputs.usePersistentCullingObjects =
			m_visibilityInputs.gpuCullObjectBuffer.isValid() && m_visibilityInputs.objectCount > 0;
		if (std::getenv("MGIP_DISABLE_GPU_CULL") != nullptr)
		{
			m_visibilityInputs.usePersistentCullingObjects = false; // DIAG: classic draw path
		}
		m_visibilityInputs.authority = m_visibilityInputs.usePersistentCullingObjects
			                        ? GPUDrivenSceneAuthority::persistentCullObjects
			                        : GPUDrivenSceneAuthority::none;
		m_visibilityInputs.indirectSource = m_visibilityInputs.usePersistentCullingObjects
			                             ? GPUDrivenIndirectSourceKind::gpuCullingOpaqueIndirect
			                             : GPUDrivenIndirectSourceKind::none;
		m_visibilityInputs.indirectCommandStride =
			m_visibilityInputs.usePersistentCullingObjects ? m_renderer.getGPUCullingIndirectCommandStride() : 0;
		// meshletViewActive is set above for the transaction path, which is the one Sponza uses;
		// the non-transaction path is decided inline. Either way the view must expose the cluster
		// stream, otherwise the culling shader never enables meshlet culling.
		if ((transactionState == nullptr || meshletViewActive) && m_geometryModule.enableExperimentalMeshletPath &&
			m_geometryModule.meshletBuffer.getMeshletCount() > 0u
			&& m_geometryModule.meshletBuffer.getMeshletCullObjectBuffer().isValid())
		{
			m_visibilityInputs.gpuCullObjectBufferAddress = m_geometryModule.meshletBuffer.getMeshletCullObjectAddress();
			m_visibilityInputs.gpuCullObjectBuffer = m_geometryModule.meshletBuffer.getMeshletCullObjectBuffer();
			m_visibilityInputs.gpuCullMeshletBuffer = m_geometryModule.meshletBuffer.getMeshletDataBuffer();
			m_visibilityInputs.objectCount = m_geometryModule.meshletBuffer.getMeshletCount();
			m_visibilityInputs.overlayObjects = m_geometryModule.meshletCullObjectsCpu.empty() ? nullptr : m_geometryModule.meshletCullObjectsCpu.data();
			m_visibilityInputs.overlayObjectCount = static_cast<uint32_t>(m_geometryModule.meshletCullObjectsCpu.size());
			m_visibilityInputs.usePersistentCullingObjects = true;
			if (std::getenv("MGIP_MESHLET_TRACE") != nullptr)
			{
				static int logged = 0;
				if (logged < 3)
				{
					++logged;
					LOGI("[MeshletTrace] clusters=%u cpuObjects=%zu", m_geometryModule.meshletBuffer.getMeshletCount(),
					     m_geometryModule.meshletCullObjectsCpu.size());
					for (size_t i = 0; i < m_geometryModule.meshletCullObjectsCpu.size() && i < 4u; ++i)
					{
						const auto& o = m_geometryModule.meshletCullObjectsCpu[i];
						LOGI("[MeshletTrace]   cluster[%zu] indexCount=%u firstIndex=%u vertexOffset=%d "
						     "sphere=(%.2f,%.2f,%.2f) r=%.2f flags=%u",
						     i, o.indexCount, o.firstIndex, o.vertexOffset, o.sphereCenterRadius.x,
						     o.sphereCenterRadius.y, o.sphereCenterRadius.z, o.sphereCenterRadius.w,
						     o.flags);
					}
				}
			}
			m_visibilityInputs.authority = GPUDrivenSceneAuthority::persistentCullObjects;
			m_visibilityInputs.indirectSource = GPUDrivenIndirectSourceKind::gpuCullingOpaqueIndirect;
			m_visibilityInputs.indirectCommandStride = m_renderer.getGPUCullingIndirectCommandStride();
		}
		if (transactionState != nullptr)
		{
			m_activeUploadResult = &transactionState->upload;
		}
		m_sceneView.meshHandles = m_activeUploadResult != nullptr && !m_activeUploadResult->meshes.empty()
			                          ? m_activeUploadResult->meshes.data()
			                          : nullptr;
		m_sceneView.meshHandleCount =
			m_activeUploadResult != nullptr ? static_cast<uint32_t>(m_activeUploadResult->meshes.size()) : 0;
		if (std::getenv("MGIP_MESHLET_TRACE") != nullptr)
		{
			LOGI("[MeshletTrace] activeUpload=%d transaction=%d meshHandles=%u drawMeshHandles=%zu "
			     "drawCount=%u",
			     m_activeUploadResult != nullptr ? 1 : 0, transactionState != nullptr ? 1 : 0,
			     m_activeUploadResult != nullptr ? static_cast<unsigned>(m_activeUploadResult->meshes.size()) : 0u,
			     m_activeUploadResult != nullptr ? m_activeUploadResult->drawMeshHandles.size() : 0u,
			     m_activeUploadResult != nullptr
			         ? static_cast<unsigned>(m_activeUploadResult->drawMeshHandles.size()) : 0u);
		}
		m_sceneView.drawMeshHandles = m_activeUploadResult != nullptr && !m_activeUploadResult->drawMeshHandles.empty()
			                              ? m_activeUploadResult->drawMeshHandles.data()
			                              : nullptr;
		m_sceneView.drawMeshHandleCount =
			m_activeUploadResult != nullptr ? static_cast<uint32_t>(m_activeUploadResult->drawMeshHandles.size()) : 0;
		m_sceneView.shadowCasterMeshIndices =
			m_activeUploadResult != nullptr && !m_activeUploadResult->shadowCasterIndices.empty()
				? m_activeUploadResult->shadowCasterIndices.data()
				: nullptr;
		m_sceneView.shadowCasterCount =
			m_activeUploadResult != nullptr
				? static_cast<uint32_t>(m_activeUploadResult->shadowCasterIndices.size())
				: 0;
		const SceneUploadResult* shadowPackedSource = m_activeUploadResult;
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		if (transactionState != nullptr
			&& transactionState->generation == m_transactionShadowPackedGeneration
			&& !m_transactionShadowPackedStorage.shadowPackedMeshes.empty())
		{
			shadowPackedSource = &m_transactionShadowPackedStorage;
		}
#endif
		m_sceneView.shadowPackedVertexBuffer =
			shadowPackedSource != nullptr ? shadowPackedSource->shadowPackedVertexBuffer.buffer : rhi::BufferHandle{};
		m_sceneView.shadowPackedIndexBuffer =
			shadowPackedSource != nullptr ? shadowPackedSource->shadowPackedIndexBuffer.buffer : rhi::BufferHandle{};
		m_shadowModule.shadowPackedVertexBufferRHI =
			shadowPackedSource != nullptr
				? shadowPackedSource->shadowPackedVertexBuffer.buffer
				: rhi::BufferHandle{};
		m_shadowModule.shadowPackedIndexBufferRHI =
			shadowPackedSource != nullptr
				? shadowPackedSource->shadowPackedIndexBuffer.buffer
				: rhi::BufferHandle{};
		m_sceneView.shadowPackedMeshes =
			shadowPackedSource != nullptr && !shadowPackedSource->shadowPackedMeshes.empty()
				? shadowPackedSource->shadowPackedMeshes.data()
				: nullptr;
		m_sceneView.shadowPackedMeshCount =
			shadowPackedSource != nullptr
				? static_cast<uint32_t>(shadowPackedSource->shadowPackedMeshes.size())
				: 0;
		m_sceneView.shadowContentVersion = m_shadowModule.shadowContentVersion;
		m_sceneView.sceneBoundsMin = glm::vec3(0.0f);
		m_sceneView.sceneBoundsMax = glm::vec3(0.0f);
		m_sceneView.sceneBoundsValid = false;
		m_frameTargets.surface.sceneDepthFormat = getSceneDepthFormat();
		m_frameTargets.surface.sceneDepthImage = getSceneDepthImage();
		m_frameTargets.surface.sceneDepthView = getSceneDepthImageView();
		m_frameTargets.surface.sceneDepthExtent = getSceneExtent();
		for (uint32_t i = 0; i < kPackedGBufferTargetCount; ++i)
		{
			m_frameTargets.surface.gbufferImages[i] = getSceneGBufferImage(i);
			m_frameTargets.surface.gbufferViews[i] = getSceneGBufferImageView(i);
		}
		m_frameTargets.surface.outputImage = getOutputTextureImage();
		m_frameTargets.surface.outputView = getOutputTextureView();
		m_frameTargets.surface.sceneColorHdrImage = getSceneColorHdrImage();
		m_frameTargets.surface.sceneColorHdrView = getSceneColorHdrView();
		m_postProcessModule.postProcessTargets.bloomHalfView = getBloomHalfView();
		m_postProcessModule.postProcessTargets.bloomQuarterView = getBloomQuarterView();
		m_postProcessModule.postProcessTargets.bloomEighthView = getBloomEighthView();
		m_postProcessModule.postProcessTargets.bloomSixteenthView = getBloomSixteenthView();
		m_postProcessModule.postProcessTargets.bloomThirtySecondView = getBloomThirtySecondView();
		m_postProcessModule.postProcessTargets.bloomUpsampleSixteenthView = getBloomUpsampleSixteenthView();
		m_postProcessModule.postProcessTargets.bloomUpsampleEighthView = getBloomUpsampleEighthView();
		m_postProcessModule.postProcessTargets.bloomUpsampleQuarterView = getBloomUpsampleQuarterView();
		m_postProcessModule.postProcessTargets.bloomOutputView = getBloomOutputView();
		m_postProcessModule.postProcessTargets.colorGradingLutView = getColorGradingLutView();
		m_frameTargets.temporal.velocityImage = getVelocityImage();
		m_frameTargets.temporal.velocityView = getVelocityView();
		m_frameTargets.temporal.sceneColorHistoryReadImage = getSceneColorHistoryImage(1);
		m_frameTargets.temporal.sceneColorHistoryReadView = getSceneColorHistoryView(1);
		m_frameTargets.temporal.sceneColorHistoryWriteImage = getSceneColorHistoryImage(0);
		m_frameTargets.temporal.sceneColorHistoryWriteView = getSceneColorHistoryView(0);
		if (m_activeUploadResult != nullptr)
		{
			glm::vec3 boundsMin(std::numeric_limits<float>::max());
			glm::vec3 boundsMax(std::numeric_limits<float>::lowest());
			bool boundsValid = false;

			const std::vector<SceneUploadResult::SceneDrawRecord>& drawRecords =
				transactionState != nullptr
					? transactionState->upload.drawRecords : m_sceneDrawRecords;
			if (!m_sceneDrawRecords.empty() || !drawRecords.empty())
			{
				for (const SceneUploadResult::SceneDrawRecord& drawRecord : drawRecords)
				{
					includeBoundsSphere(boundsMin, boundsMax, boundsValid, drawRecord.boundsSphere);
				}
			}

			if (!boundsValid && !m_activeUploadResult->shadowPackedMeshes.empty())
			{
				for (const ShadowPackedMesh& packedMesh : m_activeUploadResult->shadowPackedMeshes)
				{
					includeBoundsSphere(boundsMin, boundsMax, boundsValid, packedMesh.boundsSphere);
				}
			}

			if (!boundsValid)
			{
				for (const MeshHandle meshHandle : m_activeUploadResult->meshes)
				{
					const MeshRecord* mesh = nullptr;
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
					mesh = m_renderer.tryGetSceneTransactionMesh(meshHandle);
#endif
					if (mesh == nullptr) mesh = m_geometryModule.sceneMeshPool.tryGet(meshHandle);
					if (mesh == nullptr)
					{
						continue;
					}
					includeMeshBounds(boundsMin, boundsMax, boundsValid, *mesh);
				}
			}

			if (boundsValid)
			{
				m_sceneView.sceneBoundsMin = boundsMin;
				m_sceneView.sceneBoundsMax = boundsMax;
				m_sceneView.sceneBoundsValid = true;
			}
		}
		auto& activeRegistry = transactionState != nullptr && transactionState->registry != nullptr
			? *transactionState->registry : m_sceneRegistry;
		m_runtimeStats.logicalScene = activeRegistry.logicalTotals();
		m_runtimeStats.sceneTopologyVersion = m_sceneTopologyVersion;
		m_runtimeStats.lastSceneUpload = activeRegistry.lastUpload();
		m_runtimeStats.objectCount = m_visibilityInputs.objectCount;
		m_runtimeStats.authority = m_visibilityInputs.authority;
		m_runtimeStats.indirectSource = m_visibilityInputs.indirectSource;
		m_runtimeStats.indirectCommandStride = m_visibilityInputs.indirectCommandStride;
		m_runtimeStats.usesPersistentCullObjects = m_visibilityInputs.usePersistentCullingObjects;
		m_runtimeStats.meshletCount = m_geometryModule.enableExperimentalMeshletPath ? m_geometryModule.meshletBuffer.getMeshletCount() : 0u;
		m_runtimeStats.ownsFullRenderChain = true;
		m_runtimeStats.ownsHiZVisibilityChain = false;
		m_runtimeStats.hiZGeneration = 0;
		const HiZDepthPyramid::MobilePolicy& hiZPolicy = m_surfaceModule.hiZDepthPyramid.getMobilePolicy();
		const rhi::Extent2D hiZSourceExtent = m_surfaceModule.hiZDepthPyramid.getSourceExtent();
		const rhi::Extent2D hiZPyramidExtent = m_surfaceModule.hiZDepthPyramid.getExtent();
		m_runtimeStats.hiZDiagnostics = GPUDrivenHiZDiagnostics{
			.sourceWidth = hiZSourceExtent.width,
			.sourceHeight = hiZSourceExtent.height,
			.pyramidWidth = hiZPyramidExtent.width,
			.pyramidHeight = hiZPyramidExtent.height,
			.mipCount = m_surfaceModule.hiZDepthPyramid.getMipCount(),
			.fullMipCount = m_surfaceModule.hiZDepthPyramid.getFullMipCount(),
			.policyDownsampleDivisor = hiZPolicy.downsampleDivisor,
			.policyMaxMipCount = hiZPolicy.maxMipCount,
			.policyMinMipSize = hiZPolicy.minMipSize,
			.estimatedMemoryBytes = m_surfaceModule.hiZDepthPyramid.getEstimatedMemoryBytes(),
			.generation = m_surfaceModule.hiZDepthPyramid.getGenerationCount(),
			.valid = m_surfaceModule.hiZDepthPyramid.isValid(),
			.boundForGpuCulling = false,
			.depthEpsilon = kGPUDrivenHiZDepthEpsilon,
			.conservativeRadiusScale = kGPUDrivenHiZConservativeRadiusScale,
			.conservativeRadiusBias = kGPUDrivenHiZConservativeRadiusBias,
			.nearRejectEpsilon = kGPUDrivenHiZNearRejectEpsilon,
			.largeObjectFootprintThreshold = kGPUDrivenHiZLargeObjectFootprintThreshold,
			.fastCameraFallbackDistance = kGPUDrivenHiZFastCameraFallbackDistance,
			.cameraDeltaDistance = m_reconstructionModule.history.frame.lastHiZCameraDeltaDistance,
			.fastCameraFallbackTriggered = m_reconstructionModule.history.frame.lastHiZFastCameraFallbackTriggered,
		};
	}

	void GPUDrivenRenderer::publishVisibilityFrame(uint32_t frameIndex)
	{
		// A301/A314: one snapshot per frame so the culling pass stops reading its
		// pipeline, tables, ring buffers and object counts back off the renderer.
		m_visibilityFrame.cullingPipeline = getGPUCullingPipelineHandle();
		m_visibilityFrame.cullingArgumentTable = getGPUCullingArgumentTable(frameIndex);
		m_visibilityFrame.indirectBuffer = getGPUCullingIndirectBufferRHIHandle(frameIndex);
		m_visibilityFrame.drawCountBuffer = getGPUCullingDrawCountBufferRHIHandle(frameIndex);
		m_visibilityFrame.statsBuffer = getGPUCullingStatsBufferRHIHandle(frameIndex);
		m_visibilityFrame.statsStaging = getGPUCullingStatsStagingHandle(frameIndex);
		m_visibilityFrame.resultBuffer = getGPUCullingResultBufferRHIHandle(frameIndex);
		m_visibilityFrame.resultStaging = getGPUCullingResultStagingHandle(frameIndex);
		m_visibilityFrame.drawCountStaging = getGPUCullingDrawCountStagingHandle(frameIndex);
		m_visibilityFrame.indirectBufferRHI = getGPUCullingIndirectBufferRHIHandle(frameIndex);
		m_visibilityFrame.drawCountBufferRHI = getGPUCullingDrawCountBufferRHIHandle(frameIndex);
		m_visibilityFrame.resultBufferAddress = getGPUCullingResultBufferAddress(frameIndex);
		m_visibilityFrame.debugPipeline = getGPUCullingDebugPipelineHandle();
		m_visibilityFrame.indirectCommandStride = getGPUCullingIndirectCommandStride();
		m_visibilityFrame.cullingObjectCount = getGPUCullingObjectCount(frameIndex);
		if (!getRHIDevice().queryCapabilities().indirect.supports(m_visibilityFrame.cullingObjectCount, true))
			throw std::runtime_error("Culling stream exceeds the indexed indirect draw limit");
		m_visibilityFrame.objectCount = getSafePersistentObjectCount();
		// Lifecycle observability (M02-107): republishing a slot whose previous submission
		// already retired is a reuse; every publication ages the last readback by one frame.
		// A ring depth change resets the bookkeeping, otherwise the first publication of a
		// resized ring would be counted as a reuse.
		const uint32_t ringDepth = getFrameSlotCount();
		if (m_visibilityResources.publicationSeen.size() != ringDepth)
		{
			m_visibilityResources.publicationSeen.assign(ringDepth, false);
		}
		if (frameIndex < m_visibilityResources.publicationSeen.size())
		{
			if (m_visibilityResources.publicationSeen[frameIndex])
			{
				++getRenderDevice().getVisibilityDiagnostics().slotReuse;
			}
			m_visibilityResources.publicationSeen[frameIndex] = true;
		}
		++getRenderDevice().getVisibilityDiagnostics().readbackAgeFrames;
		// Readback metadata for this slot is complete: prepareFrameResources() already
		// waited for the submission that owned the slot.
		m_visibilityFrame.previousResultCount = getGPUCullingResultCount(frameIndex);
	}

	uint32_t GPUDrivenRenderer::getSafePersistentObjectCount() const
	{
		uint32_t safeCount = m_visibilityInputs.objectCount;
		const bool meshletCullStreamActive =
			m_geometryModule.enableExperimentalMeshletPath && m_geometryModule.meshletBuffer.getMeshletCount() > 0u
			&& m_visibilityInputs.gpuCullObjectBuffer == m_geometryModule.meshletBuffer.getMeshletCullObjectBuffer();
		if (!meshletCullStreamActive && m_sceneView.drawMeshHandleCount > 0u)
		{
			safeCount = std::min(safeCount, m_sceneView.drawMeshHandleCount);
		}
		else if (!meshletCullStreamActive && m_sceneView.meshHandleCount > 0u)
		{
			safeCount = std::min(safeCount, m_sceneView.meshHandleCount);
		}
		if (m_visibilityInputs.overlayObjectCount > 0u)
		{
			safeCount = std::min(safeCount, m_visibilityInputs.overlayObjectCount);
		}
		safeCount = std::min(safeCount, kMaxReasonableGPUDrivenObjectCount);
		return safeCount;
	}

	rhi::TextureFormat GPUDrivenRenderer::getIBLEnvironmentFormat() const
	{
		return m_lightingModule.iblEnvironmentFormat;
	}

	void GPUDrivenRenderer::recordDepthPrepassVisibilitySource(bool usedPreviousFrameIndirect,
	                                                           bool usedSortedBootstrap,
	                                                           uint32_t previousObjectCount,
	                                                           uint32_t opaqueMaxDrawCount,
	                                                           uint32_t alphaMaxDrawCount)
	{
		m_runtimeStats.visibilityDiagnostics.depthUsesPreviousFrameIndirect = usedPreviousFrameIndirect;
		m_runtimeStats.visibilityDiagnostics.depthUsesSortedBootstrap = usedSortedBootstrap;
		m_runtimeStats.visibilityDiagnostics.previousGPUCullingObjectCount = previousObjectCount;
		m_runtimeStats.visibilityDiagnostics.sameFrameOpaqueCapacity =
			std::max(m_runtimeStats.visibilityDiagnostics.sameFrameOpaqueCapacity, opaqueMaxDrawCount);
		m_runtimeStats.visibilityDiagnostics.sameFrameAlphaCapacity =
			std::max(m_runtimeStats.visibilityDiagnostics.sameFrameAlphaCapacity, alphaMaxDrawCount);
	}

	void GPUDrivenRenderer::recordGBufferVisibilityPatch(bool patched, uint32_t opaqueCapacity, uint32_t alphaCapacity)
	{
		m_runtimeStats.visibilityDiagnostics.gbufferOpaqueAlphaPatchDispatched = patched;
		if (patched)
		{
			m_runtimeStats.visibilityDiagnostics.sameFrameOpaqueCapacity = opaqueCapacity;
			m_runtimeStats.visibilityDiagnostics.sameFrameAlphaCapacity = alphaCapacity;
		}
	}

	void GPUDrivenRenderer::recordGBufferRawVisibilitySource(bool usedRawCullingStream, uint32_t objectCount)
	{
		m_runtimeStats.visibilityDiagnostics.gbufferUsesRawCullingStream = usedRawCullingStream;
		if (usedRawCullingStream)
		{
			m_runtimeStats.visibilityDiagnostics.sameFrameOpaqueCapacity = objectCount;
			m_runtimeStats.visibilityDiagnostics.sameFrameAlphaCapacity = objectCount;
		}
	}

	void GPUDrivenRenderer::recordForwardVisibilityPatch(bool patched,
	                                                     uint32_t transparentCapacity,
	                                                     uint32_t)
	{
		m_runtimeStats.visibilityDiagnostics.transparentPatchDispatched = patched;
		m_runtimeStats.visibilityDiagnostics.sameFrameTransparentCapacity = patched ? transparentCapacity : 0u;
		m_runtimeStats.visibilityDiagnostics.transparentCapacityOverflow =
			transparentCapacity > m_runtimeStats.visibilityDiagnostics.maxMobileTransparentDraws;
	}

	void GPUDrivenRenderer::initLightingResources()
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.InitLightingResources");
		m_lightingModule.lightResources.init(getRHIDevice(),
		                      GPUDrivenLightResources::CreateInfo{
			                      .maxPointLights = 256,
			                      .maxSpotLights = 128,
			                      .frameCount = getFrameSlotCount(),
		                      });

		const uint32_t frameCount = getFrameSlotCount();
		// Shared linear-clamp sampler as an owned RHI handle; createSampler registers it in
		// the resource table for the combinedImageSampler ArgumentWrites of the lighting set.
		m_linearClampSamplerHandle = getRHIDevice().createSampler(rhi::SamplerDesc{
			.magFilter = rhi::Filter::linear,
			.minFilter = rhi::Filter::linear,
			.mipmapMode = rhi::MipmapMode::linear,
			.addressModeU = rhi::AddressMode::clampToEdge,
			.addressModeV = rhi::AddressMode::clampToEdge,
			.addressModeW = rhi::AddressMode::clampToEdge,
			.debugName = "GPUDriven.linearClampSampler",
		});
		// Tiling repeat sampler for glTF bindless material textures in RT/PT kernels
		// (matches RenderDevice's raster MaterialSampler so UV > 1 / < 0 wrap instead of streaking).
		m_linearRepeatSamplerHandle = getRHIDevice().createSampler(rhi::SamplerDesc{
			.magFilter = rhi::Filter::linear,
			.minFilter = rhi::Filter::linear,
			.mipmapMode = rhi::MipmapMode::linear,
			.addressModeU = rhi::AddressMode::repeat,
			.addressModeV = rhi::AddressMode::repeat,
			.addressModeW = rhi::AddressMode::repeat,
			.debugName = "GPUDriven.linearRepeatSampler",
		});
		// Manual PCF must compare individual depth texels. Filtering depth first and then
		// comparing is not PCF and makes the result depend on sub-texel sampling phase.
		m_shadowModule.shadowPointClampSamplerHandle = getRHIDevice().createSampler(rhi::SamplerDesc{
			.magFilter = rhi::Filter::nearest,
			.minFilter = rhi::Filter::nearest,
			.mipmapMode = rhi::MipmapMode::nearest,
			.addressModeU = rhi::AddressMode::clampToEdge,
			.addressModeV = rhi::AddressMode::clampToEdge,
			.addressModeW = rhi::AddressMode::clampToEdge,
			.minLod = 0.0f,
			.maxLod = 0.0f,
			.debugName = "GPUDriven.shadowPointClampSampler",
		});
		// IBL samplers are created later in initIBLResources(); their handles are registered
		// lazily on first use in updateLightingArgumentTable.

		// lighting-input set (set LSetTextures): combined image samplers + light buffers + IBL.
		const std::array<ArgumentLayoutEntry, 12> lightingEntries{
			{
				ArgumentLayoutEntry{
					.binding = shaderio::LBindTextures, .visibility = rhi::ShaderStage::fragment,
					.type = rhi::BindlessResourceType::sampledTexture, .count = kGPUDrivenLightPassTextureCount
				},
				ArgumentLayoutEntry{
					.binding = shaderio::LBindShadowMap, .visibility = rhi::ShaderStage::fragment,
					.type = rhi::BindlessResourceType::sampledTexture, .count = 1
				},
				ArgumentLayoutEntry{
					.binding = 2, .visibility = rhi::ShaderStage::fragment,
					.type = rhi::BindlessResourceType::storageBuffer, .count = 1
				},
				ArgumentLayoutEntry{
					.binding = 3, .visibility = rhi::ShaderStage::fragment,
					.type = rhi::BindlessResourceType::storageBuffer, .count = 1
				},
				ArgumentLayoutEntry{
					.binding = 4, .visibility = rhi::ShaderStage::fragment,
					.type = rhi::BindlessResourceType::uniformBuffer, .count = 1
				},
				ArgumentLayoutEntry{
					.binding = 5, .visibility = rhi::ShaderStage::fragment,
					.type = rhi::BindlessResourceType::storageBuffer, .count = 1
				},
				ArgumentLayoutEntry{
					.binding = 6, .visibility = rhi::ShaderStage::fragment,
					.type = rhi::BindlessResourceType::storageBuffer, .count = 1
				},
				ArgumentLayoutEntry{
					.binding = 7, .visibility = rhi::ShaderStage::fragment,
					.type = rhi::BindlessResourceType::uniformBuffer, .count = 1
				},
				ArgumentLayoutEntry{
					.binding = 8, .visibility = rhi::ShaderStage::fragment,
					.type = rhi::BindlessResourceType::storageBuffer, .count = 1
				},
				ArgumentLayoutEntry{
					.binding = shaderio::LBindIBLIrradiance, .visibility = rhi::ShaderStage::fragment,
					.type = rhi::BindlessResourceType::sampledTexture, .count = 1
				},
				ArgumentLayoutEntry{
					.binding = shaderio::LBindIBLPrefiltered, .visibility = rhi::ShaderStage::fragment,
					.type = rhi::BindlessResourceType::sampledTexture, .count = 1
				},
				ArgumentLayoutEntry{
					.binding = shaderio::LBindIBLBrdfLut, .visibility = rhi::ShaderStage::fragment,
					.type = rhi::BindlessResourceType::sampledTexture, .count = 1
				},
			}
		};
		std::vector<ArgumentLayoutEntry> backendLightingEntries(
			lightingEntries.begin(), lightingEntries.end());
		if (getRHIDevice().getBackendInfo().type == rhi::BackendType::metal)
		{
			backendLightingEntries.front().type = rhi::BindlessResourceType::sampledImage;
			backendLightingEntries.push_back(ArgumentLayoutEntry{
				.binding = shaderio::LBindSharedTextureSampler,
				.visibility = rhi::ShaderStage::fragment,
				.type = rhi::BindlessResourceType::sampler,
				.count = 1,
			});
		}
		m_lightingModule.lightingArgumentLayout = m_lightingModule.lightingBindings.layout(getRHIDevice(),
			ArgumentLayoutDesc{
				.entries = backendLightingEntries.data(),
				.entryCount = static_cast<uint32_t>(backendLightingEntries.size())
			});

		// lighting-scene set (set LSetScene): camera/postProcess dynamic UBO + lighting UBO.
		// LightCoarseCullingUniforms belongs to set LSetTextures binding 4 above. Keeping
		// an unused set-1 binding here shifts every later Metal buffer index away from
		// Slang's declaration-order ABI.
		const std::array<ArgumentLayoutEntry, 3> sceneEntries{
			{
				ArgumentLayoutEntry{
					.binding = shaderio::LBindCamera, .visibility = rhi::ShaderStage::allGraphics,
					.type = rhi::BindlessResourceType::uniformBufferDynamic, .count = 1
				},
				ArgumentLayoutEntry{
					.binding = shaderio::LBindLighting, .visibility = rhi::ShaderStage::fragment,
					.type = rhi::BindlessResourceType::uniformBuffer, .count = 1
				},
				ArgumentLayoutEntry{
					.binding = shaderio::LBindPostProcess, .visibility = rhi::ShaderStage::fragment,
					.type = rhi::BindlessResourceType::uniformBufferDynamic, .count = 1
				},
			}
		};
		m_lightingModule.lightingSceneArgumentLayout = m_lightingModule.lightingBindings.layout(getRHIDevice(),
			ArgumentLayoutDesc{
				.entries = sceneEntries.data(), .entryCount = static_cast<uint32_t>(sceneEntries.size())
			});

#ifdef DEMO_HAS_DXC_FINAL_SPIRV
		if (getRHIDevice().getBackendInfo().type == rhi::BackendType::vulkan)
		{
			constexpr uint32_t kDxcSamplerBinding = 12u;
			const std::array<ArgumentLayoutEntry, 2> finalColorEntries{
				{
					{shaderio::LBindTextures, rhi::ShaderStage::fragment,
					 rhi::BindlessResourceType::sampledImage, kGPUDrivenLightPassTextureCount},
					{kDxcSamplerBinding, rhi::ShaderStage::fragment,
					 rhi::BindlessResourceType::sampler, kGPUDrivenLightPassTextureCount},
				}
			};
			m_postProcessModule.finalColorInputArgumentLayout = m_lightingModule.lightingBindings.layout(getRHIDevice(),
				ArgumentLayoutDesc{
					.entries = finalColorEntries.data(),
					.entryCount = static_cast<uint32_t>(finalColorEntries.size())
				});
			m_postProcessModule.finalColorInputArgumentTables.assign(frameCount, rhi::ArgumentTableHandle{});
			for (uint32_t i = 0; i < frameCount; ++i)
			{
				m_postProcessModule.finalColorInputArgumentTables[i] = m_lightingModule.lightingBindings.persistent(getRHIDevice(),
					m_postProcessModule.finalColorInputArgumentLayout, "gpu-driven-final-color-dxc-input");
			}
		}
#endif
		const std::array<ArgumentLayoutEntry, 9> cullingEntries{
			{
				ArgumentLayoutEntry{
					.binding = 0, .visibility = rhi::ShaderStage::compute,
					.type = rhi::BindlessResourceType::storageBuffer, .count = 1
				},
				ArgumentLayoutEntry{
					.binding = 1, .visibility = rhi::ShaderStage::compute,
					.type = rhi::BindlessResourceType::storageBuffer, .count = 1
				},
				ArgumentLayoutEntry{
					.binding = 2, .visibility = rhi::ShaderStage::compute,
					.type = rhi::BindlessResourceType::storageBuffer, .count = 1
				},
				ArgumentLayoutEntry{
					.binding = 3, .visibility = rhi::ShaderStage::compute,
					.type = rhi::BindlessResourceType::storageBuffer, .count = 1
				},
				ArgumentLayoutEntry{
					.binding = 4, .visibility = rhi::ShaderStage::compute,
					.type = rhi::BindlessResourceType::uniformBuffer, .count = 1
				},
				ArgumentLayoutEntry{
					.binding = 5, .visibility = rhi::ShaderStage::compute,
					.type = rhi::BindlessResourceType::uniformBuffer, .count = 1
				},
				ArgumentLayoutEntry{
					.binding = 6, .visibility = rhi::ShaderStage::compute,
					.type = rhi::BindlessResourceType::storageBuffer, .count = 1
				},
				ArgumentLayoutEntry{
					.binding = 7, .visibility = rhi::ShaderStage::compute,
					.type = rhi::BindlessResourceType::storageBuffer, .count = 1
				},
				ArgumentLayoutEntry{
					.binding = 8, .visibility = rhi::ShaderStage::compute,
					.type = rhi::BindlessResourceType::storageBuffer, .count = 1
				},
			}
		};
		m_lightingModule.lightCoarseCullingArgumentLayout = m_lightingModule.lightingBindings.layout(getRHIDevice(),
			ArgumentLayoutDesc{
				.entries = cullingEntries.data(), .entryCount = static_cast<uint32_t>(cullingEntries.size())
			});

		// Owned RHI ArgumentTables for the lighting-input set. The buffer bindings (2-8) come from
		// stable GPUDrivenLightResources buffers; mirror them as owned=false handles. The image
		// bindings are written per-frame in updateLightingArgumentTable (views change on resize).
		m_lightingModule.lightingInputArgumentTables.assign(frameCount, rhi::ArgumentTableHandle{});
		m_lightingModule.lightOpaqueInputArgumentTables.assign(frameCount, rhi::ArgumentTableHandle{});
		m_reconstructionModule.taaResolveInputArgumentTables.assign(frameCount, rhi::ArgumentTableHandle{});
		m_postProcessModule.bloomPrefilterArgumentTables.assign(frameCount, rhi::ArgumentTableHandle{});
		m_postProcessModule.bloomStepInputArgumentTables.assign(frameCount, std::array<rhi::ArgumentTableHandle, 4>{});
		for (uint32_t i = 0; i < frameCount; ++i)
		{
			m_lightingModule.lightingInputArgumentTables[i] =
				m_lightingModule.lightingBindings.persistent(getRHIDevice(), m_lightingModule.lightingArgumentLayout, "gpu-driven-lighting-input");
			m_lightingModule.lightOpaqueInputArgumentTables[i] =
				m_lightingModule.lightingBindings.persistent(getRHIDevice(), m_lightingModule.lightingArgumentLayout,
				                                        "gpu-driven-lighting-opaque-input");
			m_reconstructionModule.taaResolveInputArgumentTables[i] =
				m_lightingModule.lightingBindings.persistent(getRHIDevice(), m_lightingModule.lightingArgumentLayout,
				                                        "gpu-driven-taa-resolve-input");
			m_postProcessModule.bloomPrefilterArgumentTables[i] =
				m_lightingModule.lightingBindings.persistent(getRHIDevice(), m_lightingModule.lightingArgumentLayout,
                                        "gpu-driven-lighting-bloom-prefilter-input");

			for (uint32_t step = 0; step < 4u; ++step)
			{
				m_postProcessModule.bloomStepInputArgumentTables[i][step] =
					m_lightingModule.lightingBindings.persistent(getRHIDevice(), m_lightingModule.lightingArgumentLayout,
					                                        "gpu-driven-bloom-step-input");
			}

			// Buffer bindings 2-8 come from stable light-resource buffers; register + write once.
			const std::array<rhi::BufferHandle, 7> inputBuffers{
				{
					m_lightingModule.lightResources.getPointLightBuffer(i),
					m_lightingModule.lightResources.getPointCoarseBoundsBuffer(i),
					m_lightingModule.lightResources.getCoarseUniformBuffer(i),
					m_lightingModule.lightResources.getClusterCountsBuffer(i),
					m_lightingModule.lightResources.getClusterIndicesBuffer(i),
					m_lightingModule.lightResources.getClusteredUniformBuffer(i),
					m_lightingModule.lightResources.getSpotLightBuffer(i),
				}
			};
			const std::array<uint32_t, 7> inputBindings{{2, 3, 4, 5, 6, 7, 8}};
			const std::array<rhi::ArgumentType, 7> inputTypes{
				{
					rhi::ArgumentType::storageBuffer, rhi::ArgumentType::storageBuffer,
					rhi::ArgumentType::uniformBuffer,
					rhi::ArgumentType::storageBuffer, rhi::ArgumentType::storageBuffer,
					rhi::ArgumentType::uniformBuffer,
					rhi::ArgumentType::storageBuffer,
				}
			};
			const std::array<uint64_t, 7> inputSizes{
				{
					0, 0, sizeof(shaderio::LightCoarseCullingUniforms), 0, 0, sizeof(shaderio::ClusteredLightUniforms),
					0,
				}
			};
			std::array<rhi::ArgumentWrite, 7> inputWrites{};
			for (uint32_t b = 0; b < 7u; ++b)
			{
				inputWrites[b] = rhi::ArgumentWrite{
					.binding = inputBindings[b], .type = inputTypes[b], .buffer = inputBuffers[b], .size = inputSizes[b]
				};
			}
			for (uint32_t step = 0; step < 4u; ++step)
			{
				m_renderer.updateArgumentTable(m_postProcessModule.bloomStepInputArgumentTables[i][step], inputWrites.data(),
				                               static_cast<uint32_t>(inputWrites.size()));
			}
			m_renderer.updateArgumentTable(m_reconstructionModule.taaResolveInputArgumentTables[i], inputWrites.data(),
			                               static_cast<uint32_t>(inputWrites.size()));
			m_renderer.updateArgumentTable(m_lightingModule.lightingInputArgumentTables[i], inputWrites.data(),
			                               static_cast<uint32_t>(inputWrites.size()));
			m_renderer.updateArgumentTable(m_lightingModule.lightOpaqueInputArgumentTables[i], inputWrites.data(),
			                               static_cast<uint32_t>(inputWrites.size()));
			m_renderer.updateArgumentTable(m_postProcessModule.bloomPrefilterArgumentTables[i], inputWrites.data(),
			                               static_cast<uint32_t>(inputWrites.size()));
		}

		// Owned RHI ArgumentTables for the coarse-culling set (point/spot + clustered). The 9
		// light-resource buffers are stable after init (GPUDrivenLightResources has no resize),
		// so mirror them as RHI handles and write each table once here instead of per-frame.
		m_lightingModule.lightCoarseCullingArgumentTables.assign(frameCount, rhi::ArgumentTableHandle{});
		m_lightingModule.lightCoarseCullingBufferHandles.clear();
		m_lightingModule.lightCoarseCullingBufferHandles.reserve(frameCount * 9u);
		for (uint32_t i = 0; i < frameCount; ++i)
		{
			m_lightingModule.lightCoarseCullingArgumentTables[i] =
				m_lightingModule.lightingBindings.persistent(getRHIDevice(), m_lightingModule.lightCoarseCullingArgumentLayout,
				                                         "gpu-driven-light-coarse-culling");

			const std::array<rhi::BufferHandle, 9> cullBuffers{
				{
					m_lightingModule.lightResources.getPointLightBuffer(i),
					m_lightingModule.lightResources.getSpotLightBuffer(i),
					m_lightingModule.lightResources.getPointCoarseBoundsBuffer(i),
					m_lightingModule.lightResources.getSpotCoarseBoundsBuffer(i),
					m_lightingModule.lightResources.getCoarseUniformBuffer(i),
					m_lightingModule.lightResources.getClusteredUniformBuffer(i),
					m_lightingModule.lightResources.getClusterCountsBuffer(i),
					m_lightingModule.lightResources.getClusterIndicesBuffer(i),
					m_lightingModule.lightResources.getClusterStatsBuffer(i),
				}
			};
			const std::array<uint64_t, 9> cullSizes{
				{
					0, 0, 0, 0,
					sizeof(shaderio::LightCoarseCullingUniforms),
					sizeof(shaderio::ClusteredLightUniforms),
					0, 0,
					sizeof(GPUDrivenLightResources::ClusterStats),
				}
			};
			std::array<rhi::ArgumentWrite, 9> cullWrites{};
			for (uint32_t b = 0; b < 9u; ++b)
			{
				m_lightingModule.lightCoarseCullingBufferHandles.push_back(cullBuffers[b]);
				const bool writableStorage =
					b == 2u || b == 3u || b == 6u || b == 7u || b == 8u;
				cullWrites[b] = rhi::ArgumentWrite{
					.binding = b,
					.type = (b == 4 || b == 5) ? rhi::ArgumentType::uniformBuffer : rhi::ArgumentType::storageBuffer,
					.buffer = cullBuffers[b],
					.size = cullSizes[b],
					.accessIntent = writableStorage
						                ? rhi::ArgumentAccessIntent::readWrite
						                : rhi::ArgumentAccessIntent::sampledRead,
				};
			}
			m_renderer.updateArgumentTable(m_lightingModule.lightCoarseCullingArgumentTables[i], cullWrites.data(),
			                               static_cast<uint32_t>(cullWrites.size()));
		}

		// Owned RHI ArgumentTables for the lighting-scene set (camera/postProcess dynamic UBO +
		// lighting UBO). Written once below from stable buffers; dynamic offsets supplied
		// at bind time via setDynamicBuffer.
		m_lightingModule.lightingSceneArgumentTables.assign(frameCount, rhi::ArgumentTableHandle{});
		for (uint32_t i = 0; i < frameCount; ++i)
		{
			m_lightingModule.lightingSceneArgumentTables[i] =
				m_lightingModule.lightingBindings.persistent(getRHIDevice(), m_lightingModule.lightingSceneArgumentLayout, "gpu-driven-lighting-scene");

			const rhi::BufferHandle transientHandle = m_renderer.getTransientBufferHandle(i);
			const rhi::BufferHandle lightingHandle = m_lightingModule.lightResources.getLightingUniformBuffer(i);

			const std::array<rhi::ArgumentWrite, 3> sceneWrites{
				{
					rhi::ArgumentWrite{
						.binding = shaderio::LBindCamera, .type = rhi::ArgumentType::uniformBuffer,
						.buffer = transientHandle, .size = sizeof(shaderio::CameraUniforms)
					},
					rhi::ArgumentWrite{
						.binding = shaderio::LBindLighting, .type = rhi::ArgumentType::uniformBuffer,
						.buffer = lightingHandle, .size = sizeof(shaderio::LightingUniforms)
					},
					rhi::ArgumentWrite{
						.binding = shaderio::LBindPostProcess, .type = rhi::ArgumentType::uniformBuffer,
						.buffer = transientHandle, .size = sizeof(shaderio::PostProcessUniforms)
					},
				}
			};
			m_renderer.updateArgumentTable(m_lightingModule.lightingSceneArgumentTables[i], sceneWrites.data(),
			                               static_cast<uint32_t>(sceneWrites.size()));
		}

		m_lightingModule.lightPipelineArgumentLayouts = {m_lightingModule.lightingArgumentLayout, m_lightingModule.lightingSceneArgumentLayout};
		m_postProcessModule.finalColorPipelineArgumentLayouts = {
			m_postProcessModule.finalColorInputArgumentLayout, m_lightingModule.lightingSceneArgumentLayout};
		syncClusteredLightCullingPassBindings(getCurrentFrameIndexHint());
		syncPostProcessPassBindings(getCurrentFrameIndexHint());
	}

	void GPUDrivenRenderer::shutdownLightingResources()
	{
		if (m_renderer.hasRHIDevice()) m_lightingModule.lightingBindings.shutdown(getRHIDevice());
		if (m_lightingModule.clusteredLightCullingPass != nullptr)
		{
			m_lightingModule.clusteredLightCullingPass->setBindings({});
		}
		if (m_reconstructionModule.taaResolvePass != nullptr)
		{
			m_reconstructionModule.taaResolvePass->setView({});
		}
		if (m_postProcessModule.bloomPrefilterPass != nullptr)
		{
			m_postProcessModule.bloomPrefilterPass->setBindings({});
		}
		if (m_postProcessModule.bloomDownsamplePass != nullptr)
		{
			m_postProcessModule.bloomDownsamplePass->setBindings({});
		}
		if (m_postProcessModule.finalColorPass != nullptr)
		{
			m_postProcessModule.finalColorPass->setBindings({});
		}
		if (!m_linearClampSamplerHandle.isNull())
		{
			getRHIDevice().destroySampler(m_linearClampSamplerHandle);
		}
		if (!m_linearRepeatSamplerHandle.isNull())
		{
			getRHIDevice().destroySampler(m_linearRepeatSamplerHandle);
		}
		if (!m_shadowModule.shadowPointClampSamplerHandle.isNull())
		{
			getRHIDevice().destroySampler(m_shadowModule.shadowPointClampSamplerHandle);
		}
		m_lightingModule.lightingInputBufferHandles.clear();
		m_lightingModule.lightingSceneArgumentTables.clear();
		m_lightingModule.lightingInputArgumentTables.clear();
		m_lightingModule.lightOpaqueInputArgumentTables.clear();
		m_postProcessModule.bloomPrefilterArgumentTables.clear();
		m_postProcessModule.bloomStepInputArgumentTables.clear();
		m_reconstructionModule.taaResolveInputArgumentTables.clear();
		m_postProcessModule.finalColorInputArgumentTables.clear();
		m_lightingModule.lightingArgumentLayout = {};
		m_postProcessModule.finalColorInputArgumentLayout = {};
		m_lightingModule.lightingSceneArgumentLayout = {};
		m_linearClampSamplerHandle = {};
		m_linearRepeatSamplerHandle = {};
		m_shadowModule.shadowPointClampSamplerHandle = {};
		m_lightingModule.iblCubeSamplerHandle = {};
		m_lightingModule.iblLutSamplerHandle = {};
		m_lightingModule.lightCoarseCullingBufferHandles.clear();
		m_lightingModule.lightCoarseCullingArgumentTables.clear();
		m_lightingModule.lightCoarseCullingArgumentLayout = {};
		m_lightingModule.lightPipelineArgumentLayouts = {};
		m_postProcessModule.finalColorPipelineArgumentLayouts = {};
		m_lightingModule.lightResources.deinit();
		m_lightingModule.gpuDrivenPointLights.clear();
		m_lightingModule.gpuDrivenSpotLights.clear();
	}

	void GPUDrivenRenderer::initIBLResources()
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.InitIBLResources");
		shutdownIBLResources();
		m_lightingModule.iblEnvironmentPath = kGPUDrivenDefaultIBLEnvironmentPath;
		m_lightingModule.iblEnvironmentStatus = "Using flat ambient fallback";
		m_lightingModule.iblUsingFallback = true;

		const auto initFallbackSplitSumResources = [&]()
		{
			IBLResources::CreateInfo fallbackInfo{
				.cubeMapSize = 128,
				.dfgLUTSize = 256,
			};
			executeUploadCommand([&](rhi::CommandBuffer& cmdBuffer)
			{
				m_lightingModule.iblResources.init(getRHIDevice(),
				                    cmdBuffer,
				                    fallbackInfo);
			});
		};

		Ktx2Loader loader;
		Ktx2Loader::Ktx2Texture texture{};
		const std::filesystem::path path(kGPUDrivenDefaultIBLEnvironmentPath);
		if (!std::filesystem::exists(path))
		{
			m_lightingModule.iblEnvironmentStatus = "KTX2 environment not found: " + path.string();
			LOGW("%s", m_lightingModule.iblEnvironmentStatus.c_str());
			initFallbackSplitSumResources();
			return;
		}
		if (!loader.load(path, texture) || texture.data.empty() || texture.width == 0 || texture.height == 0)
		{
			m_lightingModule.iblEnvironmentStatus = "Failed to load GPUDriven IBL KTX2: " + loader.getLastError();
			LOGW("%s", m_lightingModule.iblEnvironmentStatus.c_str());
			initFallbackSplitSumResources();
			return;
		}

		const rhi::TextureDesc environmentDesc{
			.dimension = rhi::TextureDimension::e2D,
			.format = texture.format,
			.usage = rhi::TextureUsageFlags::sampled | rhi::TextureUsageFlags::transferDst,
			.extent = {texture.width, texture.height, 1},
			.mipLevels = std::max(1u, texture.mipLevels),
			.arrayLayers = 1,
			.debugName = "IBL_Environment",
		};
		const uint32_t environmentMipLevels = environmentDesc.mipLevels;
		bool footprintValid = texture.mipOffsets.size() >= environmentMipLevels &&
			texture.mipSizes.size() >= environmentMipLevels;
		for (uint32_t level = 0u; footprintValid && level < environmentMipLevels; ++level)
		{
			const uint64_t offset = texture.mipOffsets[level];
			const uint64_t declaredBytes = texture.mipSizes[level];
			const rhi::BufferTextureCopyDesc region{
				.bufferOffset = offset,
				.aspect = rhi::TextureAspect::color,
				.mipLevel = level,
				.layerCount = 1u,
				.width = textureUploadMipExtent(texture.width, level),
				.height = textureUploadMipExtent(texture.height, level),
				.depth = 1u,
			};
			const TextureUploadValidationResult validation = validateTextureUploadRegion(
				environmentDesc,
				region,
				0u,
				static_cast<uint64_t>(texture.data.size()),
				static_cast<uint64_t>(texture.data.size()));
			footprintValid = declaredBytes != 0u && offset <= texture.data.size() &&
				declaredBytes <= texture.data.size() - offset && validation.valid() &&
				validation.requiredBytes <= declaredBytes;
		}
		if (!footprintValid)
		{
			m_lightingModule.iblEnvironmentStatus = "Rejected GPUDriven IBL KTX2 texture footprint";
			LOGW("%s", m_lightingModule.iblEnvironmentStatus.c_str());
			initFallbackSplitSumResources();
			return;
		}

		m_lightingModule.iblEnvironmentImage = getRHIDevice().createTexture(environmentDesc);
		const rhi::TextureHandle environmentImageHandle = m_lightingModule.iblEnvironmentImage;
		executeUploadCommand([&](rhi::CommandBuffer& cmdBuffer)
		{
			BatchUploadContext upload;
			upload.init(getRHIDevice(), static_cast<uint64_t>(texture.data.size()));
			const BatchUploadContext::Slice slice = upload.allocate(texture.data.size(), 1u);
			const std::span<const std::byte> payload{
				reinterpret_cast<const std::byte*>(texture.data.data()), texture.data.size()};
			upload.copyToSlices(std::span<const BatchUploadContext::Slice>(&slice, 1),
			                    std::span<const std::span<const std::byte>>(&payload, 1));
			const rhi::TextureBarrier initBarrier{
				.texture = environmentImageHandle,
				.before = rhi::ResourceState::Undefined,
				.after = rhi::ResourceState::TransferDst,
				.range = {
					.aspect = rhi::TextureAspect::color,
					.baseMipLevel = 0,
					.levelCount = std::max(1u, texture.mipLevels),
					.baseArrayLayer = 0,
					.layerCount = 1
				},
			};
			cmdBuffer.resourceBarrier(std::span{&initBarrier, 1}, {});
			for (uint32_t level = 0; level < environmentMipLevels; ++level)
			{
				const uint64_t offset = texture.mipOffsets[level];
				rhi::BufferTextureCopyDesc region{
					.bufferOffset = offset,
					.texture = environmentImageHandle,
					.aspect = rhi::TextureAspect::color,
					.mipLevel = level,
					.baseArrayLayer = 0,
					.layerCount = 1,
					.width = textureUploadMipExtent(texture.width, level),
					.height = textureUploadMipExtent(texture.height, level),
					.depth = 1,
				};
				const TextureUploadValidationResult recorded = upload.recordTextureUpload(
					slice, environmentImageHandle, environmentDesc, region);
				ASSERT(recorded.valid(), "Preflighted IBL KTX mip changed before command recording");
			}
			upload.executeUploads(cmdBuffer);
			rhi::TextureBarrier sampleBarrier = initBarrier;
			sampleBarrier.before = rhi::ResourceState::TransferDst;
			sampleBarrier.after = rhi::ResourceState::ShaderRead;
			cmdBuffer.resourceBarrier(std::span{&sampleBarrier, 1}, {});
			rhi::BufferHandle staging = upload.releaseStagingBuffer();
			if (!staging.isNull())
			{
				m_gpuDrivenRhiStagingBuffers.push_back(staging);
			}
		});

		m_lightingModule.iblEnvironmentView = getRHIDevice().createTextureView(rhi::TextureViewCreateDesc{
			.image = m_lightingModule.iblEnvironmentImage,
			.format = texture.format,
			.viewType = rhi::ImageViewType::e2D,
			.aspect = rhi::TextureAspect::color,
			.levelCount = std::max(1u, texture.mipLevels),
			.layerCount = 1,
		});
		m_lightingModule.iblEnvironmentFormat = texture.format;
		m_lightingModule.iblEnvironmentExtent = {texture.width, texture.height};
		m_lightingModule.iblEnvironmentMipCount = std::max(1u, texture.mipLevels);
		m_lightingModule.iblEnvironmentEstimatedBytes = static_cast<uint64_t>(texture.data.size());
		m_lightingModule.iblEnvironmentLoaded = true;
		m_lightingModule.iblUsingFallback = false;
		IBLResources::CreateInfo iblCreateInfo{
			.cubeMapSize = 128,
			.dfgLUTSize = 256,
			.sourceEnvironmentView = m_lightingModule.iblEnvironmentView,
			.sourceWidth = texture.width,
			.sourceHeight = texture.height,
			.sourceMipCount = std::max(1u, texture.mipLevels),
		};
		executeUploadCommand([&](rhi::CommandBuffer& cmdBuffer)
		{
			m_lightingModule.iblResources.init(getRHIDevice(),
			                    cmdBuffer,
			                    iblCreateInfo);
		});

		m_lightingModule.iblEnvironmentStatus = m_lightingModule.iblResources.isSplitSumReady()
			                         ? "Loaded GPUDriven equirect HDR KTX2 with split-sum IBL"
			                         : "Loaded GPUDriven equirect HDR KTX2; split-sum IBL unavailable";
		LOGI("Loaded GPUDriven equirect IBL %s (%ux%u, %u mips, %.2f MiB); split-sum %s",
		     m_lightingModule.iblEnvironmentPath.c_str(),
		     m_lightingModule.iblEnvironmentExtent.width,
		     m_lightingModule.iblEnvironmentExtent.height,
		     m_lightingModule.iblEnvironmentMipCount,
		     static_cast<double>(m_lightingModule.iblEnvironmentEstimatedBytes) / (1024.0 * 1024.0),
		     m_lightingModule.iblResources.isSplitSumReady() ? "ready" : "unavailable");
	}

	void GPUDrivenRenderer::shutdownIBLResources()
	{
		m_lightingModule.iblResources.deinit();
		if (!m_lightingModule.iblEnvironmentView.isNull())
		{
			getRHIDevice().destroyTextureView(m_lightingModule.iblEnvironmentView);
			m_lightingModule.iblEnvironmentView = {};
		}
		if (!m_lightingModule.iblEnvironmentImage.isNull())
		{
			getRHIDevice().destroyTexture(m_lightingModule.iblEnvironmentImage);
			m_lightingModule.iblEnvironmentImage = {};
		}
		m_lightingModule.iblEnvironmentFormat = rhi::TextureFormat::undefined;
		m_lightingModule.iblEnvironmentExtent = {};
		m_lightingModule.iblEnvironmentMipCount = 0;
		m_lightingModule.iblEnvironmentEstimatedBytes = 0;
		m_lightingModule.iblEnvironmentLoaded = false;
		m_lightingModule.cachedIBLEnvironmentEnabled = false;
		m_lightingModule.iblUsingFallback = true;
		for (rhi::BufferHandle staging : m_gpuDrivenRhiStagingBuffers)
		{
			if (!staging.isNull())
			{
				getRHIDevice().destroyBuffer(staging);
			}
		}
		m_gpuDrivenRhiStagingBuffers.clear();
	}

	void GPUDrivenRenderer::initPhase7Resources()
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.InitPostProcessResources");
		shutdownPhase7Resources();

		if (!m_renderer.hasRHIDevice())
		{
			return;
		}
		const uint32_t frameCount = getFrameSlotCount();

		// AO set: 2 sampled images + 1 storage image (compute). RHI ArgumentLayout + per-frame
		// owned ArgumentTables (AO trace + denoise). SSR set is already an RHI ArgumentLayout
		// (per-frame temporary argument table via acquireSSRTempArgumentTable).
		const std::array<ArgumentLayoutEntry, 3> aoLayoutEntries{
			{
				{0, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
				{1, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
				{2, rhi::ShaderStage::compute, rhi::BindlessResourceType::storageTexture, 1},
			}
		};
		m_screenSpaceModule.aoArgumentLayout = m_screenSpaceModule.screenBindings.layout(getRHIDevice(),
			ArgumentLayoutDesc{
				.entries = aoLayoutEntries.data(), .entryCount = static_cast<uint32_t>(aoLayoutEntries.size())
			});

		const std::array<ArgumentLayoutEntry, 7> ssrLayoutEntries{
			{
				{0, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
				{1, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
				{2, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
				{3, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, 1},
				{4, rhi::ShaderStage::compute, rhi::BindlessResourceType::storageTexture, 1},
				{5, rhi::ShaderStage::compute, rhi::BindlessResourceType::uniformBuffer, 1},
				// Hi-Z depth pyramid mip array for the experimental Hi-Z SSR march
				// (ssr_trace.slang kUseHiZMarch); mirrors the GPU-culling pyramid binding.
				{6, rhi::ShaderStage::compute, rhi::BindlessResourceType::sampledImage, shaderio::LDepthPyramidMaxMips},
			}
		};
		m_screenSpaceModule.ssrLayoutHandle = m_screenSpaceModule.screenBindings.layout(getRHIDevice(),
			ArgumentLayoutDesc{
				.entries = ssrLayoutEntries.data(), .entryCount = static_cast<uint32_t>(ssrLayoutEntries.size())
			});

		// Per-frame owned ArgumentTables for AO trace + denoise (written in updatePhase7Descriptors).
		// SSR denoise shares the same 2-sampled + 1-storage layout shape as the AO sets.
		m_screenSpaceModule.ssrTempArgumentTables.resize(frameCount);
		m_screenSpaceModule.aoArgumentTables.assign(frameCount, rhi::ArgumentTableHandle{});
		m_screenSpaceModule.aoDenoiseArgumentTables.assign(frameCount, rhi::ArgumentTableHandle{});
		m_screenSpaceModule.ssrDenoiseArgumentTables.assign(frameCount, rhi::ArgumentTableHandle{});
		for (uint32_t i = 0; i < frameCount; ++i)
		{
			m_screenSpaceModule.aoArgumentTables[i] = m_screenSpaceModule.screenBindings.persistent(getRHIDevice(), m_screenSpaceModule.aoArgumentLayout, "gpu-driven-ao");
			m_screenSpaceModule.aoDenoiseArgumentTables[i] = m_screenSpaceModule.screenBindings.persistent(getRHIDevice(),
				m_screenSpaceModule.aoArgumentLayout, "gpu-driven-ao-denoise");
			m_screenSpaceModule.ssrDenoiseArgumentTables[i] = m_screenSpaceModule.screenBindings.persistent(getRHIDevice(),
				m_screenSpaceModule.aoArgumentLayout, "gpu-driven-ssr-denoise");
		}
		if (m_useHybridGraph)
		{
			m_reconstructionModule.history.surface.init(getRHIDevice(), frameCount);
			m_radianceCacheModule.radianceCache.initialize(getRHIDevice());
			m_reconstructionModule.signalReconstruction.initialize(m_renderer);
			m_hybridRTModule.rayScheduler.initialize(m_renderer);
			m_hybridRTModule.stochasticDirectLightFeature.initialize(m_renderer);

		}
		resizePhase7Resources();
		syncScreenSpacePassBindings(getCurrentFrameIndexHint());
		syncShadowAtlasPassBindings(getCurrentFrameIndexHint());
	}

	void GPUDrivenRenderer::shutdownPhase7Resources()
	{
		if (m_renderer.hasRHIDevice()) m_screenSpaceModule.screenBindings.shutdown(getRHIDevice());
		m_screenSpaceModule.ssrTempArgumentTables.clear();
		m_screenSpaceModule.ssrLayoutHandle = {};
		if (m_renderer.hasRHIDevice()) m_targets.shutdown(getRHIDevice());
		if (m_useHybridGraph)
		{
			m_reconstructionModule.history.surface.shutdown();
			m_reconstructionModule.signalReconstruction.shutdown(m_renderer);
			m_hybridRTModule.rayScheduler.shutdown(m_renderer);
			m_hybridRTModule.stochasticDirectLightFeature.shutdown(m_renderer);
		}
		m_screenSpaceModule.aoArgumentTables.clear();
		m_screenSpaceModule.aoDenoiseArgumentTables.clear();
		m_screenSpaceModule.ssrDenoiseArgumentTables.clear();
		m_screenSpaceModule.aoArgumentLayout = {};
		m_shadowModule.shadowAtlasAllocatedTiles = 0u;
		syncScreenSpacePassBindings(getCurrentFrameIndexHint());
		syncShadowAtlasPassBindings(getCurrentFrameIndexHint());
	}

	void GPUDrivenRenderer::resizePhase7Resources()
	{
		if (!m_renderer.hasRHIDevice())
		{
			return;
		}
		const rhi::Extent2D sceneExtent = getSceneExtent();
		// RTGI trace + denoise targets scale with rtgiResolutionScale, which defaults to 1.0: at 0.5 a
		// mirror's reflected structure cannot exist above half resolution (measured: 47% of the converged
		// reference's detail, -26% peaks, +3.4% -> -8.7% ROI) no matter how the denoiser is tuned.
		// Furnace mode stays 1.0x for exact readback parity.
		float rtgiScaleSetting = getDDGIConfig().rtgiResolutionScale;
		if (const char* scaleEnv = std::getenv("MGIP_RTGI_SCALE"))
		{
			// Diagnostic: separate "trace resolution" from "reconstruction" on a reflection signal.
			rtgiScaleSetting = std::strtof(scaleEnv, nullptr);
		}
		const float rtgiScale = isRTGIFurnaceEnabled()
			? 1.0f
			: std::clamp(rtgiScaleSetting, 0.5f, 1.0f);
		const auto upload = [this](std::function<void(rhi::CommandBuffer&)> fn)
		{
			executeUploadCommand(std::move(fn));
		};
		const auto change = m_targets.resize(getRHIDevice(), sceneExtent, rtgiScale, upload, m_useHybridGraph);
		if (change == PersistentRenderTargets::Change::none) return;
		if (m_useHybridGraph)
		{
			m_reconstructionModule.history.resetDenoise();
			const auto traceExtent = m_hybridRTModule.targets.rtgiTraceExtent;
			m_reconstructionModule.signalReconstruction.ensureScratchExtent(m_renderer, sceneExtent, traceExtent, upload);
			m_hybridRTModule.rayScheduler.ensureExtent(m_renderer, traceExtent);
			m_hybridRTModule.stochasticDirectLightFeature.ensureExtent(m_renderer, sceneExtent, upload);
			if (change == PersistentRenderTargets::Change::traceOnly) return;
			m_reconstructionModule.history.surface.resize(sceneExtent, upload);
		}
		syncScreenSpacePassBindings(getCurrentFrameIndexHint());
		syncShadowAtlasPassBindings(getCurrentFrameIndexHint());
	}

	rhi::BufferHandle GPUDrivenRenderer::getRTGIInstanceBuffer() const
	{
		return m_rtSceneModule.geometryMaterialDB.getInstanceShadingBuffer();
	}

	rhi::BufferHandle GPUDrivenRenderer::getRTGeometryVertexArena() const
	{
		if (!m_rtSceneModule.geometryMaterialDB.getVertexArena().isNull())
		{
			return m_rtSceneModule.geometryMaterialDB.getVertexArena();
		}
		return getMeshPool().getSharedVertexBufferRHIHandle();
	}

	rhi::BufferHandle GPUDrivenRenderer::getRTGeometryIndexArena() const
	{
		if (!m_rtSceneModule.geometryMaterialDB.getIndexArena().isNull())
		{
			return m_rtSceneModule.geometryMaterialDB.getIndexArena();
		}
		return getMeshPool().getSharedIndexBufferRHIHandle();
	}

	bool GPUDrivenRenderer::isRTGIEnabled() const
	{
		// Fall back to the DDGI path when there is no usable RT pipeline/view or the
		// scene TLAS has not been built (no-RT backend, empty scene).
		return (getDDGIConfig().rtgiEnabled || isRTGIFurnaceEnabled())
			&& !m_hybridRTModule.rtgiPipeline.isNull() && !m_hybridRTModule.targets.rtgiDiffuseRawView.isNull()
			&& m_rtSceneModule.asManager.isValid();
	}

	bool GPUDrivenRenderer::isRTGIFurnaceEnabled() const
	{
		if (!m_useHybridGraph) return false;
		static const bool enabled = std::getenv("MGIP_RTGI_FURNACE") != nullptr;
		// Debug views 7/8 are the in-app white / coloured furnace inspections: they need the
		// uniform environment and the albedo override just like the headless furnace run.
		const int32_t view = getDDGIConfig().rtgiDebugView;
		return enabled || view == 7 || view == 8;
	}

	uint32_t GPUDrivenRenderer::getRTGIFurnaceAlbedoOverride() const
	{
		// 0 = use the real material albedo, 1 = force white, 2 = force strongly tinted.
		const char* value = std::getenv("MGIP_RTGI_FURNACE");
		if (value != nullptr && std::strcmp(value, "hitcolor") == 0)
		{
			return 2u;
		}
		// "hit" forces the white albedo; "hitgray" must keep the real material albedo (that is the
		// whole point of the grey run: verify that albedo actually reaches the bounce chain).
		if (value != nullptr && std::strcmp(value, "hit") == 0)
		{
			return 1u;
		}
		const int32_t view = getDDGIConfig().rtgiDebugView;
		if (view == 7)
		{
			return 1u;
		}
		if (view == 8)
		{
			return 2u;
		}
		return 0u;
	}

	bool GPUDrivenRenderer::isRTGIFurnaceHitMode() const
	{
		static const bool hit = [] {
			const char* value = std::getenv("MGIP_RTGI_FURNACE");
			return value != nullptr
				&& (std::strcmp(value, "hit") == 0 || std::strcmp(value, "hitgray") == 0
				    || std::strcmp(value, "hitcolor") == 0);
		}();
		return hit;
	}

	bool GPUDrivenRenderer::isRTGIFurnaceGrayAlbedo() const
	{
		static const bool gray = [] {
			const char* value = std::getenv("MGIP_RTGI_FURNACE");
			return value != nullptr && std::strcmp(value, "hitgray") == 0;
		}();
		return gray;
	}

	bool GPUDrivenRenderer::isRTGIFurnaceNormalMode() const
	{
		static const bool normal = [] {
			const char* value = std::getenv("MGIP_RTGI_FURNACE");
			return value != nullptr && std::strcmp(value, "normal") == 0;
		}();
		return normal;
	}

	rhi::BufferHandle GPUDrivenRenderer::getRTGIFurnaceWhiteInstanceBuffer()
	{
		if (!m_rtgiFurnaceWhiteInstanceBuffer.isNull())
		{
			return m_rtgiFurnaceWhiteInstanceBuffer;
		}
		// Match the real instance buffer's element count so CommittedInstanceID()
		// indexing bounds are identical; force every albedo to the furnace value
		// (white 1 for the energy check, gray 0.5 for the albedo-application diagnostic).
		size_t count = std::max<size_t>(m_rtSceneModule.rtgiInstanceCount, 64u);
		m_rtgiFurnaceWhiteInstanceBuffer = getRHIDevice().createBuffer(rhi::BufferDesc{
			.size = sizeof(RTInstanceShading) * count,
			.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::shaderDeviceAddress,
			.memoryUsage = rhi::MemoryUsage::cpuToGpu,
			.allowGpuAddress = true,
			.debugName = "RTGI.FurnaceWhiteInstances",
		});
		void* mapped = getRHIDevice().mapBuffer(m_rtgiFurnaceWhiteInstanceBuffer);
		if (mapped != nullptr)
		{
			auto* shading = static_cast<RTInstanceShading*>(mapped);
			const float albedo = isRTGIFurnaceGrayAlbedo() ? 0.5f : 1.0f;
			RTInstanceShading probe;
			probe.baseColor = glm::vec4(albedo, albedo, albedo, 1.0f);
			probe.material = glm::vec4(0.0f, 1.0f, 0.0f, 0.0f); // emissiveStrength 0
			probe.emissive = glm::vec4(0.0f);
			probe.geometry = glm::uvec4(0u, 0u, 48u, 0u); // flags 0 -> ray-normal fallback
			for (size_t i = 0; i < count; ++i)
			{
				shading[i] = probe;
			}
			getRHIDevice().unmapBuffer(m_rtgiFurnaceWhiteInstanceBuffer);
		}
		return m_rtgiFurnaceWhiteInstanceBuffer;
	}

	rhi::TextureViewHandle GPUDrivenRenderer::getRTGIFurnaceEnvironmentView()
	{
		if (!m_rtgiFurnaceEnvView.isNull())
		{
			return m_rtgiFurnaceEnvView;
		}
		// Uniform white equirect environment (radiance = 1 in every direction). The
		// furnace is direction-independent, so a tiny clear-to-white texture suffices
		// and no staging upload is needed.
		m_rtgiFurnaceEnvImage = getRHIDevice().createTexture(rhi::TextureDesc{
			.dimension = rhi::TextureDimension::e2D,
			.format = rhi::TextureFormat::rgba16Sfloat,
			.usage = rhi::TextureUsageFlags::sampled | rhi::TextureUsageFlags::transferDst,
			.extent = {16u, 8u, 1},
			.mipLevels = 1,
			.arrayLayers = 1,
			.debugName = "RTGI.FurnaceEnv",
		});
		m_rtgiFurnaceEnvView = getRHIDevice().createTextureView(rhi::TextureViewCreateDesc{
			.image = m_rtgiFurnaceEnvImage,
			.format = rhi::TextureFormat::rgba16Sfloat,
			.viewType = rhi::ImageViewType::e2D,
			.aspect = rhi::TextureAspect::color,
			.levelCount = 1,
			.layerCount = 1,
		});
		executeUploadCommand([&](rhi::CommandBuffer& cmdBuffer)
		{
			const rhi::TextureSubresourceRange range{
				.aspect = rhi::TextureAspect::color,
				.baseMipLevel = 0,
				.levelCount = 1,
				.baseArrayLayer = 0,
				.layerCount = 1,
			};
			const rhi::TextureBarrier toClear{
				.texture = m_rtgiFurnaceEnvImage,
				.before = rhi::ResourceState::Undefined,
				.after = rhi::ResourceState::General,
				.range = range,
			};
			cmdBuffer.resourceBarrier(std::span{&toClear, 1}, {});
			cmdBuffer.clearColorTexture(m_rtgiFurnaceEnvImage, range,
			                            rhi::ClearColorValue{1.0f, 1.0f, 1.0f, 1.0f});
			const rhi::TextureBarrier toRead{
				.texture = m_rtgiFurnaceEnvImage,
				.before = rhi::ResourceState::General,
				.after = rhi::ResourceState::ShaderRead,
				.range = range,
			};
			cmdBuffer.resourceBarrier(std::span{&toRead, 1}, {});
		});
		return m_rtgiFurnaceEnvView;
	}

	void GPUDrivenRenderer::maybeRecordRTGIFurnaceReadback(rhi::CommandBuffer& cmd, uint64_t frameNumber)
	{
		if (!isRTGIFurnaceEnabled() || m_rtgiFurnaceDone || m_hybridRTModule.targets.rtgiDiffuseRaw.isNull())
		{
			return;
		}
		const rhi::Extent2D extent = m_hybridRTModule.targets.rtgiTraceExtent;
		if (extent.width == 0u || extent.height == 0u)
		{
			return;
		}
		// Record the copy once the automation camera has settled, then read it back
		// two frames later after a GPU idle (same contract as the DDGI trace probe).
		constexpr uint64_t kFurnaceReadbackFrame = 20u;
		if (m_rtgiFurnacePendingFrame == 0u)
		{
			if (frameNumber < kFurnaceReadbackFrame)
			{
				return;
			}
			if (m_rtgiFurnaceReadbackBuffer.isNull())
			{
				m_rtgiFurnaceReadbackBuffer = getRHIDevice().createBuffer(rhi::BufferDesc{
					.size = uint64_t(extent.width) * extent.height * 8u,
					.usage = rhi::BufferUsageFlags::transferDst,
					.memoryUsage = rhi::MemoryUsage::gpuToCpu,
					.debugName = "RTGI.FurnaceReadback",
				});
			}
			if (m_rtgiFurnaceReadbackBuffer.isNull())
			{
				return;
			}
			cmd.barrier(rhi::StageFlags::compute, rhi::StageFlags::transfer,
			            rhi::HazardFlags::textureWrites);
			rhi::ComputeEncoder* copy = cmd.beginComputePass();
			rhi::BufferTextureCopyDesc copyDesc{};
			copyDesc.buffer = m_rtgiFurnaceReadbackBuffer;
			copyDesc.texture = m_hybridRTModule.targets.rtgiDiffuseRaw;
			copyDesc.width = extent.width;
			copyDesc.height = extent.height;
			copy->copyTextureToBuffer(copyDesc);
			// Always read back the reflection target: normal mode confirms the kernel actually traces
			// (a >= 0), and the white furnace turns it into an exact check (traced radiance must be 1.0).
			if (!m_hybridRTModule.targets.rtReflectionRaw.isNull())
			{
				if (m_rtgiFurnaceReflReadbackBuffer.isNull())
				{
					m_rtgiFurnaceReflReadbackBuffer = getRHIDevice().createBuffer(rhi::BufferDesc{
						.size = uint64_t(extent.width) * extent.height * 8u,
						.usage = rhi::BufferUsageFlags::transferDst,
						.memoryUsage = rhi::MemoryUsage::gpuToCpu,
						.debugName = "RTGI.FurnaceReflReadback",
					});
				}
				if (!m_rtgiFurnaceReflReadbackBuffer.isNull())
				{
					rhi::BufferTextureCopyDesc reflCopy{};
					reflCopy.buffer = m_rtgiFurnaceReflReadbackBuffer;
					reflCopy.texture = m_hybridRTModule.targets.rtReflectionRaw;
					reflCopy.width = extent.width;
					reflCopy.height = extent.height;
					copy->copyTextureToBuffer(reflCopy);
				}
			}
			// Snapshot the lit scene color (last completed light-pass output) so the
			// actual GI result can be inspected visually, not just via statistics.
			if (!m_frameTargets.surface.sceneColorHdrImage.isNull())
			{
				const rhi::Extent2D sceneExt = m_frameTargets.surface.sceneDepthExtent;
				if (m_rtgiFurnaceColorBuffer.isNull())
				{
					m_rtgiFurnaceColorBuffer = getRHIDevice().createBuffer(rhi::BufferDesc{
						.size = uint64_t(sceneExt.width) * sceneExt.height * 8u,
						.usage = rhi::BufferUsageFlags::transferDst,
						.memoryUsage = rhi::MemoryUsage::gpuToCpu,
						.debugName = "RTGI.FurnaceColor",
					});
				}
				if (!m_rtgiFurnaceColorBuffer.isNull())
				{
					rhi::BufferTextureCopyDesc colorCopy{};
					colorCopy.buffer = m_rtgiFurnaceColorBuffer;
					colorCopy.texture = m_frameTargets.surface.sceneColorHdrImage;
					colorCopy.width = sceneExt.width;
					colorCopy.height = sceneExt.height;
					copy->copyTextureToBuffer(colorCopy);
				}
			}
			cmd.endEncoding();
			m_rtgiFurnacePendingFrame = frameNumber;
			LOGI("[RTGI-furnace] irradiance readback recorded at frame %llu (%ux%u)",
			     static_cast<unsigned long long>(frameNumber), extent.width, extent.height);
			return;
		}
		if (frameNumber < m_rtgiFurnacePendingFrame + 3u)
		{
			return;
		}
		getRHIDevice().waitIdle();
		const auto* data = static_cast<const uint16_t*>(getRHIDevice().mapBuffer(m_rtgiFurnaceReadbackBuffer));
		if (data == nullptr)
		{
			m_rtgiFurnaceDone = true;
			return;
		}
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
		// White furnace: uniform white sky (L=1), sun off, near-zero ray length so
		// every ray misses. The cosine-weighted estimator must then give E = PI*L = PI
		// on every shaded pixel (a=1). A missing/extra PI factor shows up as max E ~ 1
		// or ~ PI^2 instead of PI.
		const double kExpectedE = 3.14159265358979323846;
		const uint64_t texelCount = uint64_t(extent.width) * extent.height;
		uint64_t surfaceCount = 0u, nearPiCount = 0u, allZeroCount = 0u;
		double maxE = 0.0, sumE = 0.0, maxAlpha = 0.0;
		for (uint64_t i = 0; i < texelCount; ++i)
		{
			const float a = decodeHalf(data[i * 4u + 3u]);
			maxAlpha = std::max(maxAlpha, static_cast<double>(a));
			if (data[i * 4u + 0u] == 0u && data[i * 4u + 1u] == 0u
				&& data[i * 4u + 2u] == 0u && data[i * 4u + 3u] == 0u)
			{
				++allZeroCount;
			}
			if (!(a > 0.5f))
			{
				continue; // sky / unshaded pixel
			}
			const float r = decodeHalf(data[i * 4u + 0u]);
			const float g = decodeHalf(data[i * 4u + 1u]);
			const float b = decodeHalf(data[i * 4u + 2u]);
			const double e = std::max({static_cast<double>(r), static_cast<double>(g), static_cast<double>(b)});
			if (!std::isfinite(e))
			{
				continue;
			}
			++surfaceCount;
			sumE += e;
			maxE = std::max(maxE, e);
			if (std::abs(e - kExpectedE) <= 0.02 * kExpectedE)
			{
				++nearPiCount;
			}
		}
		const double meanE = surfaceCount != 0u ? sumE / static_cast<double>(surfaceCount) : 0.0;
		// An all-zero read can mean the copy's command buffer had not been
		// submitted/executed yet (render-thread overlap). Re-record and retry a few
		// times before concluding the dispatch itself produced nothing.
		if (surfaceCount == 0u && m_rtgiFurnaceAttempts < 2u)
		{
			++m_rtgiFurnaceAttempts;
			getRHIDevice().unmapBuffer(m_rtgiFurnaceReadbackBuffer);
			m_rtgiFurnacePendingFrame = 0u;
			LOGI("[RTGI-furnace] empty readback, retry %u at next frame", m_rtgiFurnaceAttempts);
			return;
		}
		LOGI("[RTGI-furnace] diag texels=%llu allZero=%llu maxAlpha=%.3f first=(%.3f,%.3f,%.3f,%.3f)",
		     static_cast<unsigned long long>(texelCount), static_cast<unsigned long long>(allZeroCount),
		     maxAlpha,
		     decodeHalf(data[0]), decodeHalf(data[1]), decodeHalf(data[2]), decodeHalf(data[3]));
		const char* furnaceMode = isRTGIFurnaceNormalMode() ? "normal"
			: (isRTGIFurnaceGrayAlbedo() ? "hitgray"
				: (isRTGIFurnaceHitMode() ? "hit" : "miss"));
		// White furnace (miss / white-occluder hit): every shaded pixel must sit at
		// E=PI, so require both max and mean within tolerance. hitreal is a diagnostic:
		// real albedos < 1 must pull the mean below PI, proving rays hit and albedo is
		// applied (otherwise the white hit test could pass trivially via all-miss).
		const char* verdict;
		if (isRTGIFurnaceNormalMode())
		{
			verdict = surfaceCount != 0u ? "DIAG(normal)" : "DIAG-EMPTY";
		}
		else if (isRTGIFurnaceGrayAlbedo())
		{
			verdict = (surfaceCount != 0u && meanE < 0.98 * kExpectedE)
				? "DIAG-OK(albedo<1 applied)" : "DIAG-UNEXPECTED";
		}
		else
		{
			const bool pass = surfaceCount != 0u
				&& std::abs(maxE - kExpectedE) <= 0.02 * kExpectedE
				&& std::abs(meanE - kExpectedE) <= 0.02 * kExpectedE;
			verdict = pass ? "PASS" : "FAIL";
		}
		LOGI("[RTGI-furnace] mode=%s surface=%llu maxE=%.5f meanE=%.5f nearPI=%.2f%% expected=%.5f => %s",
		     furnaceMode,
		     static_cast<unsigned long long>(surfaceCount), maxE, meanE,
		     surfaceCount != 0u ? 100.0 * static_cast<double>(nearPiCount) / static_cast<double>(surfaceCount) : 0.0,
		     kExpectedE, verdict);
		getRHIDevice().unmapBuffer(m_rtgiFurnaceReadbackBuffer);
		// Reflection sanity (normal mode): fraction of pixels actually traced (a >= 0)
		// vs fallback (a < 0), and mean traced radiance.
		if (!m_rtgiFurnaceReflReadbackBuffer.isNull())
		{
			const auto* rdata = static_cast<const uint16_t*>(
				getRHIDevice().mapBuffer(m_rtgiFurnaceReflReadbackBuffer));
			if (rdata != nullptr)
			{
				uint64_t traced = 0u, fallback = 0u;
				double reflSum = 0.0;
				for (uint64_t i = 0; i < texelCount; ++i)
				{
					const float ra = decodeHalf(rdata[i * 4u + 3u]);
					if (ra < 0.0f)
					{
						++fallback;
						continue;
					}
					++traced;
					const float rr = decodeHalf(rdata[i * 4u + 0u]);
					const float rg = decodeHalf(rdata[i * 4u + 1u]);
					const float rb = decodeHalf(rdata[i * 4u + 2u]);
					reflSum += std::max({static_cast<double>(rr), static_cast<double>(rg),
					                     static_cast<double>(rb)});
				}
				const double meanRefl = traced != 0u ? reflSum / static_cast<double>(traced) : 0.0;
				// Analytic expectation: in a uniform furnace every surface emits E/PI = 1.0, so the
				// radiance along a traced specular ray is 1.0 for any material, roughness or camera.
				// This validates the specular lane directly, with no reference image and no
				// "reference minus variant" bookkeeping.
				// Informational in furnace mode: while the lane carried *unweighted* radiance its expected
				// value was exactly 1.0 (every surface emits E/PI = 1 in a uniform furnace) and the check
				// read 1.0000 on Steps 3 and 8, which is how "the lane's transport is right, the weight
				// is not" was established. The lane now carries the per-sample BRDF weight
				// F(VdotH)*G2/G1 of the *primary* surface, which is a property of the real G-Buffer
				// material and therefore not analytic in the furnace. The exact weight ground truth lives
				// in tools/rt_specular_weight_check.py (Monte-Carlo directional albedo).
				LOGI("[RTGI-furnace] reflection traced=%llu fallback=%llu meanTracedBRDFWeightedRadiance=%.4f",
				     static_cast<unsigned long long>(traced), static_cast<unsigned long long>(fallback),
				     meanRefl);
				getRHIDevice().unmapBuffer(m_rtgiFurnaceReflReadbackBuffer);
			}
		}
		// Write the lit scene color to a BMP (tonemapped) for visual inspection.
		if (!m_rtgiFurnaceColorBuffer.isNull())
		{
			const auto* cdata = static_cast<const uint16_t*>(getRHIDevice().mapBuffer(m_rtgiFurnaceColorBuffer));
			const rhi::Extent2D sceneExt = m_frameTargets.surface.sceneDepthExtent;
			if (cdata != nullptr && sceneExt.width > 0u && sceneExt.height > 0u)
			{
				const uint32_t w = sceneExt.width, h = sceneExt.height;
				const uint32_t rowBytes = w * 3u;
				const uint32_t pad = (4u - (rowBytes % 4u)) % 4u;
				const uint32_t imgSize = (rowBytes + pad) * h;
				const uint32_t fileSize = 54u + imgSize;
				std::vector<uint8_t> bmp(fileSize, 0);
				auto put32 = [&](size_t off, uint32_t v) {
					bmp[off] = v & 0xFF; bmp[off + 1] = (v >> 8) & 0xFF;
					bmp[off + 2] = (v >> 16) & 0xFF; bmp[off + 3] = (v >> 24) & 0xFF; };
				auto put16 = [&](size_t off, uint16_t v) { bmp[off] = v & 0xFF; bmp[off + 1] = (v >> 8) & 0xFF; };
				bmp[0] = 'B'; bmp[1] = 'M';
				put32(2, fileSize); put32(10, 54);
				put32(14, 40); put32(18, w); put32(22, h); put16(26, 1); put16(28, 24); put32(34, imgSize);
				auto tm = [](float c) { c = std::max(c, 0.0f); c = c / (1.0f + c); return std::pow(c, 1.0f / 2.2f); };
				for (uint32_t y = 0; y < h; ++y)
				{
					const uint32_t srcY = h - 1u - y; // BMP is bottom-up
					uint8_t* row = bmp.data() + 54u + y * (rowBytes + pad);
					for (uint32_t x = 0; x < w; ++x)
					{
						const uint64_t idx = (uint64_t(srcY) * w + x) * 4u;
						row[x * 3 + 0] = uint8_t(std::min(255.0f, tm(decodeHalf(cdata[idx + 2])) * 255.0f));
						row[x * 3 + 1] = uint8_t(std::min(255.0f, tm(decodeHalf(cdata[idx + 1])) * 255.0f));
						row[x * 3 + 2] = uint8_t(std::min(255.0f, tm(decodeHalf(cdata[idx + 0])) * 255.0f));
					}
				}
				if (FILE* f = std::fopen("/tmp/rtgi_scene.bmp", "wb"))
				{
					std::fwrite(bmp.data(), 1, bmp.size(), f);
					std::fclose(f);
					LOGI("[RTGI-furnace] wrote /tmp/rtgi_scene.bmp (%ux%u)", w, h);
				}
				getRHIDevice().unmapBuffer(m_rtgiFurnaceColorBuffer);
			}
		}
		m_rtgiFurnaceDone = true;
	}

	void GPUDrivenRenderer::bindPhase7PassResources()
		{
		// The AO/SSR denoised images are written by their compute passes (leaving them in General)
		// and then sampled through the lighting texture array. Registering them here is what lets
		// PassExecutor emit the General -> ShaderRead transition the array binding requires.
		if (!m_screenSpaceModule.targets.aoDenoisedImage.isNull())
		{
			m_passExecutor.bindTexture({
				.handle = kPassAODenoisedHandle,
				.rhiTexture = m_screenSpaceModule.targets.aoDenoisedImage,
				.aspect = rhi::TextureAspect::color,
				.initialState = rhi::ResourceState::Undefined,
				.isSwapchain = false,
			});
		}
		if (!m_screenSpaceModule.targets.ssrRawImage.isNull())
		{
			m_passExecutor.bindTexture({
				.handle = kPassSSRRawHandle,
				.rhiTexture = m_screenSpaceModule.targets.ssrRawImage,
				.aspect = rhi::TextureAspect::color,
				.initialState = rhi::ResourceState::Undefined,
				.isSwapchain = false,
			});
		}
		if (!m_screenSpaceModule.targets.ssrDenoisedImage.isNull())
		{
			m_passExecutor.bindTexture({
				.handle = kPassSSRDenoisedHandle,
				.rhiTexture = m_screenSpaceModule.targets.ssrDenoisedImage,
				.aspect = rhi::TextureAspect::color,
				.initialState = rhi::ResourceState::Undefined,
				.isSwapchain = false,
			});
		}
		if (!m_shadowModule.targets.shadowAtlasImage.isNull())
		{
			m_passExecutor.bindTexture({
				.handle = kPassGPUDrivenShadowAtlasHandle,
				.rhiTexture = m_shadowModule.targets.shadowAtlasImage,
				.aspect = rhi::TextureAspect::depth,
				.initialState = rhi::ResourceState::Undefined,
				.isSwapchain = false,

			});
		}

		const std::array<TextureHandle, 9> bloomHandles{
			kPassBloomHalfHandle,
			kPassBloomQuarterHandle,
			kPassBloomEighthHandle,
			kPassBloomSixteenthHandle,
			kPassBloomThirtySecondHandle,
			kPassBloomUpsampleSixteenthHandle,
			kPassBloomUpsampleEighthHandle,
			kPassBloomUpsampleQuarterHandle,
			kPassBloomOutputHandle,
		};
		const std::array<rhi::TextureHandle, 9> bloomImages{
			getBloomHalfImage(),
			getBloomQuarterImage(),
			getBloomEighthImage(),
			getBloomSixteenthImage(),
			getBloomThirtySecondImage(),
			getBloomUpsampleSixteenthImage(),
			getBloomUpsampleEighthImage(),
			getBloomUpsampleQuarterImage(),
			getBloomOutputImage(),
		};
		static_assert(std::tuple_size_v<decltype(bloomHandles)> == std::tuple_size_v<decltype(bloomImages)>);
		for (size_t bloomIndex = 0; bloomIndex < bloomHandles.size(); ++bloomIndex)
		{
			m_reconstructionModule.history.bloomResourceStates[bloomIndex].track(bloomImages[bloomIndex]);
			m_passExecutor.bindTexture({
				.handle = bloomHandles[bloomIndex],
				.rhiTexture = bloomImages[bloomIndex],
				.aspect = rhi::TextureAspect::color,
				.initialState = m_reconstructionModule.history.bloomResourceStates[bloomIndex].state,
				.isSwapchain = false,
			});
		}
	}

	void GPUDrivenRenderer::initPhase7Pipelines()
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.InitPostProcessPipelines");
		shutdownPhase7Pipelines();
		if (!m_renderer.hasRHIDevice() || m_screenSpaceModule.aoArgumentLayout.isNull() || m_screenSpaceModule.ssrLayoutHandle.isNull())
		{
			return;
		}
#ifdef USE_SLANG
		const auto createComputePipeline = [&](const void* shaderData,
		                                       size_t shaderSize,
		                                       const char* entryPoint,
		                                       rhi::ArgumentLayoutHandle layout,
		                                       uint32_t pushSize,
		                                       uint32_t variant)
		{
			const std::array<rhi::ArgumentLayoutHandle, 1> argumentLayouts{{layout}};
			const std::array<rhi::RootBindingDesc, 1> rootBindings{{
				rhi::RootBindingDesc{
					.slot = kPrimaryRootConstantsSlot,
					.kind = rhi::RootBindingKind::constants,
					.visibility = rhi::ShaderStage::compute,
					.size = pushSize,
					.alignment = 4,
				},
			}};
			const rhi::PipelineBindingSchemaStorage bindingSchema{argumentLayouts, rootBindings};
			const rhi::ComputePipelineDesc desc{
				.shaderStage =
				rhi::ShaderEntry{
					.stage = rhi::ShaderStage::compute,
					.library = loadEmbeddedSpirvLibrary(
						getRHIDevice(), static_cast<const uint32_t*>(shaderData),
						shaderSize * sizeof(uint32_t), entryPoint),
					.entryPoint = entryPoint,
					},
					.bindingSchema = bindingSchema.view(),
					.threadgroupSize = {8, 8, 1},
					.specializationVariant = variant,
				};
			return getRHIDevice().createComputePipeline(desc);
		};

		m_screenSpaceModule.gtaoPipelineHandle = createComputePipeline(gtao_slang, std::size(gtao_slang), "kernelGTAO",
		                                             m_screenSpaceModule.aoArgumentLayout, sizeof(shaderio::GPUDrivenAOPushConstants),
		                                             0x6301u);
		m_screenSpaceModule.aoDenoisePipelineHandle = createComputePipeline(ao_denoise_slang, std::size(ao_denoise_slang),
		                                                  "kernelAODenoise",
		                                                  m_screenSpaceModule.aoArgumentLayout,
		                                                  sizeof(shaderio::GPUDrivenAOPushConstants), 0x6302u);
		m_screenSpaceModule.ssrTracePipelineHandle = createComputePipeline(ssr_trace_slang, std::size(ssr_trace_slang), "kernelSSRTrace",
		                                                 m_screenSpaceModule.ssrLayoutHandle, sizeof(shaderio::GPUDrivenSSRPushConstants),
		                                                 0x6303u);
		m_screenSpaceModule.ssrDenoisePipelineHandle = createComputePipeline(ssr_denoise_slang, std::size(ssr_denoise_slang),
		                                                   "kernelSSRDenoise",
		                                                   m_screenSpaceModule.aoArgumentLayout,
		                                                   sizeof(shaderio::GPUDrivenSSRPushConstants), 0x6304u);

#if DEMO_HAS_RTGI_KERNEL
		// RTGI & RT Reflection: MSC inline-RayQuery kernels using standard 3-slot
		// ArgumentTables (slot 0=SRV t0..t11, slot 1=UAV u0, slot 2=Sampler s0)
		// plus 256-byte root constants (b0 = RTGIParams).
		if (m_useHybridGraph)
		{
			const std::array<rhi::ArgumentBinding, 18> srvBindings{{
				{0,  rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute, 1},
				{1,  rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute, 1},
				{2,  rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute, 1},
				{3,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
				{4,  rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute, 1},
				{5,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
				{6,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
				{7,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
				{8,  rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
				{9,  rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute, 1},
				{10, rhi::ArgumentType::accelerationStructure, rhi::ShaderStage::compute, 1},
				{11, rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute, 1},
				{12, rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
				{13, rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
				{14, rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
				{15, rhi::ArgumentType::storageBuffer,         rhi::ShaderStage::compute, 1},
				{16, rhi::ArgumentType::sampledTexture,        rhi::ShaderStage::compute,
				 GPUGeometryMaterialDB::kMaxBindlessMaterialTextures, true},
				// P0-2 emissive instances for area-light NEE. 528 = right after the bindless range
				// (t16..t527), which the shader compiler enforces.
				{528, rhi::ArgumentType::storageBuffer,        rhi::ShaderStage::compute, 1},
			}};
			const std::array<rhi::ArgumentBinding, 4> uavBindings{{
				{0, rhi::ArgumentType::storageTexture, rhi::ShaderStage::compute, 1},
				{1, rhi::ArgumentType::storageBuffer,  rhi::ShaderStage::compute, 1},
				// T035 hybrid telemetry block (u2): traced pixels + SHaRC queries/hits.
				{2, rhi::ArgumentType::storageBuffer,  rhi::ShaderStage::compute, 1},
				// T027 unified indirect specular output (u3).
				{3, rhi::ArgumentType::storageTexture, rhi::ShaderStage::compute, 1},
			}};
			const std::array<rhi::ArgumentBinding, 1> smpBindings{{
				{0, rhi::ArgumentType::sampler, rhi::ShaderStage::compute, 1},
			}};
			const std::array<rhi::ArgumentBinding, 1> cbvBindings{{
				{0, rhi::ArgumentType::uniformBuffer, rhi::ShaderStage::compute, 1},
			}};
			m_hybridRTModule.rtgiSrvLayout = getRHIDevice().createArgumentLayout({.bindings = srvBindings, .debugName = "RTGI.SRV"});
			m_hybridRTModule.rtgiUavLayout = getRHIDevice().createArgumentLayout({.bindings = uavBindings, .debugName = "RTGI.UAV"});
			m_hybridRTModule.rtgiSamplerLayout = getRHIDevice().createArgumentLayout({.bindings = smpBindings, .debugName = "RTGI.SMP"});
			m_hybridRTModule.rtgiCbvLayout = getRHIDevice().createArgumentLayout({.bindings = cbvBindings, .debugName = "RTGI.CBV"});
			for (uint32_t f = 0; f < 3u; ++f)
			{
				for (uint32_t v = 0; v < 2u; ++v)
				{
					m_hybridRTModule.rtgiSrvTables[f][v] = createOwnedTable(getRHIDevice(), m_hybridRTModule.rtgiSrvLayout, "rtgi-trace-srv");
					m_hybridRTModule.rtgiUavTables[f][v] = createOwnedTable(getRHIDevice(), m_hybridRTModule.rtgiUavLayout, "rtgi-trace-uav");
					m_hybridRTModule.rtgiSamplerTables[f][v] = createOwnedTable(getRHIDevice(), m_hybridRTModule.rtgiSamplerLayout, "rtgi-trace-smp");
					m_hybridRTModule.rtgiCbvTables[f][v] = createOwnedTable(getRHIDevice(), m_hybridRTModule.rtgiCbvLayout, "rtgi-trace-cbv");
				}
			}

			const std::array<rhi::ArgumentLayoutHandle, 4> layouts{{
				m_hybridRTModule.rtgiSrvLayout, m_hybridRTModule.rtgiUavLayout, m_hybridRTModule.rtgiSamplerLayout, m_hybridRTModule.rtgiCbvLayout
			}};
			const rhi::PipelineBindingSchemaStorage rtgiSchema{
				layouts, std::span<const rhi::RootBindingDesc>{}};

			const rhi::ShaderLibraryHandle rtgiLibrary = getRHIDevice().createShaderLibrary(
				rhi::ShaderLibraryDesc{
					.format = rhi::ShaderIRFormat::metalLibrary,
					.data = std::as_bytes(std::span{rtgi_trace_metallib, std::size(rtgi_trace_metallib)}),
					.debugName = "RTGI.Trace",
				});
			m_hybridRTModule.rtgiPipeline = getRHIDevice().createComputePipeline(rhi::ComputePipelineDesc{
				.shaderStage = {.stage = rhi::ShaderStage::compute, .library = rtgiLibrary,
				                .entryPoint = "CS_TraceRTGI"},
				.bindingSchema = rtgiSchema.view(),
				.threadgroupSize = {8, 8, 1},
				.specializationVariant = 0x7001u,
				.bindingABI = rhi::ComputeBindingABI::mscRootSignature,
			});

			const rhi::ShaderLibraryHandle rtReflLibrary = getRHIDevice().createShaderLibrary(
				rhi::ShaderLibraryDesc{
					.format = rhi::ShaderIRFormat::metalLibrary,
					.data = std::as_bytes(std::span{rt_reflection_trace_metallib,
					                                std::size(rt_reflection_trace_metallib)}),
					.debugName = "RTReflection.Trace",
				});
			m_hybridRTModule.rtReflectionPipeline = getRHIDevice().createComputePipeline(rhi::ComputePipelineDesc{
				.shaderStage = {.stage = rhi::ShaderStage::compute, .library = rtReflLibrary,
				                .entryPoint = "CS_TraceRTReflection"},
				.bindingSchema = rtgiSchema.view(),
				.threadgroupSize = {8, 8, 1},
				.specializationVariant = 0x7002u,
				.bindingABI = rhi::ComputeBindingABI::mscRootSignature,
			});
#if defined(DEMO_HAS_INTRO_INDIRECT_KERNEL) && DEMO_HAS_INTRO_INDIRECT_KERNEL
			// Step 6 unified indirect (T027): same four-table ABI and CBV layout as the legacy
			// kernels, so the pass can swap the dispatch without touching the argument tables.
			const rhi::ShaderLibraryHandle introIndirectLibrary = getRHIDevice().createShaderLibrary(
				rhi::ShaderLibraryDesc{
					.format = rhi::ShaderIRFormat::metalLibrary,
					.data = std::as_bytes(std::span{intro_indirect_pt_metallib,
					                                std::size(intro_indirect_pt_metallib)}),
					.debugName = "IntroIndirect.PT",
				});
			m_hybridRTModule.introIndirectPipeline = getRHIDevice().createComputePipeline(rhi::ComputePipelineDesc{
				.shaderStage = {.stage = rhi::ShaderStage::compute, .library = introIndirectLibrary,
				                .entryPoint = "CS_IntroIndirectPT"},
				.bindingSchema = rtgiSchema.view(),
				.threadgroupSize = {8, 8, 1},
				.specializationVariant = 0x7003u,
				.bindingABI = rhi::ComputeBindingABI::mscRootSignature,
			});
			getRHIDevice().destroyShaderLibrary(introIndirectLibrary);
#endif
		}
#endif
#endif
		syncScreenSpacePassBindings(getCurrentFrameIndexHint());
	}

	void GPUDrivenRenderer::shutdownPhase7Pipelines()
	{
		getRHIDevice().destroyPipeline(m_screenSpaceModule.gtaoPipelineHandle);
		getRHIDevice().destroyPipeline(m_screenSpaceModule.aoDenoisePipelineHandle);
		getRHIDevice().destroyPipeline(m_screenSpaceModule.ssrTracePipelineHandle);
		getRHIDevice().destroyPipeline(m_screenSpaceModule.ssrDenoisePipelineHandle);
		getRHIDevice().destroyPipeline(m_hybridRTModule.rtgiPipeline);
		m_hybridRTModule.rtgiPipeline = {};
		getRHIDevice().destroyPipeline(m_hybridRTModule.rtReflectionPipeline);
		m_hybridRTModule.rtReflectionPipeline = {};
		getRHIDevice().destroyPipeline(m_hybridRTModule.introIndirectPipeline);
		m_hybridRTModule.introIndirectPipeline = {};
		for (uint32_t f = 0; f < 3u; ++f)
		{
			for (uint32_t v = 0; v < 2u; ++v)
			{
				const auto destroyTbl = [&](rhi::ArgumentTableHandle& t)
				{
					if (!t.isNull()) getRHIDevice().destroyArgumentTable(t);
					t = {};
				};
				destroyTbl(m_hybridRTModule.rtgiSrvTables[f][v]);
				destroyTbl(m_hybridRTModule.rtgiUavTables[f][v]);
				destroyTbl(m_hybridRTModule.rtgiSamplerTables[f][v]);
				destroyTbl(m_hybridRTModule.rtgiCbvTables[f][v]);
			}
		}
		if (!m_hybridRTModule.rtgiSrvLayout.isNull())
		{
			getRHIDevice().destroyArgumentLayout(m_hybridRTModule.rtgiSrvLayout);
			m_hybridRTModule.rtgiSrvLayout = {};
		}
		if (!m_hybridRTModule.rtgiUavLayout.isNull())
		{
			getRHIDevice().destroyArgumentLayout(m_hybridRTModule.rtgiUavLayout);
			m_hybridRTModule.rtgiUavLayout = {};
		}
		if (!m_hybridRTModule.rtgiSamplerLayout.isNull())
		{
			getRHIDevice().destroyArgumentLayout(m_hybridRTModule.rtgiSamplerLayout);
			m_hybridRTModule.rtgiSamplerLayout = {};
		}
		if (!m_hybridRTModule.rtgiCbvLayout.isNull())
		{
			getRHIDevice().destroyArgumentLayout(m_hybridRTModule.rtgiCbvLayout);
			m_hybridRTModule.rtgiCbvLayout = {};
		}
		m_screenSpaceModule.gtaoPipelineHandle = {};
		m_screenSpaceModule.aoDenoisePipelineHandle = {};
		m_screenSpaceModule.ssrTracePipelineHandle = {};
		m_screenSpaceModule.ssrDenoisePipelineHandle = {};
		if (!m_rtgiFurnaceEnvView.isNull()) getRHIDevice().destroyTextureView(m_rtgiFurnaceEnvView);
		if (!m_rtgiFurnaceEnvImage.isNull()) getRHIDevice().destroyTexture(m_rtgiFurnaceEnvImage);
		if (!m_rtgiFurnaceWhiteInstanceBuffer.isNull()) getRHIDevice().destroyBuffer(m_rtgiFurnaceWhiteInstanceBuffer);
		if (!m_rtgiFurnaceReadbackBuffer.isNull()) getRHIDevice().destroyBuffer(m_rtgiFurnaceReadbackBuffer);
		if (!m_rtgiFurnaceReflReadbackBuffer.isNull()) getRHIDevice().destroyBuffer(m_rtgiFurnaceReflReadbackBuffer);
		m_rtgiFurnaceReflReadbackBuffer = {};
		m_rtgiFurnaceEnvView = {};
		m_rtgiFurnaceEnvImage = {};
		m_rtgiFurnaceWhiteInstanceBuffer = {};
		m_rtgiFurnaceReadbackBuffer = {};
		m_rtgiFurnacePendingFrame = 0u;
		m_rtgiFurnaceAttempts = 0u;
		m_rtgiFurnaceDone = false;
		syncScreenSpacePassBindings(getCurrentFrameIndexHint());
	}

	void GPUDrivenRenderer::updatePhase7Descriptors(uint32_t frameIndex)
	{
		if (frameIndex >= m_screenSpaceModule.aoArgumentTables.size() || frameIndex >= m_screenSpaceModule.aoDenoiseArgumentTables.size())
		{
			return;
		}
		if (m_frameTargets.surface.sceneDepthView.isNull() || m_frameTargets.surface.gbufferViews[1].isNull()
			|| m_screenSpaceModule.targets.aoRawView.isNull() || m_screenSpaceModule.targets.aoDenoisedView.isNull())
		{
			return;
		}

		const rhi::TextureViewHandle aoRawView = m_screenSpaceModule.targets.aoRawView;
		const rhi::TextureViewHandle aoDenoisedView = m_screenSpaceModule.targets.aoDenoisedView;

		// AO trace set: depth + normals sampled, aoRaw storage out.
		const std::array<rhi::ArgumentWrite, 3> aoWrites{
			{
				rhi::ArgumentWrite{
					.binding = 0, .type = rhi::ArgumentType::sampledTexture, .textureView = m_frameTargets.surface.sceneDepthView
				},
				rhi::ArgumentWrite{
					.binding = 1, .type = rhi::ArgumentType::sampledTexture, .textureView = m_frameTargets.surface.gbufferViews[1],
					.accessIntent = rhi::ArgumentAccessIntent::readWrite
				},
				rhi::ArgumentWrite{.binding = 2, .type = rhi::ArgumentType::storageTexture, .textureView = aoRawView},
			}
		};
		m_renderer.updateArgumentTable(m_screenSpaceModule.aoArgumentTables[frameIndex], aoWrites.data(),
		                               static_cast<uint32_t>(aoWrites.size()));

		// Denoise set: aoRaw + depth sampled, aoDenoised storage out.
		const std::array<rhi::ArgumentWrite, 3> denoiseWrites{
			{
				rhi::ArgumentWrite{
					.binding = 0, .type = rhi::ArgumentType::sampledTexture, .textureView = aoRawView,
					.accessIntent = rhi::ArgumentAccessIntent::readWrite
				},
				rhi::ArgumentWrite{
					.binding = 1, .type = rhi::ArgumentType::sampledTexture, .textureView = m_frameTargets.surface.sceneDepthView
				},
				rhi::ArgumentWrite{
					.binding = 2, .type = rhi::ArgumentType::storageTexture, .textureView = aoDenoisedView
				},
			}
		};
		m_renderer.updateArgumentTable(m_screenSpaceModule.aoDenoiseArgumentTables[frameIndex], denoiseWrites.data(),
		                               static_cast<uint32_t>(denoiseWrites.size()));

		// SSR denoise set: ssrRaw + depth sampled, ssrDenoised storage out.  ssrRaw was just
		// written by the trace dispatch via a storage binding and has no graph dependency, so
		// it stays in GENERAL layout -- declare readWrite intent like the AO denoiser's aoRaw.
		if (frameIndex < m_screenSpaceModule.ssrDenoiseArgumentTables.size()
			&& !m_screenSpaceModule.targets.ssrRawView.isNull() && !m_screenSpaceModule.targets.ssrDenoisedView.isNull())
		{
			const std::array<rhi::ArgumentWrite, 3> ssrDenoiseWrites{
				{
					rhi::ArgumentWrite{
						.binding = 0, .type = rhi::ArgumentType::sampledTexture, .textureView = m_screenSpaceModule.targets.ssrRawView,
						.accessIntent = rhi::ArgumentAccessIntent::readWrite
					},
					rhi::ArgumentWrite{
						.binding = 1, .type = rhi::ArgumentType::sampledTexture, .textureView = m_frameTargets.surface.sceneDepthView
					},
					rhi::ArgumentWrite{
						.binding = 2, .type = rhi::ArgumentType::storageTexture, .textureView = m_screenSpaceModule.targets.ssrDenoisedView
					},
				}
			};
			m_renderer.updateArgumentTable(m_screenSpaceModule.ssrDenoiseArgumentTables[frameIndex], ssrDenoiseWrites.data(),
			                               static_cast<uint32_t>(ssrDenoiseWrites.size()));
		}

		if (m_useHybridGraph) m_reconstructionModule.history.surface.updateDescriptors(
			frameIndex, m_frameTargets.surface.sceneDepthView, m_frameTargets.surface.gbufferViews[1]);
	}

	rhi::ArgumentTableHandle GPUDrivenRenderer::acquireSSRTempArgumentTable(
		rhi::BufferHandle cameraBuffer, uint32_t cameraOffset)
	{
		if (m_screenSpaceModule.ssrLayoutHandle.isNull() || cameraBuffer.isNull())
		{
			return rhi::ArgumentTableHandle{};
		}
		// SSR arguments are owned per frame slot: a slot's table is only rewritten after that
		// slot's previous submission retired, so cached handles never alias in-flight GPU reads.
		const uint32_t frameIndex = m_renderer.getCurrentFrameIndexHint();
		if (frameIndex >= m_screenSpaceModule.ssrTempArgumentTables.size())
		{
			return rhi::ArgumentTableHandle{};
		}
		const rhi::TextureViewHandle historyView = !m_frameTargets.temporal.sceneColorHistoryReadView.isNull()
			                                           ? m_frameTargets.temporal.sceneColorHistoryReadView
			                                           : m_frameTargets.surface.sceneColorHdrView;
		if (historyView.isNull() || m_frameTargets.surface.sceneDepthView.isNull()
			|| m_frameTargets.surface.gbufferViews[0].isNull() || m_frameTargets.surface.gbufferViews[1].isNull()
			|| m_screenSpaceModule.targets.ssrRawView.isNull())
		{
			return rhi::ArgumentTableHandle{};
		}

		std::array<rhi::ArgumentWrite, 6u + static_cast<size_t>(shaderio::LDepthPyramidMaxMips)> writes{
			{
				rhi::ArgumentWrite{.binding = 0, .type = rhi::ArgumentType::sampledTexture, .textureView = historyView},
				rhi::ArgumentWrite{
					.binding = 1, .type = rhi::ArgumentType::sampledTexture, .textureView = m_frameTargets.surface.sceneDepthView
				},
				rhi::ArgumentWrite{
					.binding = 2, .type = rhi::ArgumentType::sampledTexture, .textureView = m_frameTargets.surface.gbufferViews[1]
				},
				rhi::ArgumentWrite{
					.binding = 3, .type = rhi::ArgumentType::sampledTexture, .textureView = m_frameTargets.surface.gbufferViews[0]
				},
				rhi::ArgumentWrite{
					.binding = 4, .type = rhi::ArgumentType::storageTexture, .textureView = m_screenSpaceModule.targets.ssrRawView
				},
				rhi::ArgumentWrite{
					.binding = 5, .type = rhi::ArgumentType::uniformBuffer, .buffer = cameraBuffer,
					.offset = cameraOffset, .size = sizeof(shaderio::CameraUniforms)
				},
			}
		};
		// Hi-Z pyramid mip array (binding 6) for the experimental Hi-Z SSR march.  The
		// pyramid image is storage-written by the depth-pyramid pass and stays in GENERAL
		// layout, so declare readWrite intent exactly like the GPU-culling binding.  When
		// the pyramid is not (yet) valid, pad every slot with the scene depth view so the
		// temporary table is still complete -- the shader's Hi-Z path is compile-time
		// disabled by default and never reads the dummy.
		const rhi::TextureViewHandle* pyramidMipViews = m_surfaceModule.hiZDepthPyramid.getMipViewsData();
		const uint32_t pyramidMipCount = m_surfaceModule.hiZDepthPyramid.getMipCount();
		const bool pyramidUsable = m_surfaceModule.hiZDepthPyramid.isValid() && pyramidMipViews != nullptr && pyramidMipCount > 0;
		for (uint32_t i = 0; i < static_cast<uint32_t>(shaderio::LDepthPyramidMaxMips); ++i)
		{
			writes[6u + i] = rhi::ArgumentWrite{
				.binding = 6,
				.arrayElement = i,
				.type = rhi::ArgumentType::sampledTexture,
				.textureView = pyramidUsable
					               ? pyramidMipViews[std::min(i, pyramidMipCount - 1u)]
					               : m_frameTargets.surface.sceneDepthView,
				.accessIntent = rhi::ArgumentAccessIntent::readWrite,
			};
		}
		// Reuse this frame slot's SSR table when every binding source is unchanged. The handle is
		// persistent-per-slot and therefore must NOT be registered in transientArgumentTables:
		// RenderDevice destroys every transient table at the start of each frame, which would
		// invalidate a cached handle. A slot's table is only rewritten after that slot's previous
		// submission retired, so the GPU can no longer be reading the arguments being replaced.
		SsrTempArgumentTable& cache = m_screenSpaceModule.ssrTempArgumentTables[frameIndex];
		const bool sameSignature =
			!cache.table.isNull()
			&& cache.historyView == historyView
			&& cache.depthView == m_frameTargets.surface.sceneDepthView
			&& cache.gbufferView0 == m_frameTargets.surface.gbufferViews[0]
			&& cache.gbufferView1 == m_frameTargets.surface.gbufferViews[1]
			&& cache.rawView == m_screenSpaceModule.targets.ssrRawView
			&& cache.cameraBuffer == cameraBuffer
			&& cache.cameraOffset == cameraOffset;
		if (sameSignature)
		{
			return cache.table;
		}

		if (!cache.table.isNull())
		{
			// The table outlives individual frames (it is persistent and owned by the screen-space module),
			// so only its descriptors are rewritten. The slot's previous submission has retired,
			// which is what makes in-place descriptor replacement safe here.
			m_renderer.updateArgumentTable(cache.table, writes.data(), static_cast<uint32_t>(writes.size()));
		}
		else
		{
			cache.table = m_screenSpaceModule.screenBindings.persistent(getRHIDevice(), m_screenSpaceModule.ssrLayoutHandle, "gpu-driven-ssr-temp");
			if (cache.table.isNull())
			{
				cache = SsrTempArgumentTable{};
				return rhi::ArgumentTableHandle{};
			}
			m_renderer.updateArgumentTable(cache.table, writes.data(), static_cast<uint32_t>(writes.size()));
		}
		cache.historyView = historyView;
		cache.depthView = m_frameTargets.surface.sceneDepthView;
		cache.gbufferView0 = m_frameTargets.surface.gbufferViews[0];
		cache.gbufferView1 = m_frameTargets.surface.gbufferViews[1];
		cache.rawView = m_screenSpaceModule.targets.ssrRawView;
		cache.cameraBuffer = cameraBuffer;
		cache.cameraOffset = cameraOffset;
		return cache.table;
	}

	GPUDrivenRenderer::RTGITraceTables GPUDrivenRenderer::acquireRTGITraceArgumentTables(
		uint32_t frameIndex,
		uint32_t passVariantIndex,
		rhi::TextureViewHandle environmentView,
		rhi::TextureViewHandle gbufferPackedView,
		rhi::TextureViewHandle sceneDepthView,
		rhi::BufferHandle instanceShadingBuffer,
		rhi::TextureViewHandle gbuffer0View,
		rhi::BufferHandle vertexArenaBuffer,
		rhi::BufferHandle indexArenaBuffer,
		rhi::BufferHandle pointLightBuffer,
		rhi::BufferHandle spotLightBuffer,
		rhi::TextureViewHandle prevHDRView,
		rhi::AccelerationStructureHandle tlas,
		rhi::TextureViewHandle prevDepthView,
		rhi::BufferHandle materialBuffer,
		rhi::BufferHandle activeReflectionTilesBuffer,
		rhi::BufferHandle radianceCacheReadBuffer,
		rhi::BufferHandle radianceCacheWriteBuffer,
		rhi::BufferHandle sharcHashEntriesBuffer,
		std::span<const rhi::TextureViewHandle> bindlessMaterialTextures,
		rhi::TextureViewHandle outputView,
		rhi::TextureViewHandle specularOutputView,
		rhi::SamplerHandle linearSampler,
		rhi::BufferHandle cbvBuffer,
		uint64_t cbvOffset,
		uint64_t cbvSize)
	{
		RTGITraceTables result{};
		if (m_hybridRTModule.rtgiSrvLayout.isNull() || m_hybridRTModule.rtgiUavLayout.isNull() || m_hybridRTModule.rtgiSamplerLayout.isNull()
			|| m_hybridRTModule.rtgiCbvLayout.isNull() || tlas.isNull() || outputView.isNull()
			|| specularOutputView.isNull()
			|| linearSampler.isNull() || cbvBuffer.isNull()
			// u2 is the telemetry block; without it the table would be invalid and the kernels
			// would read a stale descriptor. Telemetry is created at the frame boundary, so this
			// only trips if its creation failed.
			|| m_hybridRTModule.hybridTelemetry.getCounterBuffer().isNull())
		{
			return result;
		}
		std::vector<rhi::ArgumentWrite> srvWrites;
		srvWrites.reserve(13u + bindlessMaterialTextures.size());
		const auto addTex = [&](uint32_t reg, rhi::TextureViewHandle v)
		{
			if (!v.isNull())
			{
				srvWrites.push_back(rhi::ArgumentWrite{
					.binding = reg, .type = rhi::ArgumentType::sampledTexture, .textureView = v});
			}
		};
		const auto addBuf = [&](uint32_t reg, rhi::BufferHandle b)
		{
			if (!b.isNull())
			{
				srvWrites.push_back(rhi::ArgumentWrite{
					.binding = reg, .type = rhi::ArgumentType::storageBuffer, .buffer = b});
			}
		};
		addTex(0, environmentView);
		addTex(1, gbufferPackedView);
		addTex(2, sceneDepthView);
		addBuf(3, instanceShadingBuffer);
		addTex(4, gbuffer0View);
		addBuf(5, vertexArenaBuffer);
		addBuf(6, indexArenaBuffer);
		addBuf(7, pointLightBuffer);
		addBuf(8, spotLightBuffer);
		addTex(9, prevHDRView);
		srvWrites.push_back(rhi::ArgumentWrite{
			.binding = 10, .type = rhi::ArgumentType::accelerationStructure, .accelerationStructure = tlas});
		addTex(11, prevDepthView);
		addBuf(12, materialBuffer);
		addBuf(13, activeReflectionTilesBuffer);
		addBuf(14, radianceCacheReadBuffer);
		addBuf(15, !sharcHashEntriesBuffer.isNull() ? sharcHashEntriesBuffer : radianceCacheReadBuffer);
		addBuf(528, m_rtSceneModule.geometryMaterialDB.getEmissiveLightBuffer());
		const uint32_t texLimit = static_cast<uint32_t>(std::min<size_t>(
			bindlessMaterialTextures.size(), GPUGeometryMaterialDB::kMaxBindlessMaterialTextures));
		for (uint32_t i = 0; i < texLimit; ++i)
		{
			if (!bindlessMaterialTextures[i].isNull())
			{
				srvWrites.push_back(rhi::ArgumentWrite{
					.binding = 16u,
					.arrayElement = i,
					.type = rhi::ArgumentType::sampledTexture,
					.textureView = bindlessMaterialTextures[i],
				});
			}
		}

		std::array<rhi::ArgumentWrite, 4> uavWrites{{
			rhi::ArgumentWrite{.binding = 0, .type = rhi::ArgumentType::storageTexture, .textureView = outputView},
			rhi::ArgumentWrite{.binding = 1, .type = rhi::ArgumentType::storageBuffer,
			                   .buffer = radianceCacheWriteBuffer},
			rhi::ArgumentWrite{.binding = 2, .type = rhi::ArgumentType::storageBuffer,
			                   .buffer = m_hybridRTModule.hybridTelemetry.getCounterBuffer()},
			rhi::ArgumentWrite{.binding = 3, .type = rhi::ArgumentType::storageTexture,
			                   .textureView = specularOutputView},
		}};
		const std::array<rhi::ArgumentWrite, 1> smpWrites{{
			rhi::ArgumentWrite{.binding = 0, .type = rhi::ArgumentType::sampler, .sampler = linearSampler},
		}};
		const std::array<rhi::ArgumentWrite, 1> cbvWrites{{
			rhi::ArgumentWrite{
				.binding = 0, .type = rhi::ArgumentType::uniformBuffer,
				.buffer = cbvBuffer, .offset = cbvOffset, .size = cbvSize
			},
		}};

		const uint32_t f = frameIndex % 3u;
		const uint32_t v = passVariantIndex & 1u;
		result.srv = m_hybridRTModule.rtgiSrvTables[f][v];
		result.uav = m_hybridRTModule.rtgiUavTables[f][v];
		result.sampler = m_hybridRTModule.rtgiSamplerTables[f][v];
		result.cbv = m_hybridRTModule.rtgiCbvTables[f][v];
		if (result.srv.isNull() || result.uav.isNull() || result.sampler.isNull() || result.cbv.isNull())
		{
			return {};
		}
		rhi::Device& dev = getRHIDevice();
		dev.updateArgumentTable(result.srv, srvWrites);
		dev.updateArgumentTable(result.uav, uavWrites);
		dev.updateArgumentTable(result.sampler, smpWrites);
		dev.updateArgumentTable(result.cbv, cbvWrites);
		return result;
	}

	void GPUDrivenRenderer::rebuildFlaxRadianceSources()
	{
		constexpr size_t maxSources = static_cast<size_t>(shaderio::LFlaxDDGIMaxRadianceSources);
		m_radianceCacheModule.flaxRadianceSources.clear();
		m_radianceCacheModule.flaxRadianceSources.reserve(maxSources);

		const auto appendLocalLight = [&](const shaderio::LightData& light, uint32_t sourceType)
		{
			if (m_radianceCacheModule.flaxRadianceSources.size() >= maxSources)
			{
				return;
			}
			shaderio::FlaxDDGIRadianceSource source{};
			source.positionAndRange = glm::vec4(light.positionOrDirection, std::max(light.range, 0.001f));
			source.colorAndType = glm::vec4(light.color * light.intensity, static_cast<float>(sourceType));
			source.directionAndCone = glm::vec4(light.spotDirection, std::cos(light.spotOuterAngle));
			m_radianceCacheModule.flaxRadianceSources.push_back(source);
		};

		for (const shaderio::LightData& light : m_lightingModule.gpuDrivenPointLights)
		{
			appendLocalLight(light, shaderio::LFlaxRadianceSourcePoint);
		}
		for (const shaderio::LightData& light : m_lightingModule.gpuDrivenSpotLights)
		{
			appendLocalLight(light, shaderio::LFlaxRadianceSourceSpot);
		}

		const float sceneRange = m_sceneView.sceneBoundsValid
			? std::max(glm::length(m_sceneView.sceneBoundsMax - m_sceneView.sceneBoundsMin) * 1.25f, 4.0f)
			: 32.0f;
		m_geometryModule.sceneMeshPool.forEachActive(
			[&](MeshHandle, MeshRecord& mesh)
			{
				if (m_radianceCacheModule.flaxRadianceSources.size() >= maxSources)
				{
					return;
				}
				const glm::vec3 emissiveFactor = glm::vec3(mesh.emissiveFactor);
				if (std::max({emissiveFactor.x, emissiveFactor.y, emissiveFactor.z}) <= 1.0e-4f)
				{
					return;
				}

				const glm::vec3 localHalfExtent =
					glm::max((mesh.localBoundsMax - mesh.localBoundsMin) * 0.5f, glm::vec3(0.0f));
				const glm::mat3 linearTransform(mesh.transform);
				std::array<uint32_t, 3> axes{0u, 1u, 2u};
				std::sort(axes.begin(), axes.end(), [&](uint32_t lhs, uint32_t rhs)
				{
					return localHalfExtent[lhs] * glm::length(linearTransform[lhs])
					     > localHalfExtent[rhs] * glm::length(linearTransform[rhs]);
				});

				const uint32_t axisXIndex = axes[0];
				const uint32_t axisYIndex = axes[1];
				const uint32_t normalIndex = axes[2];
				const glm::vec3 axisX = safeNormalize(
					linearTransform[axisXIndex], glm::vec3(1.0f, 0.0f, 0.0f));
				const glm::vec3 axisY = safeNormalize(
					linearTransform[axisYIndex], glm::vec3(0.0f, 0.0f, 1.0f));
				glm::vec3 localNormal(0.0f);
				localNormal[normalIndex] = 1.0f;
				const glm::vec3 normal = safeNormalize(
					glm::transpose(glm::inverse(linearTransform)) * localNormal,
					safeNormalize(glm::cross(axisX, axisY), glm::vec3(0.0f, -1.0f, 0.0f)));
				const float halfWidth = std::max(
					localHalfExtent[axisXIndex] * glm::length(linearTransform[axisXIndex]), 0.001f);
				const float halfHeight = std::max(
					localHalfExtent[axisYIndex] * glm::length(linearTransform[axisYIndex]), 0.001f);

				shaderio::FlaxDDGIRadianceSource source{};
				source.positionAndRange = glm::vec4(
					mesh.worldBoundsCenter,
					std::max(sceneRange, mesh.worldBoundsRadius * 8.0f));
				source.colorAndType = glm::vec4(
					emissiveFactor, static_cast<float>(shaderio::LFlaxRadianceSourceEmissive));
				source.directionAndCone = glm::vec4(normal, 0.0f);
				source.shapeAxisXAndHalfWidth = glm::vec4(axisX, halfWidth);
				source.shapeAxisYAndHalfHeight = glm::vec4(axisY, halfHeight);
				m_radianceCacheModule.flaxRadianceSources.push_back(source);
			});
	}

	void GPUDrivenRenderer::updateGPUDrivenLights(const RenderParams& params, uint32_t frameIndex)
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.UpdateLights");
		// A resolution-scale change rebuilds the RTGI targets (T1.2). Do it before the
		// lighting bindless table is written below so it binds the freshly created views.
		{
			float requestedScale = getDDGIConfig().rtgiResolutionScale;
			if (const char* scaleEnv = std::getenv("MGIP_RTGI_SCALE"))
			{
				requestedScale = std::strtof(scaleEnv, nullptr);
			}
			if (m_hybridRTModule.targets.rtgiAppliedResolutionScale != std::clamp(requestedScale, 0.5f, 1.0f))
			{
				resizePhase7Resources();
			}
		}
		m_lightingModule.gpuDrivenPointLights.clear();
		m_lightingModule.gpuDrivenSpotLights.clear();
		if (params.debugOptions.enablePointLights)
		{
			m_lightingModule.gpuDrivenPointLights.reserve(
				std::min<size_t>(params.sceneLights.size(), m_lightingModule.lightResources.getMaxPointLights()));
			m_lightingModule.gpuDrivenSpotLights.reserve(
				std::min<size_t>(params.sceneLights.size(), m_lightingModule.lightResources.getMaxSpotLights()));
			for (const SceneLight& sceneLight : params.sceneLights)
			{
				if (!sceneLight.enabled)
				{
					continue;
				}
				if (sceneLight.type != SceneLightType::point && sceneLight.type != SceneLightType::spot)
				{
					continue;
				}

				const glm::mat4 worldTransform =
					resolveSceneLightTransform(sceneLight, params.sceneLightSceneNodes, params.sceneLightGltfNodes);
				shaderio::LightData light{};
				light.positionOrDirection = glm::vec3(worldTransform[3]);
				light.intensity = sceneLight.intensity;
				light.color = sceneLight.color;
				light.range = sceneLightEffectiveRange(sceneLight, m_sceneView);
				light.lightType = sceneLight.type == SceneLightType::spot
					                  ? shaderio::LLightTypeSpot
					                  : shaderio::LLightTypePoint;
				light.spotDirection = sceneLightTravelDirection(worldTransform);
				light.spotInnerAngle = sceneLight.innerConeAngle;
				light.spotOuterAngle = std::max(sceneLight.outerConeAngle, sceneLight.innerConeAngle + 0.001f);

				if (sceneLight.type == SceneLightType::spot)
				{
					if (m_lightingModule.gpuDrivenSpotLights.size() < m_lightingModule.lightResources.getMaxSpotLights())
					{
						m_lightingModule.gpuDrivenSpotLights.push_back(light);
					}
				}
				else if (m_lightingModule.gpuDrivenPointLights.size() < m_lightingModule.lightResources.getMaxPointLights())
				{
					m_lightingModule.gpuDrivenPointLights.push_back(light);
				}
			}
			if (params.debugOptions.enableTestPointLights)
			{
				// Synthetic 128 point lights for clustered-culling / multi-light stress tests
				// (opt-in via `--with-test-lights` or the UI checkbox).
				for (const shaderio::LightData& light : m_renderer.getTestPointLights())
				{
					if (m_lightingModule.gpuDrivenPointLights.size() >= m_lightingModule.lightResources.getMaxPointLights())
					{
						break;
					}
					m_lightingModule.gpuDrivenPointLights.push_back(light);
				}
			}
		}
		rebuildFlaxRadianceSources();

		const shaderio::CameraUniforms* camera = params.cameraUniforms;
		const rhi::Extent2D extent = getSceneExtent();
		const glm::mat4 view = camera != nullptr ? camera->view : glm::mat4(1.0f);
		const glm::mat4 projection = camera != nullptr ? camera->projection : glm::mat4(1.0f);
		const glm::mat4 inverseView = glm::inverse(view);
		const uint32_t tileCountX = (extent.width + shaderio::LTileSizeX - 1u) / shaderio::LTileSizeX;
		const uint32_t tileCountY = (extent.height + shaderio::LTileSizeY - 1u) / shaderio::LTileSizeY;
		shaderio::LightingUniforms lightingUniforms{};
		const shaderio::ShadowUniforms* shadowData = getCSMShadowResources().getShadowUniformsData();
		if (shadowData != nullptr)
		{
			for (int i = 0; i < shaderio::LCascadeCount; ++i)
			{
				lightingUniforms.light.worldToShadow[i] = shadowData->cascadeViewProjection[i];
			}
			const shaderio::CascadeShadowParams& sourceCascadeParams = shadowData->cascadeSplitDistances;
			shaderio::CascadeShadowParams& lightingCascadeParams =
				lightingUniforms.light.cascadeSplitDistances;
			lightingCascadeParams.x = sourceCascadeParams.x;
			lightingCascadeParams.y = sourceCascadeParams.y;
			lightingCascadeParams.z = sourceCascadeParams.z;
			lightingCascadeParams.w = sourceCascadeParams.w;
			lightingCascadeParams.invDepthRange = sourceCascadeParams.invDepthRange;
			lightingCascadeParams.worldTexelSize = sourceCascadeParams.worldTexelSize;
		}
	lightingUniforms.light.lightDirectionAndShadowStrength =
		glm::vec4(glm::normalize(-params.lightSettings.direction), params.lightSettings.shadowStrength);
	lightingUniforms.light.lightColorAndNormalBias =
		glm::vec4(params.lightSettings.color, params.lightSettings.normalBias);
	const glm::vec3 effectiveLightDirection = glm::normalize(-params.lightSettings.direction);
	const glm::vec3 effectiveLightColor = params.lightSettings.color;
	const glm::vec3 lightDirectionDelta = effectiveLightDirection - m_radianceCacheModule.cachedLightDirection;
	const glm::vec3 lightColorDelta = effectiveLightColor - m_radianceCacheModule.cachedLightColor;
	const bool flaxLightChanged = m_radianceCacheModule.cachedFlaxLightValid
		&& (glm::dot(lightDirectionDelta, lightDirectionDelta) > 1.0e-8f
			|| glm::dot(lightColorDelta, lightColorDelta) > 1.0e-8f);
	// Cache for FlaxDDGI trace shader (R5: use real scene light, not hardcoded).
	m_radianceCacheModule.cachedLightDirection = effectiveLightDirection;
	m_radianceCacheModule.cachedLightColor = effectiveLightColor;
	m_radianceCacheModule.cachedFlaxLightValid = true;
	if (flaxLightChanged && m_radianceCacheModule.flaxDDGIPass != nullptr)
	{
		// Probe history stores direct-sun injection and must not survive a light edit.
		m_radianceCacheModule.flaxDDGIPass->requestRuntimeReset();
	}
		lightingUniforms.light.ambientColorAndTexelSize =
			glm::vec4(params.lightSettings.ambient,
			          1.0f / static_cast<float>(std::max(1u, getCSMShadowResources().getCascadeResolution())));
		lightingUniforms.light.shadowMetrics =
			glm::vec4(1.0f / static_cast<float>(std::max(1u, getCSMShadowResources().getCascadeResolution())),
			          params.lightSettings.depthBias,
			          params.lightSettings.normalBias,
			          static_cast<float>(getCSMShadowResources().getCascadeCount()));
		const bool disableIBLForFlax = isFlaxStyleDDGIRequested()
			&& (getDDGIConfig().flaxGIDisableIBL || params.debugOptions.flaxGIDisableIBL);
		const bool flaxIBLEnvironmentEnabled =
			params.debugOptions.enableIBL && !disableIBLForFlax && getIBLEnvironmentLoaded();
		const float requestedIBLEnvironmentIntensity =
			std::max(params.debugOptions.iblIntensity, 0.0f);
		const bool flaxIBLEnvironmentChanged =
			flaxIBLEnvironmentEnabled != m_lightingModule.cachedIBLEnvironmentEnabled
			|| (flaxIBLEnvironmentEnabled
				&& std::abs(requestedIBLEnvironmentIntensity - m_cachedIBLEnvironmentIntensity) > 1.0e-4f);
		m_lightingModule.cachedIBLEnvironmentEnabled = flaxIBLEnvironmentEnabled;
		m_cachedIBLEnvironmentIntensity =
			flaxIBLEnvironmentEnabled ? requestedIBLEnvironmentIntensity : 0.0f;
		if (flaxIBLEnvironmentChanged && m_radianceCacheModule.flaxDDGIPass != nullptr)
		{
			// Environment miss radiance is accumulated into probe history. Any
			// effective IBL state/intensity change must discard the old field.
			m_radianceCacheModule.flaxDDGIPass->requestRuntimeReset();
		}
		lightingUniforms.light.iblParams =
			glm::vec4(params.debugOptions.enableIBL && !disableIBLForFlax ? 1.0f : 0.0f,
			          params.debugOptions.iblIntensity,
			          static_cast<float>(m_lightingModule.iblResources.isSplitSumReady()
				                             ? m_lightingModule.iblResources.getMaxMipLevel()
				                             : (getIBLEnvironmentMipCount() > 0
					                                ? getIBLEnvironmentMipCount() - 1u
					                                : 0u)),
			          getIBLEnvironmentLoaded() ? 1.0f : 0.0f);
		lightingUniforms.light.iblDebugInfo =
			glm::vec4(static_cast<float>(params.debugOptions.iblDebugMode),
			          m_lightingModule.iblResources.isSplitSumReady() ? 1.0f : 0.0f, 0.0f, 0.0f);
		// phase7Info.x: AO active (RTAO if active, else GTAO if RTGI is off & pipelines ready).
		// phase7Info.y: SSR active (suppressed when RTGI reflections replace SSR).
		// phase7Info.z: RTGI debug view selector.
		// phase7Info.w: 2.B Stochastic RT Direct Lighting active (bypasses CSM + point-light loop).
		const bool gtaoActive = !isRTGIEnabled() && !isRTAOActive()
			&& params.debugOptions.enableAO && !m_screenSpaceModule.targets.aoDenoisedView.isNull()
			&& !m_screenSpaceModule.gtaoPipelineHandle.isNull() && !m_screenSpaceModule.aoDenoisePipelineHandle.isNull();
		const bool aoActive = isRTAOActive() || gtaoActive;
		const bool ssrActive = !isRTGIEnabled()
			&& params.debugOptions.enableSSR && !m_screenSpaceModule.targets.ssrRawView.isNull()
			&& !m_screenSpaceModule.ssrTracePipelineHandle.isNull() && !m_screenSpaceModule.ssrDenoisePipelineHandle.isNull();
		lightingUniforms.light.phase7Info =
			glm::vec4(aoActive ? 1.0f : 0.0f,
			          ssrActive ? 1.0f : 0.0f,
			          isRTGIEnabled() ? static_cast<float>(getDDGIConfig().rtgiDebugView) : 0.0f,
			          isHybridRTDirectLightingActive() ? 1.0f : 0.0f);
		// DDGI sampling (Wave D3-1): only flag the path on when every GPU-side
		// dependency exists (volume, position BDA, lighting atlas views). The
		// zero-initialized fields otherwise keep the shader on the original
		// ambient/IBL path (ddgiGridDimsAndEnabled.w == 0). FlaxGI currently
		// bridges through the same probe atlases, so this uses the shared probe
		// data gate rather than the Current-DDGI-only mode gate.
		const DDGIConfig& ddgiConfig = getDDGIConfig();
		if (isFlaxStyleDDGIRequested())
		{
			const uint32_t sourceCount = static_cast<uint32_t>(std::min<size_t>(
				m_radianceCacheModule.flaxRadianceSources.size(), static_cast<size_t>(shaderio::LFlaxDDGIMaxRadianceSources)));
			lightingUniforms.light.ddgiFlaxRadianceSourceParams = glm::uvec4(sourceCount, 0u, 0u, 0u);
			for (uint32_t sourceIndex = 0; sourceIndex < sourceCount; ++sourceIndex)
			{
				lightingUniforms.light.ddgiFlaxRadianceSources[sourceIndex] =
					m_radianceCacheModule.flaxRadianceSources[sourceIndex];
			}
		}
		const float flaxGIDebugMode = static_cast<float>(std::max(params.debugOptions.flaxGIDebugMode, 0));
		const float flaxGIDebugScale = std::max(params.debugOptions.flaxGIDebugScale, 0.0f);
		const float rtgiFlag = isRTGIEnabled() ? 1.0f : 0.0f;
		lightingUniforms.light.ddgiParams2 = glm::vec4(0.0f, flaxGIDebugMode, flaxGIDebugScale, rtgiFlag);
		const FlaxGIOutputSnapshot flaxOutput = m_radianceCacheModule.flaxDDGIPass != nullptr
			? m_radianceCacheModule.flaxDDGIPass->getLightingOutputSnapshot(params.debugOptions, m_reconstructionModule.history.frame.temporalFrameCounter)
			: FlaxGIOutputSnapshot{};
		const bool flaxTexturesReady = isDDGIProbeDataPathEnabled() && m_radianceCacheModule.flaxDDGIPass != nullptr
			&& m_radianceCacheModule.flaxDDGIPass->isReady() && flaxOutput.isValid()
			&& !m_radianceCacheModule.flaxDDGIPass->getProbesDataView().isNull()
			&& !m_radianceCacheModule.flaxDDGIPass->getProbesDistanceOutputView(flaxOutput.atlas.parity).isNull()
			&& !m_radianceCacheModule.flaxDDGIPass->getProbesIrradianceOutputView(flaxOutput.atlas.parity).isNull();
		if (flaxTexturesReady)
		{
			lightingUniforms.light.ddgiGridDimsAndEnabled = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
			lightingUniforms.light.ddgiParams0 =
				glm::vec4(ddgiConfig.ddgiWeight, ddgiConfig.ddgiGamma, ddgiConfig.normalBias, 0.0f);
			const uint32_t cascadeCount =
				std::min(flaxOutput.spatial.cascadeCount, kFlaxGIMaxPublishedCascades);
			lightingUniforms.light.ddgiFlaxEnabledAndCascades =
				glm::vec4(1.0f,
				          static_cast<float>(cascadeCount),
				          1.0f,
				          ddgiConfig.viewBias);
			for (uint32_t c = 0; c < cascadeCount; ++c)
			{
				const FlaxGICascadeSpatialSnapshot& cascade = flaxOutput.spatial.cascades[c];
				lightingUniforms.light.ddgiFlaxOriginAndSpacing[c] =
					glm::vec4(cascade.origin[0], cascade.origin[1], cascade.origin[2], cascade.spacing);
				lightingUniforms.light.ddgiFlaxBlendOrigin[c] =
					glm::vec4(cascade.blendOrigin[0], cascade.blendOrigin[1], cascade.blendOrigin[2], 0.0f);
				lightingUniforms.light.ddgiFlaxScrollOffsets[c] =
					glm::ivec4(cascade.scrollOffset[0], cascade.scrollOffset[1], cascade.scrollOffset[2], 0);
			}
			lightingUniforms.light.ddgiFlaxCountsAndRays =
				glm::uvec4(flaxOutput.spatial.probeCounts[0],
				           flaxOutput.spatial.probeCounts[1],
				           flaxOutput.spatial.probeCounts[2],
				           ddgiConfig.raysPerProbe);
			lightingUniforms.light.ddgiFlaxGammaWeightMaxDist =
				glm::vec4(ddgiConfig.ddgiGamma,
				          ddgiConfig.probeHistoryWeight,
				          ddgiConfig.maxDistance,
				          ddgiConfig.indirectLightingIntensity);
			lightingUniforms.light.ddgiFlaxFallbackIrradiance =
				glm::vec4(ddgiConfig.fallbackIrradiance.x,
				          ddgiConfig.fallbackIrradiance.y,
				          ddgiConfig.fallbackIrradiance.z,
				          ddgiConfig.normalBias);
		}

const shaderio::LightCoarseCullingUniforms coarseUniforms{
			.viewProjection = camera != nullptr ? camera->viewProjection : glm::mat4(1.0f),
			.cameraRight = glm::vec4(glm::normalize(glm::vec3(inverseView[0])), 0.0f),
			.cameraUp = glm::vec4(glm::normalize(glm::vec3(inverseView[1])), 0.0f),
			.screenTileInfo = glm::vec4(extent.width, extent.height, tileCountX, tileCountY),
			.lightCountInfo = glm::vec4(static_cast<float>(m_lightingModule.gpuDrivenPointLights.size()),
			                            static_cast<float>(m_lightingModule.gpuDrivenSpotLights.size()), 0.0f, 0.0f),
			.debugInfo = glm::vec4(params.debugOptions.showLightCoarseCullingHeatmap ? 1.0f : 0.0f,
			                       params.debugOptions.showClusteredLightingHeatmap ? 1.0f : 0.0f,
			                       params.debugOptions.showClusteredLightingOverflow ? 1.0f : 0.0f,
			                       params.debugOptions.enableClusteredLighting ? 1.0f : 0.0f),
		};
		const shaderio::ClusteredLightUniforms clusteredUniforms{
			.screenSizeAndClusterInfo = glm::vec4(extent.width, extent.height, shaderio::LClusterGridSizeX,
			                                      shaderio::LClusterGridSizeY),
			.clusterZAndLightInfo = glm::vec4(shaderio::LClusterGridSizeZ, shaderio::LMaxLightsPerCluster,
			                                  static_cast<float>(m_lightingModule.gpuDrivenPointLights.size()),
			                                  static_cast<float>(m_lightingModule.gpuDrivenSpotLights.size())),
			.clipInfo = glm::vec4(0.01f, 1000.0f, 1.0f, 0.0f),
			.debugInfo = glm::vec4(params.debugOptions.enableClusteredLighting ? 1.0f : 0.0f,
			                       params.debugOptions.showClusteredLightingHeatmap ? 1.0f : 0.0f,
			                       params.debugOptions.showClusteredLightingOverflow ? 1.0f : 0.0f,
			                       (getTemporalFrameCounter() % shaderio::LClusterStatsPeriod) == 0u
			                         ? 1.0f : 0.0f),
			.viewMatrix = view,
			.projectionMatrix = projection,
			.invProjectionMatrix = glm::inverse(projection),
			.invViewMatrix = inverseView,
		};
		m_lightingModule.lightResources.updateLights(frameIndex, m_lightingModule.gpuDrivenPointLights, m_lightingModule.gpuDrivenSpotLights);
		m_lightingModule.lightResources.updateUniforms(frameIndex, lightingUniforms, coarseUniforms, clusteredUniforms);
		updateLightingArgumentTable(frameIndex, flaxOutput);
	}

	rhi::ArgumentTableHandle GPUDrivenRenderer::getCurrentLightCullingArgumentTable() const
	{
		const uint32_t frameIndex = getCurrentFrameIndexHint();
		return frameIndex < m_lightingModule.lightCoarseCullingArgumentTables.size()
			       ? m_lightingModule.lightCoarseCullingArgumentTables[frameIndex]
			       : rhi::ArgumentTableHandle{};
	}

	void GPUDrivenRenderer::updateLightingArgumentTable(
		uint32_t frameIndex, const FlaxGIOutputSnapshot& flaxOutput)
	{
		if (frameIndex >= m_lightingModule.lightingInputArgumentTables.size() || m_lightingModule.lightingInputArgumentTables[frameIndex].isNull())
		{
			return;
		}

		if (m_frameTargets.surface.sceneDepthView.isNull() || m_frameTargets.surface.sceneColorHdrView.isNull())
		{
			return;
		}
		for (uint32_t i = 0; i < kPackedGBufferTargetCount; ++i)
		{
			if (m_frameTargets.surface.gbufferViews[i].isNull())
			{
				return;
			}
		}

		const auto viewOr = [](rhi::TextureViewHandle h, rhi::TextureViewHandle fb) { return h.isNull() ? fb : h; };

		const rhi::TextureViewHandle fallbackColor = m_frameTargets.surface.gbufferViews[0];
		const rhi::TextureViewHandle fallbackDepth = m_frameTargets.surface.sceneDepthView;
		std::array<rhi::TextureViewHandle, kGPUDrivenLightPassTextureCount> texViews{};
		for (uint32_t i = 0; i < kPackedGBufferTargetCount; ++i)
		{
			texViews[i] = m_frameTargets.surface.gbufferViews[i];
		}
		texViews[kGPUDrivenLightPassDepthTextureIndex] = m_frameTargets.surface.sceneDepthView;
		texViews[kGPUDrivenLightPassSceneColorHdrIndex] = m_frameTargets.surface.sceneColorHdrView;
		texViews[kGPUDrivenLightPassBloomHalfIndex] = viewOr(m_postProcessModule.postProcessTargets.bloomHalfView, fallbackColor);
		texViews[kGPUDrivenLightPassBloomQuarterIndex] = viewOr(m_postProcessModule.postProcessTargets.bloomQuarterView, fallbackColor);
		texViews[kGPUDrivenLightPassBloomEighthIndex] = viewOr(m_postProcessModule.postProcessTargets.bloomEighthView, fallbackColor);
		texViews[kGPUDrivenLightPassBloomSixteenthIndex] = viewOr(m_postProcessModule.postProcessTargets.bloomSixteenthView, fallbackColor);
		texViews[kGPUDrivenLightPassBloomThirtySecondIndex] = viewOr(m_postProcessModule.postProcessTargets.bloomThirtySecondView, fallbackColor);
		texViews[kGPUDrivenLightPassBloomUpsampleSixteenthIndex] = viewOr(
			m_postProcessModule.postProcessTargets.bloomUpsampleSixteenthView, fallbackColor);
		texViews[kGPUDrivenLightPassBloomUpsampleEighthIndex] =
			viewOr(m_postProcessModule.postProcessTargets.bloomUpsampleEighthView, fallbackColor);
		texViews[kGPUDrivenLightPassBloomUpsampleQuarterIndex] = viewOr(m_postProcessModule.postProcessTargets.bloomUpsampleQuarterView,
		                                                                fallbackColor);
		texViews[kGPUDrivenLightPassBloomOutputIndex] = viewOr(m_postProcessModule.postProcessTargets.bloomOutputView, fallbackColor);
		texViews[kGPUDrivenLightPassColorGradingLutIndex] = viewOr(m_postProcessModule.postProcessTargets.colorGradingLutView, fallbackColor);
		texViews[kGPUDrivenLightPassVelocityIndex] = viewOr(m_frameTargets.temporal.velocityView, fallbackColor);
		texViews[kGPUDrivenLightPassHistoryReadIndex] = viewOr(m_frameTargets.temporal.sceneColorHistoryReadView, fallbackColor);
		texViews[kGPUDrivenLightPassHistoryWriteIndex] = viewOr(m_frameTargets.temporal.sceneColorHistoryWriteView, fallbackColor);
		texViews[kGPUDrivenLightPassIBLEnvironmentIndex] = viewOr(m_lightingModule.iblEnvironmentView, fallbackColor);
		texViews[kGPUDrivenLightPassAOIndex] = isRTAOActive()
			? viewOr(m_hybridRTModule.stochasticDirectLightFeature.getRTAOResolvedView(), fallbackDepth)
			: viewOr(m_screenSpaceModule.targets.aoDenoisedView, fallbackDepth);
		texViews[kGPUDrivenLightPassSSRIndex] = viewOr(m_screenSpaceModule.targets.ssrDenoisedView, fallbackColor);
		// T5.1: lighting samples the batch-6 denoised resolved targets.
		texViews[kGPUDrivenLightPassRTGIIrradianceIndex] = viewOr(m_reconstructionModule.targets.rtgiDiffuseResolvedView, fallbackColor);
		texViews[kGPUDrivenLightPassRTReflectionIndex] = viewOr(m_reconstructionModule.targets.rtReflectionResolvedView, fallbackColor);
		// T6.3 debug views: raw diffuse / raw reflection / latest temporal history.
		texViews[kGPUDrivenLightPassRTGIDiffuseRawIndex] = viewOr(m_hybridRTModule.targets.rtgiDiffuseRawView, fallbackColor);
		texViews[kGPUDrivenLightPassRTReflectionRawIndex] = viewOr(m_hybridRTModule.targets.rtReflectionRawView, fallbackColor);
		texViews[kGPUDrivenLightPassRTGIHistoryIndex] = viewOr(
			m_reconstructionModule.targets.rtgiDiffuseHistoryView[static_cast<uint32_t>((getTemporalFrameCounter() & 1u) ^ 1u)],
			fallbackColor);
		// Phase 3C: 2.B Stochastic RT Direct Lighting resolved targets.
		texViews[kGPUDrivenLightPassRTDirectDiffuseIndex] = viewOr(
			m_hybridRTModule.stochasticDirectLightFeature.getDirectDiffuseResolvedView(), fallbackColor);
		texViews[kGPUDrivenLightPassRTDirectSpecularIndex] = viewOr(
			m_hybridRTModule.stochasticDirectLightFeature.getDirectSpecularResolvedView(), fallbackColor);
		// Slots 21-22 remain placeholder-bound until the lighting table is decoupled;
		// FlaxGI binds its published atlases at slots 23-25.
		texViews[kGPUDrivenLightPassDDGIIrradianceIndex] = fallbackColor;
		texViews[kGPUDrivenLightPassDDGIDepthIndex] = fallbackColor;
		const rhi::TextureViewHandle flaxDataView = m_radianceCacheModule.flaxDDGIPass != nullptr && flaxOutput.isValid()
			? m_radianceCacheModule.flaxDDGIPass->getProbesDataView() : rhi::TextureViewHandle{};
		const rhi::TextureViewHandle flaxDistanceView = m_radianceCacheModule.flaxDDGIPass != nullptr && flaxOutput.isValid()
			? m_radianceCacheModule.flaxDDGIPass->getProbesDistanceOutputView(flaxOutput.atlas.parity)
			: rhi::TextureViewHandle{};
		const rhi::TextureViewHandle flaxIrradianceView = m_radianceCacheModule.flaxDDGIPass != nullptr && flaxOutput.isValid()
			? m_radianceCacheModule.flaxDDGIPass->getProbesIrradianceOutputView(flaxOutput.atlas.parity)
			: rhi::TextureViewHandle{};
		texViews[kGPUDrivenLightPassFlaxProbesDataIndex] = viewOr(flaxDataView, fallbackColor);
		texViews[kGPUDrivenLightPassFlaxProbesDistanceIndex] = viewOr(flaxDistanceView, fallbackColor);
		texViews[kGPUDrivenLightPassFlaxProbesIrradianceIndex] = viewOr(flaxIrradianceView, fallbackColor);

		const rhi::TextureViewHandle shadowView = viewOr(getShadowMapView(), fallbackDepth);

		// IBLResources now owns RHI sampler handles directly; cache them lazily so the
		// lighting table can fall back before the IBL resources finish initializing.
		if (m_lightingModule.iblCubeSamplerHandle.isNull())
		{
			m_lightingModule.iblCubeSamplerHandle = m_lightingModule.iblResources.getCubeMapSampler();
		}
		if (m_lightingModule.iblLutSamplerHandle.isNull())
		{
			m_lightingModule.iblLutSamplerHandle = m_lightingModule.iblResources.getLUTSampler();
		}
		const rhi::SamplerHandle iblCubeSampler = m_lightingModule.iblCubeSamplerHandle.isNull()
			                                          ? m_linearClampSamplerHandle
			                                          : m_lightingModule.iblCubeSamplerHandle;
		const rhi::SamplerHandle iblLutSampler = m_lightingModule.iblLutSamplerHandle.isNull()
			                                         ? m_linearClampSamplerHandle
			                                         : m_lightingModule.iblLutSamplerHandle;

		const bool useSeparateSamplerBinding =
			getRHIDevice().getBackendInfo().type == rhi::BackendType::metal;
		std::vector<rhi::ArgumentWrite> writes;
		writes.reserve(kGPUDrivenLightPassTextureCount + 5);
		for (uint32_t i = 0; i < kGPUDrivenLightPassTextureCount; ++i)
		{
			writes.push_back(rhi::ArgumentWrite{
				.binding = shaderio::LBindTextures,
				.arrayElement = i,
				.type = useSeparateSamplerBinding
					? rhi::ArgumentType::sampledTexture
					: rhi::ArgumentType::combinedImageSampler,
				.textureView = texViews[i],
				.sampler = useSeparateSamplerBinding
					? rhi::SamplerHandle{}
					: m_linearClampSamplerHandle,
			});
		}
		if (useSeparateSamplerBinding)
		{
			writes.push_back(rhi::ArgumentWrite{
				.binding = shaderio::LBindSharedTextureSampler,
				.type = rhi::ArgumentType::sampler,
				.sampler = m_linearClampSamplerHandle,
			});
		}
		// FlaxDDGI atlases live in the General resource state (compute storage
		// writes), so their sampled descriptors must use the readWrite intent.
		if (!flaxDataView.isNull())
		{
			writes[kGPUDrivenLightPassFlaxProbesDataIndex].accessIntent = rhi::ArgumentAccessIntent::readWrite;
		}
		if (!flaxDistanceView.isNull())
		{
			writes[kGPUDrivenLightPassFlaxProbesDistanceIndex].accessIntent = rhi::ArgumentAccessIntent::readWrite;
		}
		if (!flaxIrradianceView.isNull())
		{
			writes[kGPUDrivenLightPassFlaxProbesIrradianceIndex].accessIntent = rhi::ArgumentAccessIntent::readWrite;
		}
		if (!m_reconstructionModule.targets.rtgiDiffuseResolvedView.isNull())
		{
			writes[kGPUDrivenLightPassRTGIIrradianceIndex].accessIntent = rhi::ArgumentAccessIntent::readWrite;
		}
		if (!m_reconstructionModule.targets.rtReflectionResolvedView.isNull())
		{
			writes[kGPUDrivenLightPassRTReflectionIndex].accessIntent = rhi::ArgumentAccessIntent::readWrite;
		}
		if (!m_hybridRTModule.targets.rtgiDiffuseRawView.isNull())
		{
			writes[kGPUDrivenLightPassRTGIDiffuseRawIndex].accessIntent = rhi::ArgumentAccessIntent::readWrite;
		}
		if (!m_hybridRTModule.targets.rtReflectionRawView.isNull())
		{
			writes[kGPUDrivenLightPassRTReflectionRawIndex].accessIntent = rhi::ArgumentAccessIntent::readWrite;
		}
		if (!m_reconstructionModule.targets.rtgiDiffuseHistoryView[static_cast<uint32_t>((getTemporalFrameCounter() & 1u) ^ 1u)].isNull())
		{
			writes[kGPUDrivenLightPassRTGIHistoryIndex].accessIntent = rhi::ArgumentAccessIntent::readWrite;
		}
		writes.push_back(rhi::ArgumentWrite{
			.binding = shaderio::LBindShadowMap, .type = rhi::ArgumentType::combinedImageSampler,
			.textureView = shadowView, .sampler = m_shadowModule.shadowPointClampSamplerHandle
		});
		writes.push_back(rhi::ArgumentWrite{
			.binding = shaderio::LBindIBLIrradiance, .type = rhi::ArgumentType::combinedImageSampler,
			.textureView = m_lightingModule.iblResources.getIrradianceMapView(), .sampler = iblCubeSampler
		});
		writes.push_back(rhi::ArgumentWrite{
			.binding = shaderio::LBindIBLPrefiltered, .type = rhi::ArgumentType::combinedImageSampler,
			.textureView = m_lightingModule.iblResources.getPrefilteredMapView(), .sampler = iblCubeSampler
		});
		writes.push_back(rhi::ArgumentWrite{
			.binding = shaderio::LBindIBLBrdfLut, .type = rhi::ArgumentType::combinedImageSampler,
			.textureView = m_lightingModule.iblResources.getDFGLUTView(), .sampler = iblLutSampler
		});

		m_renderer.updateArgumentTable(m_lightingModule.lightingInputArgumentTables[frameIndex], writes.data(),
		                               static_cast<uint32_t>(writes.size()));

		// Lighting-pass copy: swap the live colour target view for a read-only one so the
		// descriptor stays legal while the pass renders into that target. Only this pass
		// uses the copy, so the shared table keeps the real view for downstream passes.
		if (frameIndex < m_lightingModule.lightOpaqueInputArgumentTables.size()
			&& !m_lightingModule.lightOpaqueInputArgumentTables[frameIndex].isNull())
		{
			// Slots that are render targets (or storage images) in some other pass of this
			// frame. A descriptor's imageLayout is fixed when the table is written, and must
			// agree with the layout the image actually has. So a pass that renders into such
			// a target must not bind it as a sample source -- even when its shader never reads
			// it, because Vulkan validation records the descriptor's layout as the image's
			// known layout and then reports the owning pass's barrier as a mismatch
			// (VUID-VkImageMemoryBarrier2-oldLayout-01197 / ...-imageLayout-00344).
			const auto isBloomSlot = [](uint32_t slot)
			{
				return slot >= kGPUDrivenLightPassBloomHalfIndex
					&& slot <= kGPUDrivenLightPassBloomOutputIndex
					&& slot != kGPUDrivenLightPassVelocityIndex
					&& slot != kGPUDrivenLightPassHistoryReadIndex
					&& slot != kGPUDrivenLightPassHistoryWriteIndex
					&& slot != kGPUDrivenLightPassIBLEnvironmentIndex
					&& slot != kGPUDrivenLightPassAOIndex
					&& slot != kGPUDrivenLightPassSSRIndex;
			};
			const auto isRenderTargetSlot = [](uint32_t slot)
			{
				if (slot == kGPUDrivenLightPassSceneColorHdrIndex
					|| slot == kGPUDrivenLightPassVelocityIndex
					|| slot == kGPUDrivenLightPassHistoryReadIndex
					|| slot == kGPUDrivenLightPassHistoryWriteIndex)
				{
					return true;
				}
				if (slot < kGPUDrivenLightPassBloomHalfIndex
					|| slot > kGPUDrivenLightPassBloomOutputIndex)
				{
					return false;
				}
				// The bloom range also contains velocity/history/IBL/AO/SSR slots.
				return slot == kGPUDrivenLightPassBloomHalfIndex
					|| slot == kGPUDrivenLightPassBloomQuarterIndex
					|| slot == kGPUDrivenLightPassBloomEighthIndex
					|| slot == kGPUDrivenLightPassBloomSixteenthIndex
					|| slot == kGPUDrivenLightPassBloomThirtySecondIndex
					|| slot == kGPUDrivenLightPassBloomUpsampleSixteenthIndex
					|| slot == kGPUDrivenLightPassBloomUpsampleEighthIndex
					|| slot == kGPUDrivenLightPassBloomUpsampleQuarterIndex
					|| slot == kGPUDrivenLightPassBloomOutputIndex;
			};

			// Variant A: passes that sample none of those slots (light, sky, skybox, forward,
			// velocity, culling, AO, SSR). The bloom downsample samples the bloom slots and must
			// use the full table.
			std::vector<rhi::ArgumentWrite> lightWrites = writes;
			for (rhi::ArgumentWrite& write : lightWrites)
			{
				if (write.binding == static_cast<uint32_t>(shaderio::LBindTextures)
					&& isRenderTargetSlot(write.arrayElement))
				{
					write.textureView = fallbackColor;
				}
			}
			m_renderer.updateArgumentTable(m_lightingModule.lightOpaqueInputArgumentTables[frameIndex], lightWrites.data(),
			                               static_cast<uint32_t>(lightWrites.size()));

			// Variant B: the bloom prefilter samples scene colour and the history write image
			// but renders into the bloom mip chain, so only the bloom slots substitute.
			if (frameIndex < m_postProcessModule.bloomPrefilterArgumentTables.size()
				&& !m_postProcessModule.bloomPrefilterArgumentTables[frameIndex].isNull())
			{
				std::vector<rhi::ArgumentWrite> bloomWrites = writes;
				for (rhi::ArgumentWrite& write : bloomWrites)
				{
					if (write.binding == static_cast<uint32_t>(shaderio::LBindTextures)
						&& isBloomSlot(write.arrayElement))
					{
						write.textureView = fallbackColor;
					}
				}
				m_renderer.updateArgumentTable(m_postProcessModule.bloomPrefilterArgumentTables[frameIndex], bloomWrites.data(),
				                               static_cast<uint32_t>(bloomWrites.size()));
			}
		}

		if (frameIndex < m_postProcessModule.bloomStepInputArgumentTables.size())
		{
			constexpr std::array<std::array<uint32_t, 2>, 4> bloomStepInputSources{{
				{{kGPUDrivenLightPassBloomHalfIndex, ~0u}},
				{{kGPUDrivenLightPassBloomQuarterIndex, ~0u}},
				{{kGPUDrivenLightPassBloomQuarterIndex, kGPUDrivenLightPassBloomEighthIndex}},
				{{kGPUDrivenLightPassBloomHalfIndex, kGPUDrivenLightPassBloomUpsampleQuarterIndex}},
			}};
			for (uint32_t step = 0; step < 4u; ++step)
			{
				const rhi::ArgumentTableHandle stepTable = m_postProcessModule.bloomStepInputArgumentTables[frameIndex][step];
				if (stepTable.isNull())
				{
					continue;
				}
				std::array<rhi::ArgumentWrite, kGPUDrivenLightPassTextureCount + 5> stepWrites{};
				for (size_t writeIndex = 0; writeIndex < writes.size(); ++writeIndex)
				{
					stepWrites[writeIndex] = writes[writeIndex];
				}
				const uint32_t sourceIndex = bloomStepInputSources[step][0];
				const uint32_t lowerIndex = bloomStepInputSources[step][1];
				const rhi::ArgumentWrite sourceWrite = writes[sourceIndex];
				for (uint32_t textureIndex = 0; textureIndex < kGPUDrivenLightPassTextureCount; ++textureIndex)
				{
					if (textureIndex == sourceIndex || textureIndex == lowerIndex)
					{
						continue;
					}
					stepWrites[textureIndex] = sourceWrite;
					stepWrites[textureIndex].arrayElement = textureIndex;
				}
				m_renderer.updateArgumentTable(stepTable, stepWrites.data(),
				                               static_cast<uint32_t>(writes.size()));
			}
		}

		// TAA binds only its declared inputs. Reuse the scene colour descriptor for
		// every other texture slot, including the live history attachment. The shared
		// table already has its full set of views for downstream passes.
		if (frameIndex < m_reconstructionModule.taaResolveInputArgumentTables.size()
			&& !m_reconstructionModule.taaResolveInputArgumentTables[frameIndex].isNull())
		{
			std::array<rhi::ArgumentWrite, kGPUDrivenLightPassTextureCount + 5> taaWrites{};
			for (size_t writeIndex = 0; writeIndex < writes.size(); ++writeIndex)
			{
				taaWrites[writeIndex] = writes[writeIndex];
			}
			for (uint32_t i = 0; i < kGPUDrivenLightPassTextureCount; ++i)
			{
				if (i == kGPUDrivenLightPassDepthTextureIndex
					|| i == kGPUDrivenLightPassSceneColorHdrIndex
					|| i == kGPUDrivenLightPassHistoryReadIndex
					|| i == kGPUDrivenLightPassVelocityIndex)
				{
					continue;
				}

				taaWrites[i] = writes[kGPUDrivenLightPassSceneColorHdrIndex];
				taaWrites[i].arrayElement = i;
			}
			m_renderer.updateArgumentTable(m_reconstructionModule.taaResolveInputArgumentTables[frameIndex], taaWrites.data(),
			                               static_cast<uint32_t>(writes.size()));
		}

		if (frameIndex < m_postProcessModule.finalColorInputArgumentTables.size()
			&& !m_postProcessModule.finalColorInputArgumentTables[frameIndex].isNull())
		{
			constexpr uint32_t kDxcSamplerBinding = 12u;
			std::vector<rhi::ArgumentWrite> finalColorWrites;
			finalColorWrites.reserve(kGPUDrivenLightPassTextureCount * 2u);
			for (uint32_t i = 0; i < kGPUDrivenLightPassTextureCount; ++i)
			{
				finalColorWrites.push_back(rhi::ArgumentWrite{
					.binding = shaderio::LBindTextures,
					.arrayElement = i,
					.type = rhi::ArgumentType::sampledTexture,
					.textureView = texViews[i],
					.accessIntent = writes[i].accessIntent,
				});
				finalColorWrites.push_back(rhi::ArgumentWrite{
					.binding = kDxcSamplerBinding,
					.arrayElement = i,
					.type = rhi::ArgumentType::sampler,
					.sampler = m_linearClampSamplerHandle,
				});
			}
			m_renderer.updateArgumentTable(
				m_postProcessModule.finalColorInputArgumentTables[frameIndex], finalColorWrites.data(),
				static_cast<uint32_t>(finalColorWrites.size()));
		}
		// Buffer bindings 2-8 are written once in initLightingResources (stable light-resource
		// buffers); the coarse-culling table is likewise written once there.
	}


	void GPUDrivenRenderer::syncDepthPrepassBindings(uint32_t frameIndex)
	{
		if (m_surfaceModule.depthPrepass == nullptr)
		{
			return;
		}
		const uint32_t frameSlotCount = getFrameSlotCount();
		const bool validFrameIndex = frameSlotCount > 0u && frameIndex < frameSlotCount;
		const std::span<const uint32_t> opaqueDrawIndices = getOpaqueDrawIndices();
		const std::span<const uint32_t> alphaTestDrawIndices = getAlphaTestDrawIndices();
		MeshPool& meshPool = getMeshPool();
		bool hasRepresentativeMesh = false;
		for (uint32_t drawIndex : opaqueDrawIndices)
		{
			MeshHandle meshHandle = kNullMeshHandle;
			if (tryGetMeshHandleForDrawIndex(drawIndex, meshHandle) && meshPool.tryGet(meshHandle) != nullptr)
			{
				hasRepresentativeMesh = true;
				break;
			}
		}
		if (!hasRepresentativeMesh)
		{
			for (uint32_t drawIndex : alphaTestDrawIndices)
			{
				MeshHandle meshHandle = kNullMeshHandle;
				if (tryGetMeshHandleForDrawIndex(drawIndex, meshHandle) && meshPool.tryGet(meshHandle) != nullptr)
				{
					hasRepresentativeMesh = true;
					break;
				}
			}
		}
		const rhi::BufferHandle vertexBuffer = meshPool.getSharedVertexBufferRHIHandle();
		const rhi::BufferHandle indexBuffer = isMeshletRenderingActive()
			? getMeshletIndexBufferRHIHandle()
			: meshPool.getSharedIndexBufferRHIHandle();

		SceneTransactionDirectDrawView directDraws{};
		if (hasActiveSceneTransactionState())
		{
			const auto drawRecords = getActiveSceneTransactionDrawRecords();
			const auto drawUniforms = getActivePersistentDrawUniforms();
			directDraws = SceneTransactionDirectDrawView{
				.active = true,
				.opaqueDrawIndices = opaqueDrawIndices,
				.alphaTestDrawIndices = alphaTestDrawIndices,
				.drawUniforms = drawUniforms.empty() ? nullptr : drawUniforms.data(),
				.drawUniformCount = static_cast<uint32_t>(drawUniforms.size()),
				.drawRecordCount = static_cast<uint32_t>(drawRecords.size()),
			};
		}

		m_surfaceModule.depthPrepass->setView(DepthPrepassView{
			.visibilityResources = &m_visibilityResources,
			.frameSlotCount = frameSlotCount,
			.sceneTopologyVersion = m_sceneTopologyVersion,
			.previousRawIndirectBuffer = validFrameIndex
				? getPreviousGPUCullingIndirectBufferRHIHandle(frameIndex)
				: rhi::BufferHandle{},
			.previousRawCountBuffer = validFrameIndex
				? getPreviousGPUCullingDrawCountBufferRHIHandle(frameIndex)
				: rhi::BufferHandle{},
			.previousSortedIndirectBuffer = validFrameIndex
				? getPreviousGPUDrivenPersistentIndirectStreamBufferRHIHandle(frameIndex)
				: rhi::BufferHandle{},
			.mdiDrawArgumentTable = getDepthMDIDrawArgumentTable(frameIndex),
			.vertexBuffer = vertexBuffer,
			.indexBuffer = indexBuffer,
			.hasRepresentativeMesh = hasRepresentativeMesh,
			.opaquePipeline = getDepthPrepassOpaquePipelineHandle(),
			.alphaTestPipeline = getDepthPrepassAlphaTestPipelineHandle(),
			.opaqueMDIPipeline = getDepthPrepassOpaqueMDIPipelineHandle(),
			.alphaTestMDIPipeline = getDepthPrepassAlphaTestMDIPipelineHandle(),
			.directDraws = directDraws,
		});
	}

	void GPUDrivenRenderer::syncGBufferPassBindings(uint32_t frameIndex)
	{
		if (m_surfaceModule.gbufferPass == nullptr)
		{
			return;
		}
		const std::span<const uint32_t> opaqueDrawIndices = getOpaqueDrawIndices();
		const std::span<const uint32_t> alphaTestDrawIndices = getAlphaTestDrawIndices();
		MeshPool& meshPool = getMeshPool();
		bool hasRepresentativeMesh = false;
		for (uint32_t drawIndex : opaqueDrawIndices)
		{
			MeshHandle meshHandle = kNullMeshHandle;
			if (tryGetMeshHandleForDrawIndex(drawIndex, meshHandle) && meshPool.tryGet(meshHandle) != nullptr)
			{
				hasRepresentativeMesh = true;
				break;
			}
		}
		if (!hasRepresentativeMesh)
		{
			for (uint32_t drawIndex : alphaTestDrawIndices)
			{
				MeshHandle meshHandle = kNullMeshHandle;
				if (tryGetMeshHandleForDrawIndex(drawIndex, meshHandle) && meshPool.tryGet(meshHandle) != nullptr)
				{
					hasRepresentativeMesh = true;
					break;
				}
			}
		}
		const rhi::BufferHandle vertexBuffer = meshPool.getSharedVertexBufferRHIHandle();
		const rhi::BufferHandle indexBuffer = isMeshletRenderingActive()
			? getMeshletIndexBufferRHIHandle()
			: meshPool.getSharedIndexBufferRHIHandle();

		SceneTransactionDirectDrawView directDraws{};
		if (hasActiveSceneTransactionState())
		{
			const auto drawRecords = getActiveSceneTransactionDrawRecords();
			const auto drawUniforms = getActivePersistentDrawUniforms();
			directDraws = SceneTransactionDirectDrawView{
				.active = true,
				.opaqueDrawIndices = opaqueDrawIndices,
				.alphaTestDrawIndices = alphaTestDrawIndices,
				.drawUniforms = drawUniforms.empty() ? nullptr : drawUniforms.data(),
				.drawUniformCount = static_cast<uint32_t>(drawUniforms.size()),
				.drawRecordCount = static_cast<uint32_t>(drawRecords.size()),
			};
		}

		m_surfaceModule.gbufferPass->setView(GBufferPassView{
			.mdiDrawArgumentTable = getGBufferMDIDrawArgumentTable(frameIndex),
			.vertexBuffer = vertexBuffer,
			.indexBuffer = indexBuffer,
			.hasRepresentativeMesh = hasRepresentativeMesh,
			.opaquePipeline = getGBufferOpaquePipelineHandle(),
			.alphaTestPipeline = getGBufferAlphaTestPipelineHandle(),
			.opaqueMDIPipeline = getGBufferOpaqueMDIPipelineHandle(),
			.alphaTestMDIPipeline = getGBufferAlphaTestMDIPipelineHandle(),
			.directDraws = directDraws,
		});
	}

	void GPUDrivenRenderer::syncVisibilitySortPassBindings(uint32_t frameIndex)
	{
		if (m_visibilitySortPass == nullptr)
		{
			return;
		}
		m_visibilitySortPass->setBindings(getVisibilitySortDispatch(frameIndex));
	}

	void GPUDrivenRenderer::syncClusteredLightCullingPassBindings(uint32_t frameIndex)
	{
		m_lightingModule.bindClusters(frameIndex);
	}

	void GPUDrivenRenderer::syncCSMShadowPassBindings(uint32_t frameIndex)
	{
		if (m_shadowModule.csmShadowPass == nullptr)
		{
			return;
		}
		CSMShadowPassView view{
			.csmResources = &getCSMShadowResources(),
			.opaquePipeline = getCSMShadowOpaquePipelineHandle(),
			.alphaTestPipeline = getCSMShadowPipelineHandle(),
			.cullingPipeline = getShadowCullingPipelineHandle(),
			.cullingArgumentTable = getShadowCullingArgumentTable(frameIndex),
			.shadowIndirectBuffer = getShadowCullingIndirectBufferRHIHandle(frameIndex),
			.shadowPackedVertexBuffer = getShadowPackedVertexBufferRHIHandle(),
			.shadowPackedIndexBuffer = getShadowPackedIndexBufferRHIHandle(),
			.shadowIndirectCapacity = getShadowCullingMeshCapacity(frameIndex),
			.substituteCounters = &m_hybridRTModule.substituteCounters,
		};
		for (uint32_t cascadeIndex = 0; cascadeIndex < kMaxCSMCascadeCount; ++cascadeIndex)
		{
			view.cascadeViews[cascadeIndex] = getCSMCascadeViewHandle(cascadeIndex);
			view.cascadeDrawArgumentTables[cascadeIndex] = getCSMShadowMDIDrawArgumentTable(frameIndex, cascadeIndex);
		}
		m_shadowModule.csmShadowPass->setBindings(view);
	}

	void GPUDrivenRenderer::syncShadowAtlasPassBindings(uint32_t frameIndex)
	{
		m_shadowModule.bindAtlas(getCSMShadowMDIDrawArgumentTable(frameIndex, 0),
			m_hybridRTModule.substituteCounters);
	}

	void GPUDrivenRenderer::syncForwardPassBindings(uint32_t frameIndex)
	{
		if (m_surfaceModule.forwardPass == nullptr)
		{
			return;
		}
		const std::span<const uint32_t> opaqueDrawIndices = getOpaqueDrawIndices();
		const std::span<const uint32_t> alphaDrawIndices = getAlphaTestDrawIndices();
		const std::span<const uint32_t> transparentDrawIndices = getTransparentDrawIndices();
		MeshPool& meshPool = getMeshPool();
		bool hasRepresentativeMesh = false;
		for (uint32_t drawIndex : transparentDrawIndices)
		{
			MeshHandle meshHandle = kNullMeshHandle;
			if (tryGetMeshHandleForDrawIndex(drawIndex, meshHandle) && meshPool.tryGet(meshHandle) != nullptr)
			{
				hasRepresentativeMesh = true;
				break;
			}
		}
		const rhi::BufferHandle vertexBuffer = meshPool.getSharedVertexBufferRHIHandle();
		const rhi::BufferHandle indexBuffer = isMeshletRenderingActive()
			? getMeshletIndexBufferRHIHandle()
			: meshPool.getSharedIndexBufferRHIHandle();
		m_surfaceModule.forwardPass->setDrawView(ForwardDrawView{
			.pipeline = getForwardMDIPipelineHandle(),
			.drawArgumentTable = getMDIDrawArgumentTable(frameIndex),
			.persistentIndirectBuffer = getGPUDrivenPersistentIndirectStreamBufferRHIHandle(frameIndex),
			.vertexBuffer = vertexBuffer,
			.indexBuffer = indexBuffer,
			.opaqueCapacity = static_cast<uint32_t>(opaqueDrawIndices.size()),
			.alphaCapacity = static_cast<uint32_t>(alphaDrawIndices.size()),
			.transparentCapacity = static_cast<uint32_t>(transparentDrawIndices.size()),
			.hasRepresentativeMesh = hasRepresentativeMesh,
		});
	}

	void GPUDrivenRenderer::syncScreenSpacePassBindings(uint32_t frameIndex)
	{
		m_screenSpaceModule.bind(frameIndex, m_hybridRTModule.substituteCounters);
	}

	void GPUDrivenRenderer::markTAAResolveHistoryWrittenThisFrame()
	{
		m_reconstructionModule.history.frame.taaHistoryWrittenThisFrame = true;
		syncPostProcessTemporalBindings();
	}

	void GPUDrivenRenderer::syncPostProcessTemporalBindings()
	{
		m_postProcessModule.bindTemporal({getTAAResolvePipelineHandle(), metalFxTemporalActive()});
	}

	void GPUDrivenRenderer::syncPostProcessPassBindings(uint32_t frameIndex)
	{
		m_reconstructionModule.bindTemporal(m_renderer.hasRHIDevice() ? &getRHIDevice() : nullptr,
			getSceneDepthImage(), getTAAResolveInputArgumentTable(frameIndex));
		const PostProcessTemporalView temporal{
			.taaResolvePipeline = getTAAResolvePipelineHandle(),
			.metalFxTemporalActive = metalFxTemporalActive(),
		};
		if (m_postProcessModule.bloomPrefilterPass != nullptr)
		{
			m_postProcessModule.bloomPrefilterPass->setBindings(PostProcessPassBindings{
				.target = PostProcessTarget{
					.image = getBloomHalfImage(),
					.view = getBloomHalfView(),
					.extent = getBloomHalfExtent(),
				},
				.pipeline = getBloomPrefilterPipelineHandle(),
				.inputArgumentTable = getBloomPrefilterInputArgumentTable(frameIndex),
				.temporal = temporal,
			});
		}
		if (m_postProcessModule.bloomDownsamplePass != nullptr)
		{
			BloomDownsamplePassBindings bloomBindings{
				.halfTarget = PostProcessTarget{
					.image = getBloomHalfImage(),
					.view = getBloomHalfView(),
					.extent = getBloomHalfExtent(),
				},
				.quarterTarget = PostProcessTarget{
					.image = getBloomQuarterImage(),
					.view = getBloomQuarterView(),
					.extent = getBloomQuarterExtent(),
				},
				.eighthTarget = PostProcessTarget{
					.image = getBloomEighthImage(),
					.view = getBloomEighthView(),
					.extent = getBloomEighthExtent(),
				},
				.upsampleQuarterTarget = PostProcessTarget{
					.image = getBloomUpsampleQuarterImage(),
					.view = getBloomUpsampleQuarterView(),
					.extent = getBloomUpsampleQuarterExtent(),
				},
				.outputTarget = PostProcessTarget{
					.image = getBloomOutputImage(),
					.view = getBloomOutputView(),
					.extent = getBloomOutputExtent(),
				},
				.downsamplePipeline = getBloomDownsamplePipelineHandle(),
				.upsamplePipeline = getBloomUpsamplePipelineHandle(),
				.temporal = temporal,
			};
			for (uint32_t step = 0u; step < kBloomDownsampleStepCount; ++step)
			{
				bloomBindings.stepInputArgumentTables[step] = getBloomStepInputArgumentTable(frameIndex, step);
			}
			m_postProcessModule.bloomDownsamplePass->setBindings(bloomBindings);
		}
		if (m_postProcessModule.finalColorPass != nullptr)
		{
			m_postProcessModule.finalColorPass->setBindings(PostProcessPassBindings{
				.target = PostProcessTarget{
					.image = getOutputTextureImage(),
					.view = getOutputTextureView(),
					.extent = getDisplayExtent(),
				},
				.pipeline = getFinalColorPipelineHandle(),
				.inputArgumentTable = getFinalColorInputArgumentTable(frameIndex),
				.temporal = temporal,
			});
		}
	}

	void GPUDrivenRenderer::syncGlobalSDFPassBindings()
	{
		if (m_radianceCacheModule.globalSDFPass == nullptr)
		{
			return;
		}
		const DDGIConfig& ddgiConfig = getDDGIConfig();
		m_radianceCacheModule.globalSDFPass->setBindings(GlobalSDFPass::Bindings{
			.ddgiProbeDataPathEnabled = isDDGIProbeDataPathEnabled(),
			.flaxStyleDDGIRequested = isFlaxStyleDDGIRequested(),
			.flaxGIFreeze = ddgiConfig.flaxGIFreeze,
			.flaxGISingleStep = ddgiConfig.flaxGISingleStep,
		});
	}

	void GPUDrivenRenderer::syncDDGIDebugPassBindings()
	{
		if (m_debugDrawModule.ddgiDebugPass == nullptr)
		{
			return;
		}
		const DDGIConfig& ddgiConfig = getDDGIConfig();
		const auto& cascades = getFlaxDDGICascadeDescs();
		m_debugDrawModule.ddgiDebugPass->setDataView(DDGIDebugDataView{
			.flaxResources = &getFlaxDDGIResources(),
			.cascades = cascades.empty() ? nullptr : cascades.data(),
			.cascadeCount = static_cast<uint32_t>(cascades.size()),
			.sceneColorHdrFormat = getSceneColorHdrFormat(),
			.sceneDepthFormat = getSceneDepthFormat(),
			.ddgiGamma = ddgiConfig.ddgiGamma,
			.flaxStyleDDGIRequested = isFlaxStyleDDGIRequested(),
			.ddgiProbeDataPathEnabled = isDDGIProbeDataPathEnabled(),
		});
	}

	void GPUDrivenRenderer::syncSHaRCResolvePassBindings()
	{
		if (m_radianceCacheModule.sharcResolvePass == nullptr)
		{
			return;
		}
		m_radianceCacheModule.sharcResolvePass->setBindings(SHaRCResolvePass::Bindings{
			.sharcRenderer = &m_radianceCacheModule.sharcRenderer,
			.renderDevice = &m_renderer,
			.active = isSHaRCActive(),
			.pairViewRequested = sharcPairViewRequested(),
		});
	}

	void GPUDrivenRenderer::syncRTGITracePassBindings(uint32_t frameIndex)
	{
		if (m_hybridRTModule.rtgiTracePass == nullptr)
		{
			return;
		}
		m_hybridRTModule.rtgiTracePass->setView(RTGITraceView{
			.asManager = &m_rtSceneModule.asManager,
			.geometryMaterialDB = &m_rtSceneModule.geometryMaterialDB,
			.config = &m_radianceCacheModule.ddgiConfig,
			.telemetry = &m_hybridRTModule.hybridTelemetry,
			.radianceCache = &m_radianceCacheModule.radianceCache,
			.rayScheduler = &m_hybridRTModule.rayScheduler,
			.sharcRenderer = &m_radianceCacheModule.sharcRenderer,
			.renderDevice = &m_renderer,
			.traceExtent = getRTGITraceExtent(),
			.environmentView = getIBLEnvironmentView(),
			.outputView = getRTGIView(),
			.reflectionRawView = getRTReflectionRawView(),
			.prevDepthView = getRTGIPrevDepthView(),
			.instanceBuffer = getRTGIInstanceBuffer(),
			.geometryVertexArena = getRTGeometryVertexArena(),
			.geometryIndexArena = getRTGeometryIndexArena(),
			.pointLightBuffer = getRTGIPointLightBuffer(frameIndex),
			.spotLightBuffer = getRTGISpotLightBuffer(frameIndex),
			.linearRepeatSampler = getLinearRepeatSampler(),
			.rtgiPipeline = getRTGIPipelineHandle(),
			.rtReflectionPipeline = getRTReflectionPipelineHandle(),
			.introIndirectPipeline = getIntroIndirectPipelineHandle(),
			.rtgiInstanceCount = getRTGIInstanceCount(),
			.activePointLightCount = getActivePointLightCount(),
			.activeSpotLightCount = getActiveSpotLightCount(),
			.taaHistoryWrittenThisFrame = didTAAResolveWriteHistoryThisFrame(),
			.sharcActive = isSHaRCActive(),
			.sharcPairViewRequested = sharcPairViewRequested(),
		});
	}

	void GPUDrivenRenderer::syncRTGIDenoisePassBindings()
	{
		if (m_reconstructionModule.rtgiDenoisePass == nullptr)
		{
			return;
		}
		m_reconstructionModule.rtgiDenoisePass->setView(RTGIDenoiseView{
			.config = &m_radianceCacheModule.ddgiConfig,
			.signalReconstruction = &m_reconstructionModule.signalReconstruction,
			.renderDevice = &m_renderer,
			.traceExtent = getRTGITraceExtent(),
			.prevDepthView = m_reconstructionModule.history.surface.getPrevDepthView(),
			.prevNormalView = m_reconstructionModule.history.surface.getPrevNormalView(),
			.diffuseRawView = getRTGIView(),
			.diffuseRawImage = getRTGIDiffuseRawImage(),
			.diffuseHistoryViews = {getRTGIHistoryView(0), getRTGIHistoryView(1)},
			.diffuseHistoryImages = {getRTGIHistoryImage(0), getRTGIHistoryImage(1)},
			.diffuseResolvedView = getRTGIDiffuseResolvedView(),
			.diffuseResolvedImage = getRTGIDiffuseResolvedImage(),
			.reflectionRawView = getRTReflectionRawView(),
			.reflectionRawImage = getRTReflectionRawImage(),
			.reflectionHistoryViews = {getRTReflectionHistoryView(0), getRTReflectionHistoryView(1)},
			.reflectionHistoryImages = {getRTReflectionHistoryImage(0), getRTReflectionHistoryImage(1)},
			.reflectionResolvedView = getRTReflectionResolvedView(),
			.reflectionResolvedImage = getRTReflectionResolvedImage(),
			.lightContentKey = getLightContentKey(),
			.previous = m_reconstructionModule.history.frame.denoise,
			.recorded = &m_reconstructionModule.history.recordedDenoise,
		});
	}

	void GPUDrivenRenderer::syncSHaRCUpdatePassBindings(uint32_t frameIndex)
	{
		if (m_radianceCacheModule.sharcUpdatePass == nullptr)
		{
			return;
		}
		m_radianceCacheModule.sharcUpdatePass->setView(SHaRCUpdateView{
			.sharcRenderer = &m_radianceCacheModule.sharcRenderer,
			.asManager = &m_rtSceneModule.asManager,
			.geometryMaterialDB = &m_rtSceneModule.geometryMaterialDB,
			.telemetry = &m_hybridRTModule.hybridTelemetry,
			.config = &m_radianceCacheModule.ddgiConfig,
			.renderDevice = &m_renderer,
			.iblEnvironmentView = getIBLEnvironmentView(),
			.linearRepeatSampler = getLinearRepeatSampler(),
			.pointLightBuffer = getRTGIPointLightBuffer(frameIndex),
			.spotLightBuffer = getRTGISpotLightBuffer(frameIndex),
			.emissiveLightBuffer = getEmissiveLightBuffer(),
			.emissiveLightCount = getEmissiveLightCount(),
			.activePointLightCount = getActivePointLightCount(),
			.activeSpotLightCount = getActiveSpotLightCount(),
			.sharcActive = isSHaRCActive(),
			.furnaceEnabled = isRTGIFurnaceEnabled(),
			.furnaceNormalMode = isRTGIFurnaceNormalMode(),
		});
	}

	void GPUDrivenRenderer::syncFlaxDDGIPassBindings()
	{
		if (m_radianceCacheModule.flaxDDGIPass == nullptr)
		{
			return;
		}
		m_radianceCacheModule.flaxDDGIPass->setView(FlaxDDGIView{
			.flaxResources = &m_radianceCacheModule.flaxDDGIResources,
			.config = &m_radianceCacheModule.ddgiConfig,
			.cascadeDescs = &m_radianceCacheModule.flaxDDGICascades,
			.sdfPass = m_radianceCacheModule.globalSDFPass.get(),
			.atlasPass = &m_radianceCacheModule.surfaceAtlasPass,
			.asManager = &m_rtSceneModule.asManager,
			.radianceSources = &m_radianceCacheModule.flaxRadianceSources,
			.iblEnvironmentView = getIBLEnvironmentView(),
			.lastCameraPosition = m_radianceCacheModule.flaxLastCameraPosition,
			.cachedLightDirection = m_radianceCacheModule.cachedLightDirection,
			.cachedLightColor = m_radianceCacheModule.cachedLightColor,
			.iblEnvironmentIntensity = getIBLEnvironmentIntensityForFlax(),
			.iblEnvironmentEnabled = isIBLEnvironmentEnabledForFlax(),
		});
	}

	void GPUDrivenRenderer::refreshPassBindings(uint32_t frameIndex)
	{
		m_passBindings.cameraArgumentTable = getCameraArgumentTable(frameIndex);
		m_passBindings.drawArgumentTable = getDrawArgumentTable(frameIndex);
		m_passBindings.materialArgumentTable = getGraphicsMaterialArgumentTable();
		m_passBindings.lightingSceneArgumentTable = getLightingSceneArgumentTable(frameIndex);
		m_passBindings.lightingOpaqueInputArgumentTable = getLightingOpaqueInputArgumentTable(frameIndex);
		m_passBindings.sceneExtent = getSceneExtent();
		m_passBindings.displayExtent = getDisplayExtent();
		m_passBindings.screenColorDepthTargets = getScreenColorDepthTargets();
		m_passBindings.temporalFrameCounter = m_reconstructionModule.history.frame.temporalFrameCounter;
		syncDepthPrepassBindings(frameIndex);
		syncVisibilitySortPassBindings(frameIndex);
		syncGBufferPassBindings(frameIndex);
		syncClusteredLightCullingPassBindings(frameIndex);
		syncCSMShadowPassBindings(frameIndex);
		syncShadowAtlasPassBindings(frameIndex);
		syncForwardPassBindings(frameIndex);
		syncScreenSpacePassBindings(frameIndex);
		syncPostProcessPassBindings(frameIndex);
		syncGlobalSDFPassBindings();
		syncDDGIDebugPassBindings();
		syncSHaRCResolvePassBindings();
		syncSHaRCUpdatePassBindings(frameIndex);
		syncRTGITracePassBindings(frameIndex);
		syncRTGIDenoisePassBindings();
		syncFlaxDDGIPassBindings();
	}

	void GPUDrivenRenderer::syncLightingPassBindings()
	{
		rhi::Device* device = m_renderer.hasRHIDevice() ? &getRHIDevice() : nullptr;
		const uint32_t frameIndex = getCurrentFrameIndexHint();
		syncClusteredLightCullingPassBindings(frameIndex);
		syncPostProcessPassBindings(frameIndex);
		if (m_lightingModule.lightPass != nullptr)
		{
			m_lightingModule.lightPass->setBindings(GPUDrivenLightPass::Bindings{
				.lightPipeline = m_lightingModule.gpuDrivenLightHdrPipeline,
			});
		}
		if (m_lightingModule.skyboxPass != nullptr)
		{
			m_lightingModule.skyboxPass->setBindings(GPUDrivenSkyboxPass::Bindings{
				.skyboxPipeline = m_lightingModule.gpuDrivenSkyboxPipeline,
			});
		}
		if (m_surfaceModule.velocityPass != nullptr)
		{
			m_surfaceModule.velocityPass->setBindings(GPUDrivenVelocityPass::Bindings{
				.device = device,
				.velocityPipeline = m_surfaceModule.gpuDrivenVelocityPipeline,
			});
		}
	}

	void GPUDrivenRenderer::initLightingPipelines()
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.InitLightingPipelines");
		if (!m_renderer.hasRHIDevice() || m_lightingModule.lightPipelineArgumentLayouts[0].isNull()
			|| m_lightingModule.lightPipelineArgumentLayouts[1].isNull())
		{
			syncLightingPassBindings();
			return;
		}

#ifdef USE_SLANG
		const rhi::ShaderLibraryHandle lightingLibrary = loadEmbeddedSpirvLibrary(
			getRHIDevice(), shader_light_gpu_driven_slang, "gpu-driven-lighting");
		rhi::ShaderLibraryHandle finalColorFragmentLibrary{};
		bool useDxcFinalColorShader = false;
		bool useDxcFinalColorLayout = false;
#ifdef DEMO_HAS_DXC_FINAL_SPIRV
		const rhi::BackendType backend = getRHIDevice().getBackendInfo().type;
		useDxcFinalColorLayout = backend == rhi::BackendType::vulkan
			&& !m_postProcessModule.finalColorPipelineArgumentLayouts[0].isNull();
		useDxcFinalColorShader = useDxcFinalColorLayout || backend == rhi::BackendType::d3d12;
		if (useDxcFinalColorShader)
		{
			finalColorFragmentLibrary = loadEmbeddedSpirvLibrary(
				getRHIDevice(), shader_light_final_dxc_spv, "gpu-driven-final-color-dxc");
		}
#endif
		const auto createFullscreenPipeline = [&](const char* fragmentEntry,
		                                          rhi::TextureFormat colorFormat,
		                                          bool depthTest,
		                                          uint32_t variant) -> PipelineHandle
		{
			const bool useDxcFragment = useDxcFinalColorShader
				&& std::strcmp(fragmentEntry, "fragmentFinalColorMain") == 0;
			const auto& pipelineArgumentLayouts = useDxcFragment && useDxcFinalColorLayout
				? m_postProcessModule.finalColorPipelineArgumentLayouts
				: m_lightingModule.lightPipelineArgumentLayouts;
			const std::array<rhi::ShaderEntry, 2> stages{
				{
					rhi::ShaderEntry{
						.stage = rhi::ShaderStage::vertex,
						.library = lightingLibrary,
						.entryPoint = "vertexMain"
					},
					rhi::ShaderEntry{
						.stage = rhi::ShaderStage::fragment,
						.library = useDxcFragment ? finalColorFragmentLibrary : lightingLibrary,
						.entryPoint = fragmentEntry
					},
				}
			};
			const std::array<rhi::DynamicState, 2> dynamicStates{
				{
					rhi::DynamicState::viewport,
					rhi::DynamicState::scissor,
				}
			};
			const std::array<rhi::BlendAttachmentState, 1> blendStates{
				{
					rhi::BlendAttachmentState{.blendEnable = false, .colorWriteMask = rhi::ColorComponentFlags::all},
				}
			};
			const std::array<rhi::TextureFormat, 1> colorFormats{{colorFormat}};
			const rhi::PipelineBindingSchemaStorage bindingSchema{pipelineArgumentLayouts};
			rhi::GraphicsPipelineDesc desc{
				.shaderStages = stages,
				.vertexInput = rhi::VertexInputLayoutDesc{},
				.rasterState = rhi::RasterState{},
				.depthState = rhi::DepthState{depthTest, false, rhi::CompareOp::equal},
				.blendStates = blendStates,
				.dynamicStates = dynamicStates,
				.renderingInfo =
				{
					.colorFormats = colorFormats,
					.depthFormat = depthTest
						               ? (getSceneDepthFormat())
						               : rhi::TextureFormat::undefined,
				},
				.bindingSchema = bindingSchema.view(),
				.specializationVariant = variant,
			};
			desc.rasterState.topology = rhi::PrimitiveTopology::triangleList;
			desc.rasterState.cullMode = rhi::CullMode::none;
			desc.rasterState.frontFace = rhi::FrontFace::counterClockwise;
			desc.rasterState.sampleCount = rhi::SampleCount::count1;
			return getRHIDevice().createGraphicsPipeline(desc);
		};

		m_lightingModule.gpuDrivenLightHdrPipeline = createFullscreenPipeline("fragmentHdrMain", getSceneColorHdrFormat(), false,
		                                                       0x6101u);
		m_lightingModule.gpuDrivenSkyboxPipeline = createFullscreenPipeline("fragmentSkyboxMain", getSceneColorHdrFormat(), true,
		                                                     0x6102u);
		m_reconstructionModule.gpuDrivenTAAResolvePipeline = createFullscreenPipeline("fragmentTAAResolveMain", getSceneColorHdrFormat(),
		                                                         false, 0x6103u);
		m_postProcessModule.gpuDrivenBloomPrefilterPipeline = createFullscreenPipeline("fragmentBloomPrefilterMain",
		                                                             SceneResources::kBloomFormat, false, 0x6104u);
		m_postProcessModule.gpuDrivenBloomDownsamplePipeline = createFullscreenPipeline("fragmentBloomDownsampleMain",
		                                                              SceneResources::kBloomFormat, false, 0x6105u);
		m_postProcessModule.gpuDrivenFinalColorPipeline = createFullscreenPipeline("fragmentFinalColorMain", getOutputTextureFormat(),
		                                                         false, 0x6106u);
		m_surfaceModule.gpuDrivenVelocityPipeline = createFullscreenPipeline("fragmentVelocityMain", getVelocityFormat(), false,
		                                                       0x6107u);
		m_postProcessModule.gpuDrivenBloomUpsamplePipeline = createFullscreenPipeline("fragmentBloomUpsampleMain",
		                                                            SceneResources::kBloomFormat, false, 0x6108u);

		if (!m_lightingModule.lightCoarseCullingArgumentLayout.isNull())
		{
			const std::array<rhi::ArgumentLayoutHandle, 1> cullingArgumentLayouts{{m_lightingModule.lightCoarseCullingArgumentLayout}};
			const rhi::PipelineBindingSchemaStorage cullingBindingSchema{cullingArgumentLayouts};
			const rhi::ComputePipelineDesc clusteredDesc{
				.shaderStage =
				rhi::ShaderEntry{
					.stage = rhi::ShaderStage::compute,
					.library = loadEmbeddedSpirvLibrary(
						getRHIDevice(), clustered_light_cull_slang, "clustered-light-culling"),
					.entryPoint = "kernelClusteredLightCulling",
					},
					.bindingSchema = cullingBindingSchema.view(),
					.threadgroupSize = {64, 1, 1},
					.specializationVariant = 0x6203u,
				};
			m_lightingModule.clusteredLightCullingPipeline = getRHIDevice().createComputePipeline(clusteredDesc);
		}
#endif
		syncLightingPassBindings();
	}

	void GPUDrivenRenderer::shutdownLightingPipelines()
	{
		const auto clearPassBindings = [&]()
		{
			if (m_lightingModule.clusteredLightCullingPass != nullptr)
			{
				m_lightingModule.clusteredLightCullingPass->setBindings({});
			}
			if (m_lightingModule.lightPass != nullptr)
			{
				m_lightingModule.lightPass->setBindings({});
			}
			if (m_lightingModule.skyboxPass != nullptr)
			{
				m_lightingModule.skyboxPass->setBindings({});
			}
			if (m_surfaceModule.velocityPass != nullptr)
			{
				m_surfaceModule.velocityPass->setBindings({});
			}
			if (m_reconstructionModule.taaResolvePass != nullptr)
			{
				m_reconstructionModule.taaResolvePass->setView({});
			}
			if (m_postProcessModule.bloomPrefilterPass != nullptr)
			{
				m_postProcessModule.bloomPrefilterPass->setBindings({});
			}
			if (m_postProcessModule.bloomDownsamplePass != nullptr)
			{
				m_postProcessModule.bloomDownsamplePass->setBindings({});
			}
			if (m_postProcessModule.finalColorPass != nullptr)
			{
				m_postProcessModule.finalColorPass->setBindings({});
			}
		};
		if (!m_renderer.hasRHIDevice())
		{
			m_lightingModule.clusteredLightCullingPipeline = {};
			m_lightingModule.gpuDrivenLightHdrPipeline = {};
			m_lightingModule.gpuDrivenSkyboxPipeline = {};
			m_reconstructionModule.gpuDrivenTAAResolvePipeline = {};
			m_postProcessModule.gpuDrivenBloomPrefilterPipeline = {};
			m_postProcessModule.gpuDrivenBloomDownsamplePipeline = {};
			m_postProcessModule.gpuDrivenBloomUpsamplePipeline = {};
			m_postProcessModule.gpuDrivenFinalColorPipeline = {};
			m_surfaceModule.gpuDrivenVelocityPipeline = {};
			clearPassBindings();
			return;
		}
		const auto destroyGraphicsPipeline = [&](PipelineHandle& handle)
		{
			if (!handle.isNull())
			{
				handle = {};
			}
		};
		// Fullscreen graphics pipelines live in the device pipeline registry and are
		// destroyed by RenderDevice::destroyPipelines(); compute culling pipelines are
		// backend-owned handles destroyed here.
		getRHIDevice().destroyPipeline(m_lightingModule.clusteredLightCullingPipeline);
		m_lightingModule.clusteredLightCullingPipeline = {};
		destroyGraphicsPipeline(m_lightingModule.gpuDrivenLightHdrPipeline);
		destroyGraphicsPipeline(m_lightingModule.gpuDrivenSkyboxPipeline);
		destroyGraphicsPipeline(m_reconstructionModule.gpuDrivenTAAResolvePipeline);
		destroyGraphicsPipeline(m_postProcessModule.gpuDrivenBloomPrefilterPipeline);
		destroyGraphicsPipeline(m_postProcessModule.gpuDrivenBloomDownsamplePipeline);
		destroyGraphicsPipeline(m_postProcessModule.gpuDrivenBloomUpsamplePipeline);
		destroyGraphicsPipeline(m_postProcessModule.gpuDrivenFinalColorPipeline);
		destroyGraphicsPipeline(m_surfaceModule.gpuDrivenVelocityPipeline);
		destroyGraphicsPipeline(m_lightingModule.clusteredLightCullingPipeline);
		clearPassBindings();
	}

	void GPUDrivenRenderer::updateOwnershipDiagnostics(uint32_t frameIndex,
	                                                   bool sceneRenderingSuspended,
	                                                   uint32_t safeObjectCount)
	{
		const bool hasSceneAttachments = !m_frameTargets.surface.sceneDepthImage.isNull()
			&& !m_frameTargets.surface.sceneDepthView.isNull()
			&& !m_frameTargets.surface.outputImage.isNull()
			&& !m_frameTargets.surface.outputView.isNull()
			&& !m_frameTargets.surface.sceneColorHdrImage.isNull()
			&& !m_frameTargets.surface.sceneColorHdrView.isNull()
			&& !m_frameTargets.surface.gbufferImages[0].isNull()
			&& !m_frameTargets.surface.gbufferViews[0].isNull();
		const bool hasLightingResources = !getGPUDrivenLightHdrPipelineHandle().isNull()
			&& frameIndex < m_lightingModule.lightingInputArgumentTables.size()
			&& !m_lightingModule.lightingInputArgumentTables[frameIndex].isNull();
		const bool hasShadowResources = !getCSMShadowPipelineHandle().isNull()
			&& !getCSMShadowResources().getCascadeImage().isNull();
		const bool hasMaterialDescriptors = !getGraphicsMaterialArgumentTable().isNull();
		const bool hasCurrentVisibility = m_visibilityInputs.usePersistentCullingObjects
			&& getGPUCullingObjectCount(frameIndex) == safeObjectCount
			&& safeObjectCount > 0u;
		m_runtimeStats.visibilityDiagnostics.currentGPUCullingObjectCount = getGPUCullingObjectCount(frameIndex);
		m_runtimeStats.visibilityDiagnostics.safeObjectCount = safeObjectCount;

		m_runtimeStats.resourceOwnership.sceneAttachments =
			hasSceneAttachments ? GPUDrivenOwnershipState::bridged : GPUDrivenOwnershipState::disabled;
		m_runtimeStats.resourceOwnership.depthPyramid =
			m_runtimeStats.ownsHiZVisibilityChain
				? GPUDrivenOwnershipState::gpuOwned
				: (m_surfaceModule.hiZDepthPyramid.isValid() ? GPUDrivenOwnershipState::bridged : GPUDrivenOwnershipState::disabled);
		m_runtimeStats.resourceOwnership.visibility =
			hasCurrentVisibility
				? GPUDrivenOwnershipState::gpuOwned
				: (m_visibilityInputs.usePersistentCullingObjects
					   ? GPUDrivenOwnershipState::bridged
					   : GPUDrivenOwnershipState::disabled);
		m_runtimeStats.resourceOwnership.lightingResources =
			hasLightingResources && m_runtimeStats.clusteredLightingDiagnostics.resourcesOwned
				? GPUDrivenOwnershipState::gpuOwned
				: (hasLightingResources ? GPUDrivenOwnershipState::bridged : GPUDrivenOwnershipState::disabled);
		m_runtimeStats.resourceOwnership.shadowResources =
			hasShadowResources ? GPUDrivenOwnershipState::bridged : GPUDrivenOwnershipState::disabled;
		m_runtimeStats.resourceOwnership.materialDescriptors =
			hasMaterialDescriptors ? GPUDrivenOwnershipState::bridged : GPUDrivenOwnershipState::disabled;
		const bool transparentVisibilityAuthoritative =
			m_runtimeStats.visibilityDiagnostics.transparentCapacity == 0u
			|| m_runtimeStats.visibilityDiagnostics.transparentPatchDispatched;
		const bool gbufferVisibilityAuthoritative =
			m_runtimeStats.visibilityDiagnostics.gbufferUsesRawCullingStream
			|| m_runtimeStats.visibilityDiagnostics.gbufferOpaqueAlphaPatchDispatched;
		if (hasCurrentVisibility && gbufferVisibilityAuthoritative
			&& transparentVisibilityAuthoritative)
		{
			m_runtimeStats.visibilityOwnership = GPUDrivenVisibilityOwnership::gpuOwned;
		}
		else if (m_visibilitySortPass != nullptr && m_runtimeStats.visibilityDiagnostics.sortInputCount > 0u)
		{
			m_runtimeStats.visibilityOwnership = GPUDrivenVisibilityOwnership::gpuSortCpuFeedback;
		}
		else
		{
			m_runtimeStats.visibilityOwnership = GPUDrivenVisibilityOwnership::cpuBootstrap;
		}

		m_runtimeStats.passDiagnostics.clear();
		m_runtimeStats.passDiagnostics.reserve(m_passExecutor.getPassCount());
		const auto addPassDiagnostic = [this](const char* name, GPUDrivenOwnershipState ownership, const char* note)
		{
			m_runtimeStats.passDiagnostics.push_back(GPUDrivenPassDiagnostic{
				.name = name != nullptr ? name : "",
				.ownership = ownership,
				.note = note != nullptr ? note : "",
			});
		};

		addPassDiagnostic("GPUDrivenDepthPrepass",
		                  m_surfaceModule.depthPrepass != nullptr
			                  ? GPUDrivenOwnershipState::gpuOwned
			                  : GPUDrivenOwnershipState::disabled,
		                  hasSceneAttachments
			                  ? "MDI submission; scene attachments still bridged"
			                  : "Disabled until scene attachments are valid");
		addPassDiagnostic("GPUDrivenDepthPyramid",
		                  m_runtimeStats.resourceOwnership.depthPyramid,
		                  m_runtimeStats.ownsHiZVisibilityChain
			                  ? "GPU-driven Hi-Z is bound to GPU culling"
			                  : "Hi-Z resource exists but ownership is not complete");
		addPassDiagnostic("GPUDrivenCulling",
		                  hasCurrentVisibility ? GPUDrivenOwnershipState::gpuOwned : GPUDrivenOwnershipState::bridged,
		                  hasCurrentVisibility
			                  ? "Current GPU culling object stream is authoritative"
			                  : "Bootstrap or suspended scene path is active");
		addPassDiagnostic("GPUDrivenVisibilitySortPass",
		                  m_visibilitySortPass != nullptr
			                  ? GPUDrivenOwnershipState::gpuOwned
			                  : GPUDrivenOwnershipState::disabled,
		                  m_visibilitySortPass != nullptr
			                  ? (m_runtimeStats.visibilityDiagnostics.sortInputCount > 0u
				                  ? "GPU sort executes for transparent distance ordering"
				                  : "No transparent draws; visibility sort is a no-op")
			                  : "Visibility sort pass is not registered");
		addPassDiagnostic("GPUDrivenLightCulling",
		                  m_runtimeStats.clusteredLightingDiagnostics.resourcesOwned
			                  ? GPUDrivenOwnershipState::gpuOwned
			                  : GPUDrivenOwnershipState::disabled,
		                  m_runtimeStats.clusteredLightingDiagnostics.resourcesOwned
			                  ? "GPUDriven-owned local light buffers and culling descriptors"
			                  : "GPUDriven light resources are unavailable");
		addPassDiagnostic("GPUDrivenCSMShadow",
		                  hasShadowResources ? GPUDrivenOwnershipState::gpuOwned : GPUDrivenOwnershipState::disabled,
		                  hasShadowResources
			                  ? "GPU-driven submission; CSM atlas/resources are still shared"
			                  : "CSM resources are unavailable");
		addPassDiagnostic("GPUDrivenGBuffer",
		                  hasSceneAttachments && hasMaterialDescriptors
			                  ? GPUDrivenOwnershipState::gpuOwned
			                  : GPUDrivenOwnershipState::disabled,
		                  hasSceneAttachments && hasMaterialDescriptors
			                  ? "MDI submission; attachments/material descriptors are still bridged"
			                  : "Missing scene attachments or material descriptors");
		addPassDiagnostic("GPUDrivenLightPass",
		                  hasLightingResources ? GPUDrivenOwnershipState::gpuOwned : GPUDrivenOwnershipState::disabled,
		                  hasLightingResources
			                  ? "Deferred lighting writes FP16 HDR scene color using GPUDriven-owned lighting descriptors"
			                  : "Lighting resources are unavailable");
		addPassDiagnostic("GPUDrivenSkybox",
		                  m_lightingModule.skyboxPass != nullptr && m_runtimeStats.iblDiagnostics.enabled
			                  ? GPUDrivenOwnershipState::gpuOwned
			                  : GPUDrivenOwnershipState::disabled,
		                  m_runtimeStats.iblDiagnostics.enabled
			                  ? "Depth-tested HDRI skybox fills reverse-Z background pixels"
			                  : "Skybox is disabled with IBL");
		addPassDiagnostic("GPUDrivenForwardPass",
		                  hasSceneAttachments ? GPUDrivenOwnershipState::gpuOwned : GPUDrivenOwnershipState::disabled,
		                  hasSceneAttachments
			                  ? "Transparent visibility is GPU-patched into HDR scene color; ordering seed is still CPU-generated"
			                  : "Disabled until scene attachments are valid");
		addPassDiagnostic("GPUDrivenVelocity",
		                  m_surfaceModule.velocityPass != nullptr && m_runtimeStats.postProcessDiagnostics.velocityBufferActive
			                  ? GPUDrivenOwnershipState::gpuOwned
			                  : GPUDrivenOwnershipState::disabled,
		                  m_runtimeStats.postProcessDiagnostics.velocityBufferActive
			                  ? "Fullscreen camera velocity writes R16G16 motion vectors for temporal passes"
			                  : "Velocity buffer or pipeline is unavailable");
		addPassDiagnostic("GPUDrivenTAAResolve",
		                  m_reconstructionModule.taaResolvePass != nullptr && m_runtimeStats.postProcessDiagnostics.taaPassActive
			                  ? GPUDrivenOwnershipState::gpuOwned
			                  : GPUDrivenOwnershipState::disabled,
		                  m_runtimeStats.postProcessDiagnostics.taaPassActive
			                  ? "Mobile temporal resolve writes the current HDR history target"
			                  : "TAA is disabled or pipeline is unavailable");
		addPassDiagnostic("GPUDrivenBloomPrefilter",
		                  m_postProcessModule.bloomPrefilterPass != nullptr && m_runtimeStats.postProcessDiagnostics.bloomPassActive
			                  ? GPUDrivenOwnershipState::gpuOwned
			                  : GPUDrivenOwnershipState::disabled,
		                  m_runtimeStats.postProcessDiagnostics.bloomPassActive
			                  ? "Half-resolution mobile bloom prefilter is active"
			                  : "Bloom is disabled or pipeline is unavailable");
		addPassDiagnostic("GPUDrivenBloomDownsample",
		                  m_postProcessModule.bloomDownsamplePass != nullptr && m_runtimeStats.postProcessDiagnostics.bloomPassActive
			                  ? GPUDrivenOwnershipState::gpuOwned
			                  : GPUDrivenOwnershipState::disabled,
		                  m_runtimeStats.postProcessDiagnostics.bloomPassActive
			                  ? "Quarter-resolution mobile bloom downsample is active"
			                  : "Bloom is disabled or pipeline is unavailable");
		addPassDiagnostic("GPUDrivenFinalColor",
		                  m_postProcessModule.finalColorPass != nullptr && m_runtimeStats.postProcessDiagnostics.finalColorPassActive
			                  ? GPUDrivenOwnershipState::gpuOwned
			                  : GPUDrivenOwnershipState::disabled,
		                  m_runtimeStats.postProcessDiagnostics.finalColorPassActive
			                  ? "Final color pass owns exposure, bloom composite, tone mapping, and SDR output"
			                  : "Final color pipeline is unavailable");
		addPassDiagnostic("GPUDrivenDebug",
		                  GPUDrivenOwnershipState::disabled,
		                  "Pass is registered but debug execution is currently disabled");
		addPassDiagnostic("GPUDrivenPresent",
		                  GPUDrivenOwnershipState::gpuOwned,
		                  "GPU-driven present path owns the copy/blit step");
		addPassDiagnostic("GPUDrivenImgui",
		                  sceneRenderingSuspended ? GPUDrivenOwnershipState::bridged : GPUDrivenOwnershipState::bridged,
		                  "ImGui rendering is intentionally shared with the app UI backend");
	}

	void GPUDrivenRenderer::initVisibilitySortResources()
	{
		shutdownVisibilitySortResources();

		if (!m_renderer.hasRHIDevice())
		{
			return;
		}

		const uint32_t frameCount = getFrameSlotCount();

		// 2 storage buffers (key + value), compute. RHI ArgumentLayout + per-frame owned tables.
		const std::array<ArgumentLayoutEntry, 2> sortEntries{
			{
				{0, rhi::ShaderStage::compute, rhi::BindlessResourceType::storageBuffer, 1},
				{1, rhi::ShaderStage::compute, rhi::BindlessResourceType::storageBuffer, 1},
			}
		};
		m_visibilitySortArgumentLayout = m_sortBindings.layout(getRHIDevice(),
			ArgumentLayoutDesc{.entries = sortEntries.data(), .entryCount = static_cast<uint32_t>(sortEntries.size())});

#ifdef USE_SLANG
		const std::array<rhi::ArgumentLayoutHandle, 1> argumentLayouts{{m_visibilitySortArgumentLayout}};
		const std::array<rhi::RootBindingDesc, 1> rootBindings{{
			rhi::RootBindingDesc{
				.slot = kPrimaryRootConstantsSlot,
				.kind = rhi::RootBindingKind::constants,
				.visibility = rhi::ShaderStage::compute,
				.size = sizeof(shaderio::BitonicSortPushConstants),
				.alignment = alignof(shaderio::BitonicSortPushConstants),
			},
		}};
		const rhi::PipelineBindingSchemaStorage bindingSchema{argumentLayouts, rootBindings};
		const rhi::ComputePipelineDesc desc{
			.shaderStage =
			rhi::ShaderEntry{
				.stage = rhi::ShaderStage::compute,
				.library = loadEmbeddedSpirvLibrary(
					getRHIDevice(), shader_bitonic_sort_slang, "bitonic-sort"),
				.entryPoint = "bitonicSortMain",
				},
				.bindingSchema = bindingSchema.view(),
				.threadgroupSize = {64, 1, 1},
				.specializationVariant = 0x6401u,
			};
		m_visibilitySortPipelineHandle = getRHIDevice().createComputePipeline(desc);
#endif

		// Transparent key generation: sortKeys/sortValues (read-write) + GPUSceneObject (read).
		const std::array<ArgumentLayoutEntry, 3> keygenEntries{
			{
				{0, rhi::ShaderStage::compute, rhi::BindlessResourceType::storageBuffer, 1},
				{1, rhi::ShaderStage::compute, rhi::BindlessResourceType::storageBuffer, 1},
				{2, rhi::ShaderStage::compute, rhi::BindlessResourceType::storageBuffer, 1},
			}
		};
		m_visibilitySortKeygenArgumentLayout = m_sortBindings.layout(getRHIDevice(),
			ArgumentLayoutDesc{
				.entries = keygenEntries.data(), .entryCount = static_cast<uint32_t>(keygenEntries.size())
			});

#ifdef USE_SLANG
		{
			const std::array<rhi::ArgumentLayoutHandle, 1> keygenArgumentLayouts{
				{m_visibilitySortKeygenArgumentLayout}
			};
			const std::array<rhi::RootBindingDesc, 1> keygenRootBindings{{
				rhi::RootBindingDesc{
					.slot = kPrimaryRootConstantsSlot,
					.kind = rhi::RootBindingKind::constants,
					.visibility = rhi::ShaderStage::compute,
					.size = sizeof(VisibilitySortKeygenPushConstants),
					.alignment = alignof(VisibilitySortKeygenPushConstants),
				},
			}};
			const rhi::PipelineBindingSchemaStorage keygenBindingSchema{keygenArgumentLayouts, keygenRootBindings};
			const rhi::ComputePipelineDesc keygenDesc{
				.shaderStage =
				rhi::ShaderEntry{
					.stage = rhi::ShaderStage::compute,
					.library = loadEmbeddedSpirvLibrary(
						getRHIDevice(), shader_visibility_sort_keygen_slang, "visibility-sort-keygen"),
					.entryPoint = "visibilitySortKeygenMain",
				},
				.bindingSchema = keygenBindingSchema.view(),
				.threadgroupSize = {64, 1, 1},
				.specializationVariant = 0x6402u,
			};
			m_visibilitySortKeygenPipelineHandle = getRHIDevice().createComputePipeline(keygenDesc);
		}
#endif

		m_visibilitySortFrames.resize(frameCount);

		for (uint32_t frameIndex = 0; frameIndex < frameCount; ++frameIndex)
		{
			m_visibilitySortFrames[frameIndex].argumentTable =
				m_sortBindings.persistent(getRHIDevice(), m_visibilitySortArgumentLayout, "gpu-driven-visibility-sort");
			m_visibilitySortFrames[frameIndex].keygenArgumentTable =
				m_sortBindings.persistent(getRHIDevice(), m_visibilitySortKeygenArgumentLayout,
				                                         "gpu-driven-visibility-sort-keygen");
		}
		syncVisibilitySortPassBindings(getCurrentFrameIndexHint());
	}

	void GPUDrivenRenderer::shutdownVisibilitySortResources()
	{
		for (VisibilitySortFrameResources& frameResources : m_visibilitySortFrames)
		{
			if (!frameResources.uploadKeyBuffer.isNull())
				getRHIDevice().destroyBuffer(frameResources.uploadKeyBuffer);
			if (!frameResources.uploadValueBuffer.isNull())
				getRHIDevice().destroyBuffer(frameResources.uploadValueBuffer);
			if (!frameResources.keyBuffer.isNull()) getRHIDevice().destroyBuffer(frameResources.keyBuffer);
			if (!frameResources.valueBuffer.isNull()) getRHIDevice().destroyBuffer(frameResources.valueBuffer);
			frameResources = {};
		}
		m_visibilitySortFrames.clear();

		getRHIDevice().destroyPipeline(m_visibilitySortPipelineHandle);
		m_visibilitySortPipelineHandle = {};
		m_visibilitySortArgumentLayout = {};
		getRHIDevice().destroyPipeline(m_visibilitySortKeygenPipelineHandle);
		m_visibilitySortKeygenPipelineHandle = {};
		m_sortBindings.shutdown(getRHIDevice());
		m_visibilitySortKeygenArgumentLayout = {};
		syncVisibilitySortPassBindings(getCurrentFrameIndexHint());
	}

	void GPUDrivenRenderer::initTransparentVisibilityPatchResources()
	{
		shutdownTransparentVisibilityPatchResources();

		if (!m_renderer.hasRHIDevice())
		{
			return;
		}

		const uint32_t frameCount = getFrameSlotCount();
		const std::array<ArgumentLayoutEntry, 6> patchEntries{
			{
				{0, rhi::ShaderStage::compute, rhi::BindlessResourceType::storageBuffer, 1},
				{1, rhi::ShaderStage::compute, rhi::BindlessResourceType::storageBuffer, 1},
				{2, rhi::ShaderStage::compute, rhi::BindlessResourceType::storageBuffer, 1},
				{3, rhi::ShaderStage::compute, rhi::BindlessResourceType::storageBuffer, 1},
				{4, rhi::ShaderStage::compute, rhi::BindlessResourceType::storageBuffer, 1},
				{5, rhi::ShaderStage::compute, rhi::BindlessResourceType::storageBuffer, 1},
			}
		};
		m_transparentVisibilityPatchArgumentLayout = m_patchBindings.layout(getRHIDevice(),
			ArgumentLayoutDesc{
				.entries = patchEntries.data(), .entryCount = static_cast<uint32_t>(patchEntries.size())
			});

#ifdef USE_SLANG
		const std::array<rhi::ArgumentLayoutHandle, 1> argumentLayouts{{m_transparentVisibilityPatchArgumentLayout}};
		const std::array<rhi::RootBindingDesc, 1> rootBindings{{
			rhi::RootBindingDesc{
				.slot = kPrimaryRootConstantsSlot,
				.kind = rhi::RootBindingKind::constants,
				.visibility = rhi::ShaderStage::compute,
				.size = sizeof(shaderio::TransparentVisibilityPatchPushConstants),
				.alignment = alignof(shaderio::TransparentVisibilityPatchPushConstants),
			},
		}};
		const rhi::PipelineBindingSchemaStorage bindingSchema{argumentLayouts, rootBindings};
		const rhi::ComputePipelineDesc desc{
			.shaderStage =
			rhi::ShaderEntry{
				.stage = rhi::ShaderStage::compute,
				.library = loadEmbeddedSpirvLibrary(
					getRHIDevice(), shader_transparent_visibility_patch_slang,
					"transparent-visibility-patch"),
				.entryPoint = "transparentVisibilityPatchMain",
				},
				.bindingSchema = bindingSchema.view(),
				.threadgroupSize = {64, 1, 1},
				.specializationVariant = 0x7001u,
			};
		m_transparentVisibilityPatchPipelineHandle = getRHIDevice().createComputePipeline(desc);
#endif

		m_transparentVisibilityPatchFrames.resize(frameCount);
		for (uint32_t frameIndex = 0; frameIndex < frameCount; ++frameIndex)
		{
			m_transparentVisibilityPatchFrames[frameIndex].argumentTables[0] =
				m_patchBindings.persistent(getRHIDevice(), m_transparentVisibilityPatchArgumentLayout,
				                                         "transparent-visibility-patch-gbuffer");
			m_transparentVisibilityPatchFrames[frameIndex].argumentTables[1] =
				m_patchBindings.persistent(getRHIDevice(), m_transparentVisibilityPatchArgumentLayout,
				                                         "transparent-visibility-patch-forward");
		}
	}

	void GPUDrivenRenderer::shutdownTransparentVisibilityPatchResources()
	{
		for (TransparentVisibilityFrameResources& frameResources : m_transparentVisibilityPatchFrames)
		{
			if (!frameResources.prefixBuffers[0].isNull())
				getRHIDevice().destroyBuffer(frameResources.prefixBuffers[0]);
			if (!frameResources.prefixBuffers[1].isNull())
				getRHIDevice().destroyBuffer(frameResources.prefixBuffers[1]);
			frameResources = {};
		}
		m_transparentVisibilityPatchFrames.clear();

		getRHIDevice().destroyPipeline(m_transparentVisibilityPatchPipelineHandle);
		m_transparentVisibilityPatchPipelineHandle = {};
		m_patchBindings.shutdown(getRHIDevice());

		m_transparentVisibilityPatchArgumentLayout = {};
	}
	void GPUDrivenRenderer::updateTransparentVisibilityPatchArgumentTable(
		uint32_t frameIndex,
		rhi::BufferHandle sortKeyBuffer,
		rhi::BufferHandle sortValueBuffer,
		rhi::BufferHandle sourceIndirectBuffer,
		rhi::BufferHandle targetIndirectBuffer)
	{
		if (frameIndex >= m_transparentVisibilityPatchFrames.size())
		{
			return;
		}

		TransparentVisibilityFrameResources& frameResources = m_transparentVisibilityPatchFrames[frameIndex];
		const uint32_t descriptorSetIndex =
			targetIndirectBuffer == m_renderer.getGPUDrivenPersistentIndirectStreamBufferRHIHandle(frameIndex)
				? 1u : 0u;
		if (frameResources.argumentTables[descriptorSetIndex].isNull() || sortKeyBuffer.isNull()
			|| sortValueBuffer.isNull() || sourceIndirectBuffer.isNull() || targetIndirectBuffer.isNull()
			|| frameResources.prefixBuffers[0].isNull() || frameResources.prefixBuffers[1].isNull())
		{
			return;
		}

		if (frameResources.boundSortKeyHandles[descriptorSetIndex] == sortKeyBuffer
			&& frameResources.boundSortValueHandles[descriptorSetIndex] == sortValueBuffer
			&& frameResources.boundSourceIndirectHandles[descriptorSetIndex] == sourceIndirectBuffer
			&& frameResources.boundTargetIndirectHandles[descriptorSetIndex] == targetIndirectBuffer
			&& frameResources.boundPrefixAHandles[descriptorSetIndex] == frameResources.prefixBuffers[0]
			&& frameResources.boundPrefixBHandles[descriptorSetIndex] == frameResources.prefixBuffers[1])
		{
			return;
		}

		frameResources.sourceIndirectBufferHandles[descriptorSetIndex] = sourceIndirectBuffer;
		frameResources.targetIndirectBufferHandles[descriptorSetIndex] = targetIndirectBuffer;
		const std::array<rhi::ArgumentWrite, 6> writes{
			{
				rhi::ArgumentWrite{
					.binding = 0, .type = rhi::ArgumentType::storageBuffer, .buffer = sortKeyBuffer
				},
				rhi::ArgumentWrite{
					.binding = 1, .type = rhi::ArgumentType::storageBuffer, .buffer = sortValueBuffer
				},
				rhi::ArgumentWrite{
					.binding = 2, .type = rhi::ArgumentType::storageBuffer, .buffer = sourceIndirectBuffer
				},
				rhi::ArgumentWrite{
					.binding = 3, .type = rhi::ArgumentType::storageBuffer, .buffer = targetIndirectBuffer
				},
				rhi::ArgumentWrite{
					.binding = 4, .type = rhi::ArgumentType::storageBuffer,
					.buffer = frameResources.prefixBuffers[0]
				},
				rhi::ArgumentWrite{
					.binding = 5, .type = rhi::ArgumentType::storageBuffer,
					.buffer = frameResources.prefixBuffers[1]
				},
			}
		};
		m_renderer.updateArgumentTable(frameResources.argumentTables[descriptorSetIndex], writes.data(),
		                               static_cast<uint32_t>(writes.size()));
		frameResources.boundSortKeyHandles[descriptorSetIndex] = sortKeyBuffer;
		frameResources.boundSortValueHandles[descriptorSetIndex] = sortValueBuffer;
		frameResources.boundSourceIndirectHandles[descriptorSetIndex] = sourceIndirectBuffer;
		frameResources.boundTargetIndirectHandles[descriptorSetIndex] = targetIndirectBuffer;
		frameResources.boundPrefixAHandles[descriptorSetIndex] = frameResources.prefixBuffers[0];
		frameResources.boundPrefixBHandles[descriptorSetIndex] = frameResources.prefixBuffers[1];
	}

	uint32_t GPUDrivenRenderer::getPreviousFrameIndex(uint32_t frameIndex) const
	{
		const uint32_t frameCount = getFrameSlotCount();
		ASSERT(frameCount > 0u && frameIndex < frameCount,
		       "Previous frame lookup must use an index in the authoritative frame ring");
		if (frameCount == 0u || frameIndex >= frameCount)
		{
			return 0u;
		}
		return (frameIndex + frameCount - 1u) % frameCount;
	}

	bool GPUDrivenRenderer::prepareAndDispatchVisibilityPatch(rhi::CommandBuffer& cmdBuffer,
	                                                          uint32_t frameIndex,
	                                                          rhi::BufferHandle targetIndirectBuffer,
	                                                          uint32_t categoryValue,
	                                                          uint32_t outputOffset,
	                                                          uint32_t outputCapacity)
	{
		if (frameIndex >= m_transparentVisibilityPatchFrames.size()
			|| frameIndex >= m_visibilitySortFrames.size()
			|| m_transparentVisibilityPatchPipelineHandle.isNull()
			|| targetIndirectBuffer.isNull())
		{
			return false;
		}

		const VisibilitySortFrameResources& sortResources = m_visibilitySortFrames[frameIndex];
		if (sortResources.activeElementCount == 0 || sortResources.valueBuffer.isNull())
		{
			return false;
		}

		const rhi::BufferHandle sourceIndirectBuffer = m_renderer.getGPUCullingIndirectBufferRHIHandle(frameIndex);
		if (sourceIndirectBuffer.isNull())
		{
			return false;
		}

		updateTransparentVisibilityPatchArgumentTable(frameIndex,
		                                              sortResources.keyBuffer,
		                                              sortResources.valueBuffer,
		                                              sourceIndirectBuffer,
		                                              targetIndirectBuffer);

		TransparentVisibilityFrameResources& frameResources = m_transparentVisibilityPatchFrames[frameIndex];
		const uint32_t descriptorSetIndex =
			targetIndirectBuffer == m_renderer.getGPUDrivenPersistentIndirectStreamBufferRHIHandle(frameIndex) ? 1u : 0u;
		if (frameResources.argumentTables[descriptorSetIndex].isNull()
			|| frameResources.prefixBuffers[0].isNull()
			|| frameResources.prefixBuffers[1].isNull()
			|| frameResources.prefixCapacity < sortResources.paddedElementCount)
		{
			return false;
		}

		const PipelineHandle pipelineHandle = m_transparentVisibilityPatchPipelineHandle;
		const rhi::ArgumentTableHandle tableHandle = frameResources.argumentTables[descriptorSetIndex];
		if (pipelineHandle.isNull() || tableHandle.isNull())
		{
			return false;
		}

		const uint32_t elementCount = sortResources.paddedElementCount;
		const uint32_t groupCount = (elementCount + 63u) / 64u;

		shaderio::TransparentVisibilityPatchPushConstants pushConstants{
			.elementCount = sortResources.paddedElementCount,
			.categoryMask = kVisibilitySortCategoryMask,
			.categoryValue = categoryValue,
			.outputOffset = outputOffset,
			.mode = 0u,
			.scanOffset = 0u,
			.scanBufferIndex = 0u,
				.outputCapacity = outputCapacity,
		};

		// Each dispatch records in its own compute-pass scope so the inter-dispatch barriers
		// (which live on the CommandBuffer) can sit between them.
		const auto dispatchPatch = [&](const shaderio::TransparentVisibilityPatchPushConstants& pc)
		{
			rhi::ComputeEncoder* enc = cmdBuffer.beginComputePass();
			enc->setPipeline(pipelineHandle);
			enc->setArgumentTable(0, tableHandle);
			enc->setRootConstants(kPrimaryRootConstantsSlot, std::as_bytes(std::span{&pc, 1}));
			enc->dispatch(rhi::DispatchDesc{.groupCountX = groupCount, .groupCountY = 1u, .groupCountZ = 1u});
			cmdBuffer.endEncoding();
		};

		if (frameResources.prefixReuseBarrierPending)
		{
			recordVisibilityPatchPrefixReuseWriteAfterReadBarrier(cmdBuffer);
			frameResources.prefixReuseBarrierPending = false;
		}

		dispatchPatch(pushConstants);
		recordVisibilityPatchScanReadAfterWriteBarrier(cmdBuffer);

		uint32_t scanBufferIndex = 0u;
		for (uint32_t scanOffset = 1u; scanOffset < elementCount; scanOffset <<= 1u)
		{
			pushConstants.mode = 1u;
			pushConstants.scanOffset = scanOffset;
			pushConstants.scanBufferIndex = scanBufferIndex;
			dispatchPatch(pushConstants);
			recordVisibilityPatchScanReadAfterWriteBarrier(cmdBuffer);
			scanBufferIndex = 1u - scanBufferIndex;
		}

		pushConstants.mode = 2u;
		pushConstants.scanOffset = 0u;
		pushConstants.scanBufferIndex = scanBufferIndex;
		dispatchPatch(pushConstants);
		frameResources.prefixReuseBarrierPending = true;

		// Same-pass/local barrier: final patched indirect args are consumed by
		// drawIndexedIndirect(Count) on the same command stream.
		recordVisibilityPatchIndirectReadBarrier(cmdBuffer);
		return true;
	}

	void GPUDrivenRenderer::ensureVisibilitySortCapacity(uint32_t frameIndex, uint32_t requiredCount)
	{
		if (frameIndex >= m_visibilitySortFrames.size())
		{
			return;
		}

		VisibilitySortFrameResources& frameResources = m_visibilitySortFrames[frameIndex];
		TransparentVisibilityFrameResources* patchFrameResources = frameIndex < m_transparentVisibilityPatchFrames.
		                                                           size()
			                                                           ? &m_transparentVisibilityPatchFrames[frameIndex]
			                                                           : nullptr;
		const bool growSortBuffers = frameResources.capacity < requiredCount;
		const bool growPatchBuffers = patchFrameResources != nullptr && patchFrameResources->prefixCapacity <
			requiredCount;
		if (!growSortBuffers && !growPatchBuffers)
		{
			return;
		}

		// The sole caller runs in the authoritative frame-slot callback. These buffers
		// and their ArgumentTables belong only to frameIndex, whose timeline value has
		// already retired, so replacement does not require a queue/device idle.

		const uint64_t bufferSize = static_cast<uint64_t>(requiredCount) * sizeof(uint32_t);
		if (growSortBuffers)
		{
			rhi::Device& device = getRHIDevice();
			if (!frameResources.uploadKeyBuffer.isNull()) device.destroyBuffer(frameResources.uploadKeyBuffer);
			if (!frameResources.uploadValueBuffer.isNull()) device.destroyBuffer(frameResources.uploadValueBuffer);
			if (!frameResources.keyBuffer.isNull()) device.destroyBuffer(frameResources.keyBuffer);
			if (!frameResources.valueBuffer.isNull()) device.destroyBuffer(frameResources.valueBuffer);

			frameResources.uploadKeyBuffer = upload::createMappedUploadStagingBuffer(device, bufferSize);
			frameResources.uploadValueBuffer = upload::createMappedUploadStagingBuffer(device, bufferSize);
			frameResources.uploadKeyMapped = device.mapBuffer(frameResources.uploadKeyBuffer);
			frameResources.uploadValueMapped = device.mapBuffer(frameResources.uploadValueBuffer);
			frameResources.keyBuffer = device.createBuffer(rhi::BufferDesc{
				.size = bufferSize,
				.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::transferSrc
					| rhi::BufferUsageFlags::transferDst,
				.memoryUsage = rhi::MemoryUsage::gpuOnly,
				.debugName = "VisibilitySort.keys",
			});
			frameResources.valueBuffer = device.createBuffer(rhi::BufferDesc{
				.size = bufferSize,
				.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::transferSrc
					| rhi::BufferUsageFlags::transferDst,
				.memoryUsage = rhi::MemoryUsage::gpuOnly,
				.debugName = "VisibilitySort.values",
			});
			frameResources.capacity = requiredCount;
			updateVisibilitySortArgumentTable(frameIndex);
		}

		if (growPatchBuffers)
		{
			rhi::Device& device = getRHIDevice();
			if (!patchFrameResources->prefixBuffers[0].isNull())
				device.destroyBuffer(patchFrameResources->prefixBuffers[0]);
			if (!patchFrameResources->prefixBuffers[1].isNull())
				device.destroyBuffer(patchFrameResources->prefixBuffers[1]);
			patchFrameResources->prefixBuffers[0] = device.createBuffer(rhi::BufferDesc{
				.size = bufferSize,
				.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::transferSrc
					| rhi::BufferUsageFlags::transferDst,
				.memoryUsage = rhi::MemoryUsage::gpuOnly,
				.debugName = "TransparentVisibilityPatch.prefixA",
			});
			patchFrameResources->prefixBuffers[1] = device.createBuffer(rhi::BufferDesc{
				.size = bufferSize,
				.usage = rhi::BufferUsageFlags::storage | rhi::BufferUsageFlags::transferSrc
					| rhi::BufferUsageFlags::transferDst,
				.memoryUsage = rhi::MemoryUsage::gpuOnly,
				.debugName = "TransparentVisibilityPatch.prefixB",
			});
			patchFrameResources->prefixCapacity = requiredCount;
			patchFrameResources->boundPrefixAHandles = {};
			patchFrameResources->boundPrefixBHandles = {};
		}
	}

	void GPUDrivenRenderer::updateVisibilitySortArgumentTable(uint32_t frameIndex)
	{
		if (frameIndex >= m_visibilitySortFrames.size())
		{
			return;
		}

		VisibilitySortFrameResources& frameResources = m_visibilitySortFrames[frameIndex];
		if (frameResources.argumentTable.isNull()
			|| frameResources.keyBuffer.isNull() || frameResources.valueBuffer.isNull())
		{
			return;
		}

		// key/value buffers are owned RHI handles recreated on capacity growth; rewrite the
		// ArgumentTable so it resolves the current buffers.
		const std::array<rhi::ArgumentWrite, 2> writes{
			{
				rhi::ArgumentWrite{
					.binding = 0, .type = rhi::ArgumentType::storageBuffer, .buffer = frameResources.keyBuffer
				},
				rhi::ArgumentWrite{
					.binding = 1, .type = rhi::ArgumentType::storageBuffer, .buffer = frameResources.valueBuffer
				},
			}
		};
		m_renderer.updateArgumentTable(frameResources.argumentTable, writes.data(),
		                               static_cast<uint32_t>(writes.size()));
	}

	void GPUDrivenRenderer::updateVisibilitySortKeygenArgumentTable(uint32_t frameIndex,
	                                                                rhi::BufferHandle sceneObjectBuffer)
	{
		if (frameIndex >= m_visibilitySortFrames.size())
		{
			return;
		}

		VisibilitySortFrameResources& frameResources = m_visibilitySortFrames[frameIndex];
		if (frameResources.keygenArgumentTable.isNull() || frameResources.keyBuffer.isNull()
			|| frameResources.valueBuffer.isNull() || sceneObjectBuffer.isNull())
		{
			frameResources.boundKeygenSceneObjectBuffer = {};
			return;
		}

		if (frameResources.boundKeygenKeyBuffer == frameResources.keyBuffer
			&& frameResources.boundKeygenValueBuffer == frameResources.valueBuffer
			&& frameResources.boundKeygenSceneObjectBuffer == sceneObjectBuffer)
		{
			return;
		}

		// Called only from the authoritative frame-slot callback: this table is used solely
		// by frameIndex, whose previous submission has retired, so rewriting it is safe.
		const std::array<rhi::ArgumentWrite, 3> writes{
			{
				rhi::ArgumentWrite{
					.binding = 0, .type = rhi::ArgumentType::storageBuffer, .buffer = frameResources.keyBuffer,
					.accessIntent = rhi::ArgumentAccessIntent::readWrite
				},
				rhi::ArgumentWrite{
					.binding = 1, .type = rhi::ArgumentType::storageBuffer, .buffer = frameResources.valueBuffer,
					.accessIntent = rhi::ArgumentAccessIntent::readWrite
				},
				rhi::ArgumentWrite{
					.binding = 2, .type = rhi::ArgumentType::storageBuffer, .buffer = sceneObjectBuffer
				},
			}
		};
		m_renderer.updateArgumentTable(frameResources.keygenArgumentTable, writes.data(),
		                               static_cast<uint32_t>(writes.size()));
		frameResources.boundKeygenKeyBuffer = frameResources.keyBuffer;
		frameResources.boundKeygenValueBuffer = frameResources.valueBuffer;
		frameResources.boundKeygenSceneObjectBuffer = sceneObjectBuffer;
	}

	void GPUDrivenRenderer::prepareVisibilitySortInputs(uint32_t frameIndex)
	{
		VKDEMO_CPU_SCOPE("Renderer.GPUDriven.PrepareVisibilitySort");
		if (frameIndex >= m_visibilitySortFrames.size())
		{
			return;
		}

		VisibilitySortFrameResources& frameResources = m_visibilitySortFrames[frameIndex];
		if (m_visibilitySortInputObjects.empty()
			|| m_visibilitySortInputSceneObjects.size() != m_visibilitySortInputObjects.size())
		{
			frameResources.activeElementCount = 0;
			frameResources.paddedElementCount = 0;
			return;
		}

		const uint32_t paddedCount = nextPowerOfTwo(static_cast<uint32_t>(m_visibilitySortInputObjects.size()));
		ensureVisibilitySortCapacity(frameIndex, paddedCount);
		if (frameResources.uploadKeyMapped == nullptr || frameResources.uploadValueMapped == nullptr)
		{
			frameResources.activeElementCount = 0;
			frameResources.paddedElementCount = 0;
			return;
		}

		// This runs in the authoritative frame-slot callback after refreshSceneView, so the
		// scene object buffer is the one the culling pass reads this frame. The keygen table
		// belongs only to frameIndex, whose previous GPU use has retired.
		uint32_t sceneObjectCount = m_sceneRegistry.getObjectCount();
#if defined(MGIF_ENABLE_SCENE_TRANSACTIONS)
		if (m_sceneTransactionRendererStateLease != nullptr)
		{
			sceneObjectCount = static_cast<uint32_t>(m_sceneTransactionRendererStateLease->overlayObjects.size());
		}
#endif
		updateVisibilitySortKeygenArgumentTable(frameIndex, m_visibilityInputs.gpuCullSceneObjectBuffer);
		if (frameResources.boundKeygenSceneObjectBuffer.isNull())
		{
			frameResources.activeElementCount = 0;
			frameResources.paddedElementCount = 0;
			return;
		}

		// GPU key generation input: keys carry the GPUSceneObject index of each transparent
		// draw, values carry the draw index. shader.visibility_sort_keygen.slang replaces the
		// keys with distance keys and writes the 0xffffffff padding slots itself.
		auto* mappedKeys = static_cast<uint32_t*>(frameResources.uploadKeyMapped);
		auto* mappedValues = static_cast<uint32_t*>(frameResources.uploadValueMapped);
		const uint32_t activeCount = static_cast<uint32_t>(m_visibilitySortInputObjects.size());
		std::memcpy(mappedKeys, m_visibilitySortInputSceneObjects.data(), activeCount * sizeof(uint32_t));
		std::memcpy(mappedValues, m_visibilitySortInputObjects.data(), activeCount * sizeof(uint32_t));
		frameResources.keygenCameraPosition = m_visibilitySortCameraPosition;
		frameResources.keygenSceneObjectCount = sceneObjectCount;
		frameResources.activeElementCount = activeCount;
		frameResources.paddedElementCount = paddedCount;
	}
} // namespace demo
