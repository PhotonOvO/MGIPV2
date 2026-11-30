#pragma once

// Per-frame surface guides for reconstruction (feature 002-rtxpt-hybrid-pipeline, T011).
//
// Contract: specs/002-rtxpt-hybrid-pipeline/contracts/intro-hit-lighting.md
// Entity: data-model.md DenoiserGuideBuffers
//
// Mirrors PrepareGuideBuffers.hlsl: one shared set of guides consumed by every reconstruction target,
// so the depth space, motion convention and reflectance factors cannot differ between signals. The
// previous pipeline compared depth in two different spaces per signal, which forced a 30-45%
// tolerance and let mismatched history through.

#include "../../../rhi/RHIHandles.h"
#include "../../../rhi/RHITypes.h"

#include <cstdint>

namespace demo
{
	struct IntroGuideBuffers
	{
		rhi::TextureHandle viewspaceZ{};
		rhi::TextureHandle motionVectors{};
		rhi::TextureHandle normalRoughness{};
		rhi::TextureHandle geoNormal{};
		rhi::TextureHandle diffuseAlbedo{};
		rhi::TextureHandle specularAlbedo{};
		rhi::Extent2D extent{};

		[[nodiscard]] bool complete() const
		{
			return !viewspaceZ.isNull() && !motionVectors.isNull() && !normalRoughness.isNull()
				&& !geoNormal.isNull() && !diffuseAlbedo.isNull() && !specularAlbedo.isNull()
				&& extent.width != 0u && extent.height != 0u;
		}

		[[nodiscard]] uint32_t count() const
		{
			uint32_t n = 0u;
			for (const rhi::TextureHandle h : {viewspaceZ, motionVectors, normalRoughness, geoNormal,
			                                  diffuseAlbedo, specularAlbedo})
			{
				n += h.isNull() ? 0u : 1u;
			}
			return n;
		}
	};
} // namespace demo
