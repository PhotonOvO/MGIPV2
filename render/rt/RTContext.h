#pragma once

// Per-frame immutable view of everything a ray-traced feature may read
// (feature 001-hybrid-rt-gi, task T010). Entities: data-model.md RTContext.

#include "HybridRTSettings.h"

#include "../../rhi/RHIHandles.h"

#include <cstdint>
#include <span>

namespace demo
{
	class TemporalSurfaceHistory;

	struct RTCameraParams
	{
		float position[3]{};
		float forward[3]{};
		float currentViewProjection[16]{};
		float currentInverseViewProjection[16]{};
		float previousViewProjection[16];
		float nearPlane{0.1f};
		float farPlane{100.0f};
		float verticalFovRadians{0.7853982f};
	};

	struct RTContext
	{
		uint64_t frameIndex{0u};

		RTCameraParams camera{};

		rhi::AccelerationStructureHandle accelerationStructure{};
		rhi::BufferHandle instanceBuffer{};
		rhi::BufferHandle geometryArena{};
		rhi::BufferHandle indexArena{};
		rhi::BufferHandle materialTable{};

		std::span<const rhi::TextureViewHandle> bindlessTextures{};

		TemporalSurfaceHistory* surfaceHistory{nullptr};

		HybridRTSettings settings{};
	};
} // namespace demo
