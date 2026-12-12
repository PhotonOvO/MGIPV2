#pragma once

#include "../../common/Handles.h"
#include <glm/glm.hpp>
#include <cstdint>

namespace demo
{
	// Borrowed geometry and resolved material data for one MeshHandle generation.
	// The owning pool or transaction controls buffer lifetime. Resolve again
	// after shared arena growth or scene publication, even for a live handle.
	struct MeshRecord
	{
		rhi::BufferHandle vertexBuffer{};
		rhi::BufferHandle indexBuffer{};
		uint32_t vertexCount = 0;
		uint32_t indexCount = 0;
		uint32_t firstIndex = 0;
		int32_t vertexOffset = 0;
		uint32_t vertexStride = 48; // Position(12) + Normal(12) + TexCoord(8) + Tangent(16)
		uint64_t vertexBufferOffset = 0;
		uint64_t indexBufferOffset = 0;
		glm::mat4 transform = glm::mat4(1.0f);
		int32_t materialIndex = -1; // -1 = default material
		// Pre-computed alpha mode from material - avoids per-frame per-pass lookup
		// 0=OPAQUE, 1=MASK, 2=BLEND (matches shaderio::LAlphaOpaque/Mask/Blend)
		int32_t alphaMode = 0;
		float alphaCutoff = 0.5f;

		// Pre-computed material texture indices (bindless)
		int32_t baseColorTextureIndex = -1;
		int32_t normalTextureIndex = -1;
		int32_t metallicRoughnessTextureIndex = -1;
		int32_t occlusionTextureIndex = -1;
		int32_t emissiveTextureIndex = -1;

		// Pre-computed material factors
		glm::vec4 baseColorFactor = glm::vec4(1.0f);
		float metallicFactor = 1.0f;
		float roughnessFactor = 1.0f;
		float normalScale = 1.0f;
		float occlusionStrength = 1.0f;
		glm::vec4 emissiveFactor = glm::vec4(0.0f);
		int32_t materialWorkflow = 0;

		glm::vec3 localBoundsMin = glm::vec3(0.0f);
		glm::vec3 localBoundsMax = glm::vec3(0.0f);
		glm::vec3 worldBoundsMin = glm::vec3(0.0f);
		glm::vec3 worldBoundsMax = glm::vec3(0.0f);
		glm::vec3 worldBoundsCenter = glm::vec3(0.0f);
		float worldBoundsRadius = 0.0f;
	};
} // namespace demo
