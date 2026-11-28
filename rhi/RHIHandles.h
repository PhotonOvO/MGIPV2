#pragma once

#include <cstddef>
#include <cstdint>

namespace demo::rhi {

[[nodiscard]] constexpr uint32_t nextHandleGeneration(uint32_t generation) noexcept
{
  const uint32_t next = generation + 1u;
  return next == 0u ? 1u : next;
}

template <typename Tag>
struct Handle
{
  uint32_t index{0};
  uint32_t generation{0};

  [[nodiscard]] constexpr bool isValid() const noexcept { return index != 0 && generation != 0; }
  [[nodiscard]] constexpr bool isNull() const noexcept { return index == 0 && generation == 0; }
  constexpr explicit operator bool() const noexcept { return isValid(); }

  constexpr bool operator==(const Handle&) const = default;
};

// Hash for handle-keyed containers. The pair is packed into a single 64-bit
// value; the tag makes the type distinct so a buffer handle never aliases a
// texture handle in a shared set.
struct HandleHash
{
  template <typename Tag>
  [[nodiscard]] size_t operator()(const Handle<Tag>& handle) const noexcept
  {
    const uint64_t packed =
      (static_cast<uint64_t>(handle.index) << 32) |
      static_cast<uint64_t>(handle.generation);
    return static_cast<size_t>(packed ^ (packed >> 29));
  }
};

struct BufferTag;
struct TextureTag;
struct PipelineTag;
struct SamplerTag;
struct TextureViewTag;
struct BufferViewTag;
struct ResourceViewTag;
struct BindLayoutTag;
struct SwapchainTag;
struct TimelineTag;
struct FenceTag;
struct ArgumentLayoutTag;
struct ArgumentTableTag;
struct QueryPoolTag;
struct ResidencySetTag;
struct ShaderLibraryTag;
struct QueueSyncTag;
struct AccelerationStructureTag;

using BufferHandle       = Handle<BufferTag>;
using TextureHandle      = Handle<TextureTag>;
using PipelineHandle     = Handle<PipelineTag>;
using SamplerHandle      = Handle<SamplerTag>;

struct TextureViewHandle : Handle<TextureViewTag>
{
};

using BufferViewHandle   = Handle<BufferViewTag>;
using ResourceViewHandle = Handle<ResourceViewTag>;
using BindLayoutHandle   = Handle<BindLayoutTag>;
using SwapchainHandle    = Handle<SwapchainTag>;
using TimelineHandle     = Handle<TimelineTag>;
using FenceHandle        = Handle<FenceTag>;
using ArgumentLayoutHandle = Handle<ArgumentLayoutTag>;
using ArgumentTableHandle  = Handle<ArgumentTableTag>;
using QueryPoolHandle      = Handle<QueryPoolTag>;
using ResidencySetHandle          = Handle<ResidencySetTag>;
using ShaderLibraryHandle         = Handle<ShaderLibraryTag>;
using QueueSyncHandle             = Handle<QueueSyncTag>;
using AccelerationStructureHandle = Handle<AccelerationStructureTag>;

}  // namespace demo::rhi
