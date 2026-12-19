#pragma once

#include "../rhi/RHIBackend.h"
#include "../rhi/RHICapabilities.h"

#include <cmath>
#include <optional>
#include <variant>

namespace demo
{
	enum class RendererType : uint8_t { legacyGpuDriven, frontier, mobile, hmobile, automatic };

	[[nodiscard]] constexpr RendererType rendererFor(rhi::BackendType backend) noexcept
	{
		switch (backend)
		{
		case rhi::BackendType::d3d12: return RendererType::frontier;
		case rhi::BackendType::vulkan: return RendererType::mobile;
		case rhi::BackendType::metal: return RendererType::hmobile;
		}
		return RendererType::automatic;
	}

	[[nodiscard]] constexpr rhi::BackendType backendFor(RendererType type, rhi::BackendType fallback) noexcept
	{
		switch (type)
		{
		case RendererType::frontier: return rhi::BackendType::d3d12;
		case RendererType::mobile: return rhi::BackendType::vulkan;
		case RendererType::hmobile: return rhi::BackendType::metal;
		default: return fallback;
		}
	}

	[[nodiscard]] constexpr const char* rendererName(RendererType type) noexcept
	{
		switch (type)
		{
		case RendererType::frontier: return "Frontier";
		case RendererType::mobile: return "Mobile";
		case RendererType::hmobile: return "HMobile";
		case RendererType::legacyGpuDriven: return "LegacyGpuDriven";
		default: return "Unknown";
		}
	}

	struct CommonRendererSettings
	{
		std::optional<float> renderScale;
		std::optional<bool> taa;
		std::optional<bool> bloom;
	};

	struct FrontierSettings
	{
		std::optional<bool> clusteredLighting;
		std::optional<bool> shadowAtlas;
	};
	struct MobileSettings
	{
		std::optional<bool> occlusionCulling;
		std::optional<bool> ambientOcclusion;
		std::optional<bool> screenSpaceReflections;
	};
	struct HMobileSettings
	{
		std::optional<bool> rtgi;
		std::optional<bool> reflections;
		std::optional<bool> rayTracedAO;
		std::optional<bool> directLighting;
	};

	// Common and raster overrides replace the preceding snapshot. Hybrid feature edits
	// persist in the scene GI configuration until explicitly changed.
	struct RendererSettings
	{
		CommonRendererSettings common;
		std::variant<std::monostate, FrontierSettings, MobileSettings, HMobileSettings> pipeline;
	};

	struct RendererSupport
	{
		RendererType type{RendererType::automatic};
		rhi::BackendType backend{};
		bool initialized{};
		bool apiRayQuery{};
		bool rtgi{};
		bool reflections{};
		bool rayTracedAO{};
		bool directLighting{};
		bool reference{};
		bool unifiedIndirect{};
		bool temporalUpscaling{};
		const char* diagnostic{""};
	};

	[[nodiscard]] constexpr const char* validateRenderer(RendererType type, rhi::BackendType backend,
	                                                   const rhi::CapabilityReport& caps) noexcept
	{
		if (rendererFor(backend) == RendererType::automatic ||
		    (type != RendererType::legacyGpuDriven && type != rendererFor(backend)))
			return "Renderer and backend do not match";
		if (!caps.coreGraphics || !caps.coreCompute || !caps.coreBindless)
			return "Graphics, compute and bindless resources are required";
		if (!caps.indirect.supports(1, true))
			return "Counted indexed indirect draws are required";
		const auto expected = backend == rhi::BackendType::d3d12 ?
			rhi::IndexedIndirectLayout::drawIndexThenIndexed : rhi::IndexedIndirectLayout::indexed;
		if (caps.indirect.layout != expected)
			return "Indirect command layout does not match the shader ABI";
		return nullptr;
	}

	[[nodiscard]] inline const char* validateSettings(const RendererSettings& settings,
	                                                const RendererSupport& support) noexcept
	{
		if (!support.initialized) return "Renderer is not initialized";
		const auto scale = settings.common.renderScale;
		if (scale && (!std::isfinite(*scale) || *scale < 0.1f || *scale > 1.f))
			return "Render scale must be finite and in [0.1, 1]";
		if (std::holds_alternative<std::monostate>(settings.pipeline)) return nullptr;
		if (support.type == RendererType::frontier && std::holds_alternative<FrontierSettings>(settings.pipeline))
			return nullptr;
		if (support.type == RendererType::mobile && std::holds_alternative<MobileSettings>(settings.pipeline))
			return nullptr;
		if (const auto* rt = std::get_if<HMobileSettings>(&settings.pipeline);
		    support.type == RendererType::hmobile && rt)
		{
			if (rt->reflections.value_or(false) && rt->rtgi == false)
				return "Reflections require the RTGI path";
			if (rt->rtgi.value_or(false) && !support.rtgi) return "RTGI pipeline unavailable";
			if (rt->reflections.value_or(false) && !support.reflections) return "Reflection pipeline unavailable";
			if (rt->rayTracedAO.value_or(false) && !support.rayTracedAO) return "RTAO pipeline unavailable";
			if (rt->directLighting.value_or(false) && !support.directLighting) return "Direct lighting pipeline unavailable";
			return nullptr;
		}
		return "Settings belong to another renderer";
	}
}
