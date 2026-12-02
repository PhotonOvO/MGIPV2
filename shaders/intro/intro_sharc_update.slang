// intro_sharc_update.slang - SHaRC quarter-res deep multi-bounce cache training pass (T026).
//
// Contract: specs/002-rtxpt-hybrid-pipeline/contracts/intro-sharc-indirect.md (FR-008)
// Dispatched at ceil(W/4) x ceil(H/4) with [numthreads(8,8,1)]. Each thread picks a temporally
// jittered pixel inside its 4x4 block, traces a deep 6-bounce path (Russian Roulette DISABLED)
// and propagates radiance back across a 4-vertex sliding window into the SHaRC accumulation buffer.
//
// MSC root signature: SRV 528 (t0..t15 core + t16..t527 bindless textures), UAV 4, SMP 2, CBV b0.
#include "../shader_io.h"
#include "../rt_common.slang"
#include "intro_common.slang"
#include "intro_sharc_common.slang"

[[vk::binding(0, 0)]]  RaytracingAccelerationStructure sharcScene       DEMO_REGISTER(t0);
[[vk::binding(1, 0)]]  StructuredBuffer<RTInstance>    sharcInstances   DEMO_REGISTER(t1);
[[vk::binding(2, 0)]]  Texture2D<float4>               sharcEnvironment DEMO_REGISTER(t2);
[[vk::binding(3, 0)]]  Texture2D<float>                sharcDepth       DEMO_REGISTER(t3);
[[vk::binding(4, 0)]]  ByteAddressBuffer               sharcVertexArena DEMO_REGISTER(t4);
[[vk::binding(5, 0)]]  ByteAddressBuffer               sharcIndexArena  DEMO_REGISTER(t5);
[[vk::binding(6, 0)]]  StructuredBuffer<RTMaterialData> sharcMaterials  DEMO_REGISTER(t6);
[[vk::binding(7, 0)]]  Texture2D<float4>               sharcGBuffer0    DEMO_REGISTER(t7);
[[vk::binding(8, 0)]]  Texture2D<float4>               sharcGBuffer1    DEMO_REGISTER(t8);
[[vk::binding(16, 0)]] Texture2D<float4>               sharcBindless[kRTBindlessMaterialTextureCapacity] DEMO_REGISTER(t16);

[[vk::binding(0, 1)]]  RWStructuredBuffer<uint>        sharcHashEntries DEMO_REGISTER(u0);
[[vk::binding(1, 1)]]  RWStructuredBuffer<uint>        sharcAccumBuffer DEMO_REGISTER(u1);
[[vk::binding(2, 1)]]  RWStructuredBuffer<uint>        sharcResolvedUints DEMO_REGISTER(u2);
// Hybrid telemetry (T035): word 6 = cache evictions (replace + stale), mirroring
// render/rt/RTHybridTelemetry.h.
[[vk::binding(3, 1)]]  RWStructuredBuffer<uint>        hybridTelemetry  DEMO_REGISTER(u3);

[[vk::binding(0, 2)]]  SamplerState                    sharcSampler     DEMO_REGISTER(s0);

[[vk::push_constant]]  ConstantBuffer<SharcParams>     sharcParams;

float2 sharcDirToEquirect(float3 d)
{
    d = normalize(d);
    const float u = atan2(d.z, d.x) / (2.0f * kIntroPi) + 0.5f;
    const float v = asin(clamp(d.y, -1.0f, 1.0f)) / kIntroPi + 0.5f;
    return float2(u, 1.0f - v);
}

float3 sharcSampleEnv(float3 d)
{
    const float4 s = sharcEnvironment.SampleLevel(sharcSampler, sharcDirToEquirect(d), 0.0f);
    return max(s.rgb, float3(0.0f, 0.0f, 0.0f)) * max(sharcParams.cacheParams.w, 0.0f);
}

float3 sharcDecodeNormalOct(float2 encoded)
{
    float2 f = encoded * 2.0f - 1.0f;
    float3 n = float3(f.x, f.y, 1.0f - abs(f.x) - abs(f.y));
    if (n.z < 0.0f)
    {
        float2 s = float2(n.x >= 0.0f ? 1.0f : -1.0f, n.y >= 0.0f ? 1.0f : -1.0f);
        n.xy = (1.0f - abs(n.yx)) * s;
    }
    return normalize(n);
}

float3 sharcReconstructWorld(float2 uv, float depth)
{
    const float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
    const float4 clip = float4(ndc, depth, 1.0f);
    const float4 w = mul(sharcParams.inverseViewProjection, clip);
    return w.xyz / w.w;
}

bool sharcAcceptAlphaTest(uint instanceId, uint primIndex, float2 bary)
{
    const uint texCount = uint(max(sharcParams.sunColorAndTexCount.w, 0.0f) + 0.5f);
    if (texCount == 0u) return true;
    uint instCount = 0u, instStride = 0u;
    sharcInstances.GetDimensions(instCount, instStride);
    if (instanceId >= instCount) return true;
    const RTMaterialData mat = sharcMaterials[instanceId];
    const uint alphaMode = uint(mat.alphaAndWorkflow.y + 0.5f);
    if (alphaMode == 0u) return true;
    if (alphaMode == 2u) return false;
    float alpha = mat.baseColorFactor.a;
    const int baseTex = mat.textureIndices0.x;
    if (baseTex >= 0 && uint(baseTex) < texCount && uint(baseTex) < kRTBindlessMaterialTextureCapacity)
    {
        const RTInstance inst = sharcInstances[instanceId];
        const float2 uv = rtInterpolateUV(inst, primIndex, bary, sharcVertexArena, sharcIndexArena);
        alpha *= sharcBindless[NonUniformResourceIndex(uint(baseTex))]
                     .SampleLevel(sharcSampler, uv, 1.0f).a;
    }
    return alpha >= mat.alphaAndWorkflow.x;
}

bool sharcTraceVisibility(float3 origin, float3 dir, float tmax)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = dir;
    ray.TMin = 1e-4f;
    ray.TMax = tmax;
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER> q;
    q.TraceRayInline(sharcScene,
        RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER, 0xFF, ray);
    while (q.Proceed())
    {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
        {
            if (sharcAcceptAlphaTest(q.CandidateInstanceID(), q.CandidatePrimitiveIndex(),
                                     q.CandidateTriangleBarycentrics()))
            {
                q.CommitNonOpaqueTriangleHit();
            }
        }
    }
    return q.CommittedStatus() == COMMITTED_NOTHING;
}

struct SharcHit
{
    bool hit;
    float t;
    float3 position;
    float3 normal;
    float3 albedo;
    float3 emissive;
};

SharcHit sharcTraceClosest(float3 origin, float3 dir)
{
    SharcHit h;
    h.hit = false;
    h.t = 1e9f;
    h.position = float3(0, 0, 0);
    h.normal = float3(0, 1, 0);
    h.albedo = float3(0, 0, 0);
    h.emissive = float3(0, 0, 0);

    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = dir;
    ray.TMin = 1e-4f;
    ray.TMax = 1.0e4f;
    RayQuery<RAY_FLAG_NONE> q;
    q.TraceRayInline(sharcScene, RAY_FLAG_NONE, 0xFF, ray);
    while (q.Proceed())
    {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
        {
            if (sharcAcceptAlphaTest(q.CandidateInstanceID(), q.CandidatePrimitiveIndex(),
                                     q.CandidateTriangleBarycentrics()))
            {
                q.CommitNonOpaqueTriangleHit();
            }
        }
    }
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
    {
        return h;
    }

    h.hit = true;
    h.t = q.CommittedRayT();
    h.position = origin + dir * h.t;
    const uint instId = q.CommittedInstanceID();
    const RTInstance inst = sharcInstances[instId];
    float2 uv;
    rtInterpolateNormalAndUV(inst, q.CommittedPrimitiveIndex(), q.CommittedTriangleBarycentrics(),
                             dir, sharcVertexArena, sharcIndexArena, h.normal, uv);
    h.albedo = saturate(inst.baseColor.rgb);
    h.emissive = max(inst.emissive.rgb, float3(0, 0, 0)) * max(inst.material.z, 0.0f);

    const uint texCount = uint(max(sharcParams.sunColorAndTexCount.w, 0.0f) + 0.5f);
    if (texCount > 0u)
    {
        const RTMaterialData mat = sharcMaterials[instId];
        const float mip = rtComputeRayConeMip(h.t, 0.75f);
        const int baseTex = mat.textureIndices0.x;
        if (baseTex >= 0 && uint(baseTex) < texCount && uint(baseTex) < kRTBindlessMaterialTextureCapacity)
        {
            h.albedo = saturate(sharcBindless[NonUniformResourceIndex(uint(baseTex))]
                                    .SampleLevel(sharcSampler, uv, mip).rgb * mat.baseColorFactor.rgb);
        }
        else
        {
            h.albedo = saturate(mat.baseColorFactor.rgb);
        }
        const int emTex = mat.textureIndices1.x;
        if (emTex >= 0 && uint(emTex) < texCount && uint(emTex) < kRTBindlessMaterialTextureCapacity)
        {
            h.emissive = max(sharcBindless[NonUniformResourceIndex(uint(emTex))]
                                 .SampleLevel(sharcSampler, uv, mip).rgb * mat.emissiveFactor.rgb,
                             float3(0, 0, 0)) * max(mat.emissiveFactor.a, 0.0f);
        }
    }
    return h;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void CS_SharcUpdate(uint3 tid : SV_DispatchThreadID)
{
    const uint2 fullExtent = uint2(sharcParams.extentAndParams.xy + 0.5f);
    const uint downscale = max(uint(sharcParams.extentAndParams.z + 0.5f), 1u);
    const uint2 gridExtent = (fullExtent + downscale - 1u) / downscale;
    if (tid.x >= gridExtent.x || tid.y >= gridExtent.y)
    {
        return;
    }

    const uint frameIndex = uint(sharcParams.extentAndParams.w + 0.5f);
    const uint blockSeed = introHashCombine(introHashCombine(tid.x, tid.y * 1973u), frameIndex);
    const uint2 offset = uint2(blockSeed & (downscale - 1u), (blockSeed >> 2u) & (downscale - 1u));
    const uint2 pixel = min(tid.xy * downscale + offset, fullExtent - 1u);
    const float2 uv = (float2(pixel) + 0.5f) / float2(fullExtent);

    const float depth = sharcDepth.Load(int3(pixel, 0));
    if (depth <= 1e-5f)
    {
        return;
    }

    const float3 cameraPos = sharcParams.cameraPosAndScale.xyz;
    const float sceneScale = sharcParams.cameraPosAndScale.w;
    const float3 sunDir = normalize(sharcParams.sunDirAndIntensity.xyz);
    const float sunIntensity = sharcParams.sunDirAndIntensity.w;
    const float3 sunColor = sharcParams.sunColorAndTexCount.rgb;
    const uint maxBounces = clamp(uint(sharcParams.cacheParams.x + 0.5f), 2u, 6u);

    const float3 primaryPos = sharcReconstructWorld(uv, depth);
    const float4 gb0 = sharcGBuffer0.Load(int3(pixel, 0));
    const float4 gb1 = sharcGBuffer1.Load(int3(pixel, 0));
    const float3 primaryNormal = sharcDecodeNormalOct(gb1.rg);
    const float3 primaryAlbedo = saturate(gb0.rgb);

    IntroRng rng;
    introRngInit(rng, pixel, frameIndex, 7u);

    // 4-vertex sliding propagation window in thread-local registers.
    uint   winSlot[4]   = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
    float3 winWeight[4] = { float3(0,0,0), float3(0,0,0), float3(0,0,0), float3(0,0,0) };
    float3 winRad[4]    = { float3(0,0,0), float3(0,0,0), float3(0,0,0), float3(0,0,0) };
    uint winCount = 0u;

    // Seed vertex 0 with the primary surface so nearby cache queries see direct + bounced energy.
    float3 curPos = primaryPos;
    float3 curNormal = primaryNormal;
    float3 curAlbedo = primaryAlbedo;

    // Direct sun at primary vertex + push into window.
    {
        float3 directPrimary = float3(0, 0, 0);
        const float ndotl = saturate(dot(curNormal, sunDir));
        if (ndotl > 0.0f && sunIntensity > 0.0f)
        {
            if (sharcTraceVisibility(introOffsetRay(curPos, curNormal), sunDir, 1.0e4f))
            {
                directPrimary = curAlbedo * (1.0f / kIntroPi) * sunColor * (sunIntensity * ndotl);
            }
        }
        bool evictedPrimary = false;
        winSlot[0] = sharcFindOrInsertSlot(
            curPos, curNormal, cameraPos, sceneScale, sharcHashEntries, evictedPrimary);
        if (evictedPrimary)
        {
            sharcInvalidateResolved(winSlot[0], sharcResolvedUints);
            uint telPrev;
            InterlockedAdd(hybridTelemetry[6u], 1u, telPrev);
        }
        winWeight[0] = curAlbedo;
        winRad[0] = directPrimary;
        winCount = 1u;
    }

    // Deep multi-bounce path (Russian Roulette DISABLED per contract).
    for (uint bounce = 0u; bounce < maxBounces; ++bounce)
    {
        const float3 rayOrigin = introOffsetRay(curPos, curNormal);
        const float3 rayDir = introCosineHemisphere(introRngNext2(rng), curNormal);
        const SharcHit h = sharcTraceClosest(rayOrigin, rayDir);

        if (!h.hit)
        {
            const float3 sky = sharcSampleEnv(rayDir);
            [unroll]
            for (uint w = 0u; w < 4u; ++w)
            {
                if (w < winCount)
                {
                    winRad[w] += winWeight[w] * sky;
                }
            }
            break;
        }

        // Direct sun NEE + emissive at hit vertex.
        float3 localRad = h.emissive;
        const float ndotl = saturate(dot(h.normal, sunDir));
        if (ndotl > 0.0f && sunIntensity > 0.0f)
        {
            if (sharcTraceVisibility(introOffsetRay(h.position, h.normal), sunDir, 1.0e4f))
            {
                localRad += h.albedo * (1.0f / kIntroPi) * sunColor * (sunIntensity * ndotl);
            }
        }

        // Propagate incoming radiance backward into all active window vertices and attenuate weights.
        [unroll]
        for (uint w = 0u; w < 4u; ++w)
        {
            if (w < winCount)
            {
                winRad[w] += winWeight[w] * localRad;
                winWeight[w] *= h.albedo;
            }
        }

        // Flush oldest vertex if window is full, then shift and append current hit vertex.
        if (winCount == 4u)
        {
            sharcDepositRadiance(winSlot[0], winRad[0], sharcAccumBuffer);
            winSlot[0] = winSlot[1]; winWeight[0] = winWeight[1]; winRad[0] = winRad[1];
            winSlot[1] = winSlot[2]; winWeight[1] = winWeight[2]; winRad[1] = winRad[2];
            winSlot[2] = winSlot[3]; winWeight[2] = winWeight[3]; winRad[2] = winRad[3];
            winCount = 3u;
        }
        const uint newIdx = winCount;
        bool evicted = false;
        winSlot[newIdx] = sharcFindOrInsertSlot(
            h.position, h.normal, cameraPos, sceneScale, sharcHashEntries, evicted);
        if (evicted)
        {
            sharcInvalidateResolved(winSlot[newIdx], sharcResolvedUints);
            uint telPrev;
            InterlockedAdd(hybridTelemetry[6u], 1u, telPrev);
        }
        winWeight[newIdx] = h.albedo;
        winRad[newIdx] = localRad;
        winCount += 1u;

        curPos = h.position;
        curNormal = h.normal;
        curAlbedo = h.albedo;
    }

    // Flush remaining window vertices.
    [unroll]
    for (uint w = 0u; w < 4u; ++w)
    {
        if (w < winCount)
        {
            sharcDepositRadiance(winSlot[w], winRad[w], sharcAccumBuffer);
        }
    }
}
