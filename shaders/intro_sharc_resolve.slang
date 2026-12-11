// intro_sharc_resolve.slang - SHaRC temporal blend, stale eviction, and accum clear (T026).
//
// Contract: specs/002-rtxpt-hybrid-pipeline/contracts/intro-sharc-indirect.md (FR-008)
// Standard portable compute shader ([numthreads(256,1,1)] over kSharcCapacity = 262144).
#include "shader_io.h"
#include "intro/intro_sharc_common.slang"

[[vk::binding(0, 0)]] RWStructuredBuffer<uint>               sharcHashEntries DEMO_REGISTER(u0);
[[vk::binding(1, 0)]] RWStructuredBuffer<uint>               sharcAccumBuffer DEMO_REGISTER(u1);
[[vk::binding(2, 0)]] RWStructuredBuffer<SharcResolvedEntry> sharcResolved    DEMO_REGISTER(u2);
[[vk::binding(3, 0)]] RWStructuredBuffer<uint>               sharcStats       DEMO_REGISTER(u3);
// Hybrid telemetry (T035): word indices mirror render/rt/RTHybridTelemetry.h.
[[vk::binding(4, 0)]] RWStructuredBuffer<uint>               hybridTelemetry  DEMO_REGISTER(u4);

struct SharcResolvePush
{
    float4 params0; // x = capacity, y = accumFrames (12), z = staleFrames (64), w = record paired resolve inputs
};
[[vk::push_constant]] ConstantBuffer<SharcResolvePush> resolvePush;

[shader("compute")]
[numthreads(256, 1, 1)]
void CS_SharcResolve(uint3 tid : SV_DispatchThreadID)
{
    const uint idx = tid.x;
    const uint capacity = uint(resolvePush.params0.x + 0.5f);
    if (idx >= capacity)
    {
        return;
    }

    const uint key = sharcHashEntries[idx];
    const uint base = idx * 4u;
    const uint4 accum = uint4(sharcAccumBuffer[base + 0u],
                              sharcAccumBuffer[base + 1u],
                              sharcAccumBuffer[base + 2u],
                              sharcAccumBuffer[base + 3u]);
    // Always clear accumulation buffer for next frame.
    sharcAccumBuffer[base + 0u] = 0u;
    sharcAccumBuffer[base + 1u] = 0u;
    sharcAccumBuffer[base + 2u] = 0u;
    sharcAccumBuffer[base + 3u] = 0u;

    if (key == 0u)
    {
        return;
    }

    const uint maxAccumFrames = max(uint(resolvePush.params0.y + 0.5f), 1u);
    const uint maxStaleFrames = max(uint(resolvePush.params0.z + 0.5f), 1u);

    SharcResolvedEntry entry = sharcResolved[idx];
    const uint packedAge = asuint(entry.radianceAndSamples.w);
    const uint prevSamples = packedAge & 0xFFFFu;
    const uint prevAge = (packedAge >> 16u) & 0xFFFFu;

    const float3 luma = float3(0.2126f, 0.7152f, 0.0722f);
    const float previousY = prevSamples > 0u ? dot(entry.radianceAndSamples.xyz, luma) : 0.0f;
    float frameY = 0.0f;
    float frameWeight = 0.0f;
    if (accum.w > 0u)
    {
        const float invSamples = 1.0f / (float(accum.w) * kSharcFixedPointScale);
        const float3 newRad = float3(accum.x, accum.y, accum.z) * invSamples;
        const uint nextSamples = min(prevSamples + 1u, maxAccumFrames);
        const float alpha = (prevSamples == 0u) ? 1.0f : (1.0f / float(nextSamples));
        frameY = dot(newRad, luma);
        frameWeight = alpha;
        float3 blended = (prevSamples == 0u)
            ? newRad
            : lerp(entry.radianceAndSamples.xyz, newRad, alpha);
        if (!all(isfinite(blended)))
        {
            blended = float3(0.0f, 0.0f, 0.0f);
        }
        // Age resets to 0 for a refreshed voxel.
        entry = sharcMakeResolvedEntry(blended, nextSamples & 0xFFFFu);
        sharcResolved[idx] = entry;
    }
    else
    {
        const uint nextAge = prevAge + 1u;
        if (nextAge > maxStaleFrames)
        {
            // Evict stale voxel entry.
            sharcHashEntries[idx] = 0u;
            sharcResolved[idx] = sharcMakeResolvedEntry(float3(0.0f, 0.0f, 0.0f), 0u);
            uint dummy;
            InterlockedAdd(sharcStats[2u], 1u, dummy);   // evictions (cache-local stats)
            InterlockedAdd(hybridTelemetry[6u], 1u, dummy); // evictions (T035 telemetry block)
        }
        else
        {
            entry = sharcMakeResolvedEntry(entry.radianceAndSamples.xyz,
                                           (prevSamples & 0xFFFFu) | ((nextAge & 0xFFFFu) << 16u));
            sharcResolved[idx] = entry;
        }
    }
    if (resolvePush.params0.w > 0.5f)
    {
        const uint baseWord = SHARC_RESOLVE_OFFSET + idx * SHARC_RESOLVE_WORDS;
        hybridTelemetry[baseWord] = asuint(float(accum.w));
        hybridTelemetry[baseWord + 1u] = asuint(previousY);
        hybridTelemetry[baseWord + 2u] = asuint(frameY);
        hybridTelemetry[baseWord + 3u] = asuint(frameWeight);
    }
}
