// rt_reflection_classify.slang — 8x8 Tile Classify & Stream Compaction for
// 1.B Pure HWRT Reflections (RayScheduler).
//
// Evaluates each 8x8 tile in parallel:
//   - If ANY pixel in the tile has valid depth AND perceptualRoughness <= cutoff,
//     appends packed `(tileY << 16) | tileX` to `activeTiles` and increments
//     `indirectDispatchArgs[0]` (groupCountX for dispatchIndirect).
//   - Otherwise (all 64 pixels are sky or matte rough > cutoff), clears all 64
//     pixels of `reflectionRawOut` directly to `(0, 0, 0, -1)` so ZERO RT
//     reflection threads are launched for that tile.
#include "shader_io.h"

[[vk::binding(0, 0)]]
Texture2D<float4> classifyGBuffer0;
[[vk::binding(1, 0)]]
Texture2D<float> classifyDepth;
[[vk::binding(2, 0)]]
RWStructuredBuffer<uint> activeTiles;
[[vk::binding(3, 0)]]
RWStructuredBuffer<uint> indirectDispatchArgs;
[[vk::binding(4, 0)]]
RWTexture2D<float4> reflectionRawOut;

[[vk::push_constant]]
ConstantBuffer<GPUDrivenAOPushConstants> classifyPush;

groupshared uint s_tileActive;

[shader("compute")]
[numthreads(8, 8, 1)]
void kernelClassifyReflectionTiles(uint3 groupId : SV_GroupID,
                                   uint3 groupThreadId : SV_GroupThreadID,
                                   uint3 dispatchThreadId : SV_DispatchThreadID)
{
    if (groupThreadId.x == 0u && groupThreadId.y == 0u)
    {
        s_tileActive = 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    const uint2 traceSize = uint2(classifyPush.params0.xy);
    const float roughnessCutoff = classifyPush.params0.z;
    const bool inBounds = (dispatchThreadId.x < traceSize.x && dispatchThreadId.y < traceSize.y);

    if (inBounds)
    {
        uint fullW = traceSize.x;
        uint fullH = traceSize.y;
        classifyDepth.GetDimensions(fullW, fullH);
        const float2 uv = (float2(dispatchThreadId.xy) + 0.5f) / float2(traceSize);
        const int2 fullCoord = clamp(int2(uv * float2(fullW, fullH)),
                                     int2(0, 0), int2(max(fullW, 1u) - 1u, max(fullH, 1u) - 1u));
        const float depth = classifyDepth.Load(int3(fullCoord, 0));
        if (depth > 0.0001f)
        {
            const float roughness = saturate(classifyGBuffer0.Load(int3(fullCoord, 0)).a);
            if (roughness <= roughnessCutoff)
            {
                InterlockedOr(s_tileActive, 1u);
            }
        }
    }

    GroupMemoryBarrierWithGroupSync();

    if (s_tileActive != 0u)
    {
        if (groupThreadId.x == 0u && groupThreadId.y == 0u)
        {
            uint slot = 0u;
            InterlockedAdd(indirectDispatchArgs[0], 1u, slot);
            activeTiles[slot] = ((groupId.y & 0xFFFFu) << 16u) | (groupId.x & 0xFFFFu);
        }
    }
    else if (inBounds)
    {
        // Entire 8x8 tile skipped: write sentinel a = -1 directly (no RT threadgroup needed).
        reflectionRawOut[dispatchThreadId.xy] = float4(0.0f, 0.0f, 0.0f, -1.0f);
    }
}
