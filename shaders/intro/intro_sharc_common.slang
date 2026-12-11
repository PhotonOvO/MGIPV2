// intro_sharc_common.slang - SHaRC world-space logarithmic voxel hash cache (T025).
//
// Contract: specs/002-rtxpt-hybrid-pipeline/contracts/intro-sharc-indirect.md (FR-008)
// Uses 32-bit verification hash keys + 18-bit bucket addressing (50-bit effective identity) and
// 32-bit fixed-point InterlockedAdd / InterlockedCompareExchange so it runs identically on
// Metal 4 (DXIL cs_6_5 + MSC), Vulkan 1.3+, and D3D12 without requiring 64-bit atomics.
#ifndef INTRO_SHARC_COMMON_SLANG
#define INTRO_SHARC_COMMON_SLANG

#include "../shader_io.h"
#include "../sharc_pair_layout.h"
#include "intro_common.slang"

static const uint kSharcCapacity         = SHARC_PAIR_CAPACITY; // 2^18 entries
static const uint kSharcCapacityMask     = kSharcCapacity - 1u;
static const uint kSharcProbeLength      = 4u;      // 4-slot linear probing
// 1024 works for bright voxels (>0.01) but quantizes dim interior voxels (<0.005) heavily;
// 8192 (13-bit fractional) resolves down to ~1.2e-4 while allowing ~8000 deposits/voxel/frame
// at radiance 64 without uint32 overflow (64 * 8192 = 524,288; 2^32 / 524,288 = 8192).
static const float kSharcFixedPointScale = 8192.0f;

// Resolved entry: exactly 16 bytes so the Metal/Slang struct stride matches the buffer size
// (capacity * 16 B) and the float4 view used by the tracing kernels. A `float3 radiance; uint
// sampleAndAge;` struct is 32 bytes in MSL because float3 is 16-byte aligned, which overran the
// buffer by 2x and wedged the GPU on the first resolved hit.
struct SharcResolvedEntry
{
    float4 radianceAndSamples; // xyz = resolved linear radiance (or irradiance / PI), w = packed
                               // low 16 bits accumulated samples, high 16 bits stale age (frames)
};

uint sharcEntrySampleCount(SharcResolvedEntry entry)
{
    return asuint(entry.radianceAndSamples.w) & 0xFFFFu;
}

float3 sharcEntryRadiance(SharcResolvedEntry entry)
{
    return entry.radianceAndSamples.xyz;
}

SharcResolvedEntry sharcMakeResolvedEntry(float3 radiance, uint sampleAndAge)
{
    SharcResolvedEntry entry;
    entry.radianceAndSamples = float4(radiance, asfloat(sampleAndAge));
    return entry;
}

// 128-byte aligned constant block shared by update & resolve (CBV b0 / root constants).
struct SharcParams
{
    float4x4 inverseViewProjection; // 64 B (reconstruct primary worldPos in update pass)
    float4 cameraPosAndScale;       // xyz = camera world pos, w = sceneScale
    float4 sunDirAndIntensity;      // xyz = to-light, w = sunIntensity
    float4 sunColorAndTexCount;     // rgb = sunColor, w = bindlessTexCount
    float4 extentAndParams;         // xy = full extent, z = downscaleFactor (4), w = frameIndex
    float4 cacheParams;             // x = maxBounces (6), y = accumFrames (12), z = staleFrames (64), w = envIntensity
    float4 localLightCounts;        // x = point light count, y = spot light count, z = emissive count
};

// Geometry and BRDF use the sampled light point. Visibility uses the open segment between
// the two offset surfaces; direction and length must both be recomputed after the offsets.
void sharcEmitterSegment(float3 hit, float3 normal, float3 lightPoint, float3 facingLightNormal,
                         out float3 origin, out float3 direction, out float distance)
{
    origin = introOffsetRay(hit, normal);
    const float3 segment = introOffsetRay(lightPoint, facingLightNormal) - origin;
    distance = length(segment);
    direction = segment / max(distance, 1e-8f);
}

uint sharcComputeVoxelLevel(float3 worldPos, float3 cameraPos, float sceneScale)
{
    const float dist = length(worldPos - cameraPos);
    const float scaled = max(dist * max(sceneScale, 0.05f), 1.0f);
    return clamp(uint(floor(log2(scaled))), 0u, 15u);
}

float sharcVoxelSize(uint level, float sceneScale)
{
    const float baseSize = 0.25f / max(sceneScale, 0.05f);
    return baseSize * float(1u << min(level, 15u));
}

uint sharcQuantizeNormalOctant(float3 n)
{
    const float3 a = abs(n);
    uint axis = 0u;
    if (a.y >= a.x && a.y >= a.z) axis = 1u;
    else if (a.z >= a.x && a.z >= a.y) axis = 2u;
    const uint signBit = (axis == 0u ? (n.x >= 0.0f ? 1u : 0u)
                         : (axis == 1u ? (n.y >= 0.0f ? 1u : 0u)
                                       : (n.z >= 0.0f ? 1u : 0u)));
    return (axis << 1u) | signBit; // 0..5
}

// Produces a bucket index in [0, capacityMask] and a guaranteed non-zero 32-bit verification tag.
void sharcHashSpatial(float3 worldPos, float3 normal, float3 cameraPos, float sceneScale,
                      out uint outBucket, out uint outTag)
{
    const uint level = sharcComputeVoxelLevel(worldPos, cameraPos, sceneScale);
    const float voxel = sharcVoxelSize(level, sceneScale);
    const int3 grid = int3(floor(worldPos / max(voxel, 1e-4f)));
    const uint normCode = sharcQuantizeNormalOctant(normal);

    uint h0 = introHash(uint(grid.x) * 73856093u ^ uint(grid.y) * 19349663u ^ uint(grid.z) * 83492791u);
    h0 = introHashCombine(h0, (level << 4u) | normCode);
    uint h1 = introHash(uint(grid.z) * 2654435761u ^ uint(grid.x) * 2246822519u ^ uint(grid.y) * 3266489917u);
    h1 = introHashCombine(h1, (normCode << 8u) | level);

    outBucket = h0 & kSharcCapacityMask;
    outTag = (h1 == 0u) ? 1u : h1;
}

// Read-only 4-slot linear probe lookup into the resolved SHaRC cache.
bool sharcQueryCache(float3 worldPos, float3 normal, float3 cameraPos, float sceneScale,
                     StructuredBuffer<uint> hashEntries,
                     StructuredBuffer<SharcResolvedEntry> resolvedEntries,
                     out float3 outRadiance)
{
    outRadiance = float3(0.0f, 0.0f, 0.0f);
    uint bucket, tag;
    sharcHashSpatial(worldPos, normal, cameraPos, sceneScale, bucket, tag);

    [unroll]
    for (uint probe = 0u; probe < kSharcProbeLength; ++probe)
    {
        const uint slot = (bucket + probe) & kSharcCapacityMask;
        const uint stored = hashEntries[slot];
        if (stored == tag)
        {
            const SharcResolvedEntry e = resolvedEntries[slot];
            const uint samples = sharcEntrySampleCount(e);
            if (samples > 0u && all(isfinite(sharcEntryRadiance(e))))
            {
                outRadiance = max(sharcEntryRadiance(e), float3(0.0f, 0.0f, 0.0f));
                return true;
            }
            return false;
        }
        if (stored == 0u)
        {
            return false;
        }
    }
    return false;
}

// Insert-or-find 4-slot linear probe for the SHaRC update pass.
//
// The training pass deposits far more vertices per frame than the table has slots
// (~510k deposits into 2^18 slots at 1/4 resolution), so an insert that cannot find a free
// slot MUST replace an existing entry instead of giving up. Otherwise the table saturates with
// the first frame's geometry and every later query misses. Returns the slot index and reports
// whether a previous voxel was evicted (the caller must invalidate its resolved entry).
uint sharcFindOrInsertSlot(float3 worldPos, float3 normal, float3 cameraPos, float sceneScale,
                           RWStructuredBuffer<uint> hashEntries, out bool outEvicted)
{
    outEvicted = false;
    uint bucket, tag;
    sharcHashSpatial(worldPos, normal, cameraPos, sceneScale, bucket, tag);

    [unroll]
    for (uint probe = 0u; probe < kSharcProbeLength; ++probe)
    {
        const uint slot = (bucket + probe) & kSharcCapacityMask;
        uint prev = 0u;
        InterlockedCompareExchange(hashEntries[slot], 0u, tag, prev);
        if (prev == 0u || prev == tag)
        {
            return slot;
        }
    }

    // All probed slots belong to other voxels: claim the bucket head for the newest training sample.
    const uint replaceSlot = bucket & kSharcCapacityMask;
    uint prev = 0u;
    InterlockedExchange(hashEntries[replaceSlot], tag, prev);
    outEvicted = (prev != 0u && prev != tag);
    return replaceSlot;
}

// Invalidates a resolved entry whose voxel key was just replaced, so the next resolve pass does not
// blend a different voxel's radiance into it.
void sharcInvalidateResolved(uint slot, RWStructuredBuffer<uint> resolvedUints)
{
    if (slot >= kSharcCapacity)
    {
        return;
    }
    const uint base = slot * 4u;
    resolvedUints[base + 0u] = 0u;
    resolvedUints[base + 1u] = 0u;
    resolvedUints[base + 2u] = 0u;
    resolvedUints[base + 3u] = 0u;
}

void sharcDepositRadiance(uint slot, float3 radiance, RWStructuredBuffer<uint> accumBuffer)
{
    if (slot >= kSharcCapacity || !all(isfinite(radiance)))
    {
        return;
    }
    const float3 clamped = clamp(max(radiance, float3(0.0f, 0.0f, 0.0f)),
                                 float3(0.0f, 0.0f, 0.0f), float3(64.0f, 64.0f, 64.0f));
    const uint3 q = uint3(clamped * kSharcFixedPointScale + 0.5f);
    const uint base = slot * 4u;
    uint dummy;
    InterlockedAdd(accumBuffer[base + 0u], q.x, dummy);
    InterlockedAdd(accumBuffer[base + 1u], q.y, dummy);
    InterlockedAdd(accumBuffer[base + 2u], q.z, dummy);
    InterlockedAdd(accumBuffer[base + 3u], 1u,  dummy);
}

#endif // INTRO_SHARC_COMMON_SLANG
