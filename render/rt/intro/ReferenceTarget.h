#pragma once

// GPU accumulation target for `Mode = Reference` (feature 002, T015 runtime half).
//
// Entity: data-model.md ReferenceAccumulatorState (accumTexture)
//
// Format constraint found while wiring this: the public RHI exposes rgba16Sfloat but no 32-bit float
// target, so the accumulator uses rgba16Sfloat. A running *mean* survives half precision (10-bit
// mantissa, ~1e-3 relative, versus the ~1% accuracy a converged reference is compared at), but a
// running *sum* would not - which is why the accumulator blends a mean instead of accumulating
// radiance. Adding rgba32Sfloat to every backend is the alternative and is deliberately not done here.
//
// The target is created lazily at the render extent and recreated (with a clear) when the extent
// changes, so a resize can never leave uninitialised private memory behind - the failure mode that
// poisoned history in the previous pipeline, where private rgba16Sfloat content is 0xFFFF (= NaN).

#include "../../../rhi/RHIHandles.h"
#include "../../../rhi/RHITypes.h"
#include "ReferencePathTracer.h"

#include <cstdint>

namespace demo
{
	namespace rhi { class Device; }

	class RTSignalClearSink;

	class ReferenceTarget final
	{
	public:
		// Creates the target and clears it when it does not match `extent` yet.
		// `sink` performs the clear through the renderer's upload path; a target handed out without a
		// clear is the defect this API is shaped to prevent, so the sink is not optional.
		[[nodiscard]] bool ensure(rhi::Device& device, RTSignalClearSink& sink, rhi::Extent2D extent);

		void release(rhi::Device& device);

		[[nodiscard]] rhi::TextureHandle image() const { return m_image; }
		[[nodiscard]] rhi::TextureViewHandle view() const { return m_view; }
		[[nodiscard]] rhi::Extent2D extent() const { return m_extent; }
		[[nodiscard]] bool valid() const { return !m_image.isNull() && m_extent.width != 0u; }

	private:
		rhi::TextureHandle m_image{};
		rhi::TextureViewHandle m_view{};
		rhi::Extent2D m_extent{};
	};
} // namespace demo
