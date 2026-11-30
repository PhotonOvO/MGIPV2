#pragma once

// Scene light packing for the IntroSample-style pipeline (feature 002-rtxpt-hybrid-pipeline, T008).
//
// Contract: specs/002-rtxpt-hybrid-pipeline/contracts/intro-hit-lighting.md
// Entity: data-model.md UnifiedLightBuffers
//
// Mirrors Rtxpt/IntroSample/IntroPrepareLights: every consumer (direct lighting, secondary-hit
// lighting, SHaRC training, reference tracing) reads one grouped light list, so all of them sample
// the same lights with the same indices. The previous pipeline let each pass walk its own arrays,
// which is how "the reference lights this pixel but we do not" became possible.
//
// This header owns the CPU-side packing only - a pure data transformation that can be unit tested
// without a GPU. Uploading to the double-buffered SoA buffers is the renderer's job.

#include "IntroStepPresets.h"

#include <cstdint>
#include <span>
#include <vector>

namespace demo
{
	// Must match IntroLightBase in shaders/intro/intro_light_buffers.slang.
	struct IntroLightBase
	{
		float position[3]{};
		float intensity{0.0f};
		float direction[3]{};       // travel direction, light -> scene
		float angularRadiusRad{0.0f}; // directional lights only; 0 = delta
		float color[3]{};
		uint32_t type{0u};          // IntroLightType
	};

	enum class IntroLightType : uint32_t
	{
		Directional = 0,
		Point = 1,
		Spot = 2,
	};

	struct IntroLightGroupRange
	{
		uint32_t offset{0u};
		uint32_t count{0u};
	};

	struct IntroLightBuffers
	{
		std::vector<IntroLightBase> base{};
		IntroLightGroupRange directional{};
		IntroLightGroupRange localAnalytic{};
		// Emissive triangles are baked on the GPU; the CPU only reserves their range so every
		// consumer can address them uniformly.
		IntroLightGroupRange emissiveTriangles{};
		// Incremented whenever the number or ordering of lights changes. ReSTIR DI compares it and
		// drops its temporal reservoirs, because a reused light index would otherwise point at a
		// different light.
		uint64_t layoutRevision{0u};
	};

	// Definition of one analytic light as the scene publishes it.
	struct IntroLightDesc
	{
		IntroLightType type{IntroLightType::Point};
		float position[3]{};
		float direction[3]{};
		float color[3]{};
		float intensity{0.0f};
		float angularRadiusRad{0.0f};
	};

	// Packs lights into the grouped order (directional, then local analytic, then emissive range).
	// `cachedRevision` is the revision the caller last published; the returned buffers carry either
	// that revision (identical layout) or an incremented one.
	[[nodiscard]] IntroLightBuffers introPackLights(std::span<const IntroLightDesc> lights,
	                                               uint32_t emissiveTriangleCount,
	                                               uint64_t cachedRevision);

	// True when two packs would produce the same layout (same counts, same order of types), which is
	// what decides whether ReSTIR DI may keep its history.
	[[nodiscard]] bool introLightLayoutMatches(const IntroLightBuffers& a, const IntroLightBuffers& b);
} // namespace demo
