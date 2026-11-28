#pragma once

#include "RHIHandles.h"
#include "RHITypes.h"

#include <cstdint>
#include <span>

namespace demo::rhi {

// Unifies descriptor set, descriptor heap range, and Metal argument-table
// concepts. Writes only accept RHI handles, never native descriptors.
enum class ArgumentType : uint8_t
{
  uniformBuffer = 0,
  storageBuffer,
  sampledTexture,
  storageTexture,
  sampler,
  combinedImageSampler,
  accelerationStructure,
};

enum class ArgumentTableLifetime : uint8_t
{
  persistent = 0,
  frameLocal,
};

struct ArgumentTableCreateDesc
{
  ArgumentLayoutHandle  layout{};
  ArgumentTableLifetime lifetime{ArgumentTableLifetime::persistent};
  const char*           debugName{nullptr};
};

enum class ArgumentAccessIntent : uint8_t
{
  sampledRead = 0,
  readWrite,
};

struct ArgumentBinding
{
  uint32_t     binding{0};
  ArgumentType type{ArgumentType::uniformBuffer};
  ShaderStage  visibility{ShaderStage::none};
  uint32_t     arrayCount{1};
  bool         bindless{false};
  bool         dynamicOffset{false};
};

struct ArgumentLayoutDesc
{
  std::span<const ArgumentBinding> bindings{};

  const char*            debugName{nullptr};
};

struct ArgumentWrite
{
  uint32_t                    binding{0};
  uint32_t                    arrayElement{0};
  ArgumentType                type{ArgumentType::uniformBuffer};
  BufferHandle                buffer{};
  TextureViewHandle           textureView{};
  SamplerHandle               sampler{};
  AccelerationStructureHandle accelerationStructure{};
  uint64_t                    offset{0};
  uint64_t                    size{0};  // 0 = entire buffer
  ArgumentAccessIntent        accessIntent{ArgumentAccessIntent::sampledRead};
};

enum class ArgumentTableUseState : uint8_t
{
  idle = 0,
  executableUnsubmitted,
  pendingGpuWork,
};

[[nodiscard]] constexpr bool canUpdateArgumentTable(
  ArgumentTableUseState useState, bool completionSynchronized,
  bool concurrentWrite = false) noexcept
{
  if(concurrentWrite)
    return false;
  return useState != ArgumentTableUseState::pendingGpuWork || completionSynchronized;
}

// Updates are live for later encoding and executable, unsubmitted command
// buffers. Pending GPU use requires completion synchronization.
using ArgumentWriteBatch = std::span<const ArgumentWrite>;

}  // namespace demo::rhi
