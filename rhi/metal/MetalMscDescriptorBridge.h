#pragma once

#include <cstdint>

namespace demo::rhi::metal {

class MetalCommandBuffer;
struct MetalEncoderBindingState;
struct MetalPipelineRecord;

// Fixed Metal buffer binding index where MSC-compiled inline-RayQuery kernels
// read their top-level Global Root Signature (kIRArgumentBufferBindPoint).
inline constexpr uint32_t kMscGlobalRootSignatureBufferIndex = 2u;

// Materializes an MSC Global Root Signature (SRV/UAV/Sampler descriptor tables,
// acceleration structure GPU headers, and root CBV b0) from standard RHI
// ArgumentTables (slot 0 = SRV t*, slot 1 = UAV u*, slot 2 = Sampler s*) and
// root constants (slot 0 = CBV b0) using per-frame allocator scratch memory.
// Returns the GPU address of the 4-slot GRS buffer to bind at index 2.
[[nodiscard]] uint64_t materializeMscGlobalRootSignature(
  MetalCommandBuffer& commandBuffer,
  const MetalEncoderBindingState& state,
  const MetalPipelineRecord& pipeline);

}  // namespace demo::rhi::metal
