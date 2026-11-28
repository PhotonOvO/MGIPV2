#pragma once

#include "RHIHandles.h"
#include "RHITypes.h"

#include <cstddef>
#include <cstdint>
#include <span>

namespace demo::rhi {

enum class AccelerationStructureType : uint8_t
{
  bottomLevel = 0, // BLAS / Primitive AS
  topLevel,        // TLAS / Instance AS
};

enum class AccelerationStructureBuildFlags : uint32_t
{
  none            = 0,
  preferFastTrace = 1u << 0u,
  preferFastBuild = 1u << 1u,
  allowUpdate     = 1u << 2u,
  allowCompaction = 1u << 3u,
};

constexpr AccelerationStructureBuildFlags operator|(
  AccelerationStructureBuildFlags a, AccelerationStructureBuildFlags b) noexcept
{
  return static_cast<AccelerationStructureBuildFlags>(
    static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}

constexpr AccelerationStructureBuildFlags operator&(
  AccelerationStructureBuildFlags a, AccelerationStructureBuildFlags b) noexcept
{
  return static_cast<AccelerationStructureBuildFlags>(
    static_cast<uint32_t>(a) & static_cast<uint32_t>(b));
}

constexpr bool any(AccelerationStructureBuildFlags f) noexcept
{
  return static_cast<uint32_t>(f) != 0u;
}

enum class RTGeometryFlags : uint32_t
{
  none                        = 0,
  opaque                      = 1u << 0u,
  noDuplicateAnyHitInvocation = 1u << 1u,
};

constexpr RTGeometryFlags operator|(RTGeometryFlags a, RTGeometryFlags b) noexcept
{
  return static_cast<RTGeometryFlags>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}

constexpr RTGeometryFlags operator&(RTGeometryFlags a, RTGeometryFlags b) noexcept
{
  return static_cast<RTGeometryFlags>(static_cast<uint32_t>(a) & static_cast<uint32_t>(b));
}

constexpr bool any(RTGeometryFlags f) noexcept
{
  return static_cast<uint32_t>(f) != 0u;
}

enum class RTInstanceFlags : uint8_t
{
  none                          = 0,
  triangleCullDisable           = 1u << 0u,
  triangleFrontCounterClockwise = 1u << 1u,
  forceOpaque                   = 1u << 2u,
  forceNonOpaque                = 1u << 3u,
};

constexpr RTInstanceFlags operator|(RTInstanceFlags a, RTInstanceFlags b) noexcept
{
  return static_cast<RTInstanceFlags>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}

constexpr RTInstanceFlags operator&(RTInstanceFlags a, RTInstanceFlags b) noexcept
{
  return static_cast<RTInstanceFlags>(static_cast<uint8_t>(a) & static_cast<uint8_t>(b));
}

constexpr bool any(RTInstanceFlags f) noexcept
{
  return static_cast<uint8_t>(f) != 0u;
}

struct RTTriangleGeometryDesc
{
  BufferHandle    vertexBuffer{};
  uint64_t        vertexOffset{0};
  uint32_t        vertexCount{0};
  uint32_t        vertexStride{48};
  BufferHandle    indexBuffer{};
  uint64_t        indexOffset{0};
  uint32_t        indexCount{0};
  IndexFormat     indexFormat{IndexFormat::uint32};
  RTGeometryFlags flags{RTGeometryFlags::opaque};
};

// Backend-neutral TLAS instance description packed into native GPU instance
// descriptors by Device::writeRTInstances().
struct RTInstanceDesc
{
  // Column-major 4x4 world transform (matching glm::mat4 memory layout).
  float                       transform[16]{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
  uint32_t                    instanceCustomIndex{0}; // 24-bit custom ID
  uint8_t                     mask{0xFF};             // 8-bit ray visibility mask
  RTInstanceFlags             flags{RTInstanceFlags::none};
  AccelerationStructureHandle blas{};
};

struct AccelerationStructureBuildDesc
{
  AccelerationStructureType             type{AccelerationStructureType::bottomLevel};
  AccelerationStructureBuildFlags       buildFlags{AccelerationStructureBuildFlags::preferFastTrace};
  std::span<const RTTriangleGeometryDesc> geometries{};       // valid when type == bottomLevel
  BufferHandle                          instanceBuffer{};     // valid when type == topLevel
  uint64_t                              instanceBufferOffset{0};
  uint32_t                              instanceCount{0};     // valid when type == topLevel
};

struct AccelerationStructureSizes
{
  uint64_t accelerationStructureSize{0};
  uint64_t buildScratchSize{0};
  uint64_t updateScratchSize{0};
};

struct AccelerationStructureDesc
{
  AccelerationStructureType type{AccelerationStructureType::bottomLevel};
  uint64_t                  sizeBytes{0};
  const char*               debugName{nullptr};
};

}  // namespace demo::rhi
