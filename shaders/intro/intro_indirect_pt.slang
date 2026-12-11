// intro_indirect_pt.slang - Step 6: one indirect pass for diffuse + specular
// (feature 002-rtxpt-hybrid-pipeline, task T027).
//
// Contract: specs/002-rtxpt-hybrid-pipeline/contracts/intro-sharc-indirect.md (FR-009)
//
// Both primary lobes share one dispatch, hit shading and the SHaRC cache. The denoiser
// expects a sample for each lobe every frame. Each lobe gets its own stratified set.
// u0 stores diffuse irradiance (PI times cosine-weighted incoming radiance).
// u3 stores reflected radiance including the primary GGX weight, plus mean hit distance.
//
// MSC root signature: SRV t0..t15 + t16 bindless, UAV u0..u3, SMP s0..s4, CBV b0.

#include "../rt_hit_shading.slang"
#include "../rt_path_continuation.slang"
#include "../rt_transport.slang"

[[vk::binding(3, 1)]] RWTexture2D<float4> specularOut DEMO_REGISTER(u3);

#include "../sharc_pair_layout.h"

struct SharcPair
{
    float4 cached;    // xyz = linear outgoing radiance; w = bounce + 1 on hit, -1 on lookup miss
    float4 traced;    // xyz = uncached tail; w = local direct luminance at the paired vertex
    float4 vertex;    // xyz = world position; w = segment length
    float4 deep;      // RGB = twelve-vertex uncached tail, w = emitter segment comparison
    float4 resolve;   // current deposit count, historical Y, frame Y, actual blend weight
    float4 support;   // voxel level, refreshed frames, age, primary-to-hit throughput luminance
};

void writeSharcPair(uint2 cell, SharcPair pair)
{
    const uint base = SHARC_PAIR_OFFSET + (cell.y * SHARC_PAIR_WIDTH + cell.x) * SHARC_PAIR_WORDS;
    [unroll] for (uint i = 0u; i < 4u; ++i)
    {
        hybridTelemetry[base + i] = asuint(pair.cached[i]);
        hybridTelemetry[base + 4u + i] = asuint(pair.traced[i]);
        hybridTelemetry[base + 8u + i] = asuint(pair.vertex[i]);
        hybridTelemetry[base + 12u + i] = asuint(pair.support[i]);
        hybridTelemetry[base + 16u + i] = asuint(pair.deep[i]);
        hybridTelemetry[base + 20u + i] = asuint(pair.resolve[i]);
    }
}

// Integrate incoming radiance. The caller applies the primary BRDF and owns its output lane.
float3 introIndirectTracePath(float3 origin, float3 normal, float3 dir, uint pixelHash,
                              uint bounceCount, float maxDistance, uint seedIndex,
                              bool specularPrimary, bool compareTail, out SharcPair pair,
                              out float firstHitDistance)
{
    pair = (SharcPair)0;
    float3 beautyAtHit = float3(0, 0, 0);
    const float3 luma = float3(0.2126f, 0.7152f, 0.0722f);
    firstHitDistance = maxDistance;
    float3 accumulated = float3(0.0f, 0.0f, 0.0f);
    float3 throughput = float3(1.0f, 1.0f, 1.0f);
    float3 pathOrigin = origin;
    float3 pathDir = dir;
    uint vertexSeed = rtgiHash(pixelHash ^ (seedIndex * 2654435761u));
    bool specularArrival = specularPrimary;

    uint endVertex = bounceCount;
    bool savedShort = false;
    for (uint bounce = 0u; bounce < endVertex; ++bounce)
    {
        float pathTMin = 0.0f;
        const float3 pathOriginBiased =
            rtTransportVisibilityOrigin(pathOrigin, normal, pathDir, rtgiParams.params1.x, pathTMin);
        const RTHitResult stepRes =
            rtTraceClosestHitRay(pathOriginBiased, pathDir, pathTMin, maxDistance);
        if (!stepRes.hit)
        {
            const float3 env = throughput * rtgiSampleEnvironment(pathDir);
            accumulated += env;
            break;
        }

        const float3 stepPos = pathOriginBiased + pathDir * stepRes.rayT;
        if (bounce == 0u)
        {
            firstHitDistance = stepRes.rayT;
        }
        // The G-buffer supplies the primary vertex. All traced hits are secondary in ReferencePT.
        const RTHit stepHit = fetchHit(stepRes, pathDir, 0.5f);
        const float3 stepNormal = stepHit.normal;

        // SHaRC stores the voxel's outgoing radiance L_out (direct + indirect), so a cache hit
        // replaces this vertex's shading entirely (same composition as rtgi_trace.slang).
        if (bounce >= 1u && !specularArrival && !specularPrimary && pair.cached.w <= 0.0f)
        {
            float3 sharcRadiance;
            uint history, slot;
            if (rtQuerySharcIrradiance(stepPos, stepNormal, stepRes.rayT, sharcRadiance, history, slot))
            {
                // The voxel already stores a fully traced L_out (direct + indirect), so the
                // cache-off multi-scatter compensation must NOT be applied here: it is the
                // *truncated* terminal that needs it, and doubling it over-brightened every path
                // that terminated on the cache (measured +28% p50).
                // rtQuerySharcIrradiance returns E = PI * L_out (the diffuse accumulator is an
                // irradiance signal multiplied by PI at the end). The radiance lane needs L_out itself.
                // params5.w = diagnostic gain on the cached term (0 means 1.0). Used only to measure
                // whether the cache under-reads uniformly versus tracing (see verification.md).
                const float cacheGain = rtgiParams.params5.w > 0.0f ? rtgiParams.params5.w : 1.0f;
                const float3 cachedRadiance = throughput * sharcRadiance * (1.0f / kRTGIPi) * cacheGain;
                if (!compareTail)
                {
                    accumulated += cachedRadiance;
                    break;
                }
                const uint resolveBase = SHARC_RESOLVE_OFFSET + slot * SHARC_RESOLVE_WORDS;
                [unroll] for (uint i = 0u; i < SHARC_RESOLVE_WORDS; ++i)
                    pair.resolve[i] = asfloat(hybridTelemetry[resolveBase + i]);
                endVertex = bounce + 12u;
                beautyAtHit = accumulated + cachedRadiance;
                pair.cached = float4(sharcRadiance / kRTGIPi, float(bounce + 1u));
                pair.vertex = float4(stepPos, stepRes.rayT);
                pair.support = float4(sharcComputeVoxelLevel(stepPos, rtgiParams.cameraPosition.xyz, 1.0f),
                                      history & 65535u, history >> 16u, dot(throughput, luma));
                // Continue the actual hit with its original direction, RNG and remaining depth.
                // Restart only the radiometric units so the tail measures Lo at this vertex.
                accumulated = float3(0, 0, 0);
                throughput = float3(1, 1, 1);
            }
            else if (compareTail)
            {
                pair.cached.w = -1.0f;
            }
        }

        const bool atPair = compareTail && pair.cached.w == float(bounce + 1u);
        const bool shortTerminal = bounce + 1u == bounceCount;
        const bool terminalVertex = bounce + 1u == endVertex;
        float visibilityPair;
        const float3 direct = throughput * shadeHitDirect(stepHit, stepPos, pathDir, vertexSeed,
            shortTerminal || terminalVertex, atPair, visibilityPair);
        accumulated += direct;
        if (atPair)
        {
            pair.traced.w = dot(direct, luma);
            pair.deep.w = visibilityPair;
        }

        const float3 stepAlbedo =
            max(stepHit.albedo, float3(0, 0, 0)) * (1.0f - saturate(stepHit.metallic));
        const float3 shadedThroughput = throughput * stepAlbedo;
        if (shortTerminal || terminalVertex)
        {
            // Only the environment/energy-compensation term: the vertex's direct light was already
            // added above, and there is no legacy incoming-irradiance cache in this pass.
            const bool skyNeeActive = (uint(rtgiParams.params3.z + 0.5f) & kRTGIFlagSkyNee) != 0u;
            const float3 terminal = shadedThroughput * rtTransportTerminal(
                float3(1, 1, 1),
                skyNeeActive ? float3(0, 0, 0) : rtgiSampleEnvironment(stepNormal),
                float3(0, 0, 0), rtgiParams.params3.y);
            if (terminalVertex)
            {
                accumulated += terminal;
                break;
            }
            // The short production estimator includes terminal sky NEE. The longer probe will
            // sample the continuation explicitly, so replace only this vertex's direct estimate.
            pair.traced.xyz = accumulated + terminal;
            savedShort = true;
            accumulated += throughput * shadeHitDirect(stepHit, stepPos, pathDir, vertexSeed, false) - direct;
        }

        vertexSeed = rtgiHash(vertexSeed ^ 0x9E3779B9u);
        pathOrigin = stepPos + stepNormal * max(rtgiParams.params1.y, 0.0f);
        normal = stepNormal;
        const float2 contU = float2(rtgiRadicalInverse(vertexSeed),
                                    rtgiRadicalInverse(rtgiHash(vertexSeed ^ 0x9e3779b9u)));
        // A glossy secondary surface also reflects light into a diffuse primary.
        // Both paths integrate outgoing radiance until the primary BRDF is applied.
        const RTContinuationSample cont = rtSamplePathContinuation(
            -pathDir, stepNormal, stepNormal, stepHit.albedo, stepHit.metallic,
            stepHit.roughness, contU, false);
        if (!cont.valid)
        {
            break;
        }
        throughput *= cont.weight;
        specularArrival = cont.specular;
        pathDir = cont.direction;
    }
    if (compareTail && pair.cached.w > 0.0f)
    {
        if (!savedShort) pair.traced.xyz = accumulated;
        pair.deep.xyz = accumulated;
        return beautyAtHit;
    }
    return accumulated;
}

[numthreads(8, 8, 1)]
void CS_IntroIndirectPT(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    const uint2 extent = uint2(rtgiParams.extentAndInvExtent.xy + 0.5f);
    if (dispatchThreadId.x >= extent.x || dispatchThreadId.y >= extent.y)
        return;

    const float2 uv = (float2(dispatchThreadId.xy) + 0.5f) * rtgiParams.extentAndInvExtent.zw;
    // A half-resolution ray starts on one G-buffer surface, including at silhouettes.
    uint fullW, fullH;
    sceneDepth.GetDimensions(fullW, fullH);
    const uint2 fullSize = uint2(fullW, fullH);
    const uint2 pixel = min(uint2(uv * float2(fullSize)), fullSize - 1u);
    const float2 surfaceUv = (float2(pixel) + 0.5f) / float2(fullSize);
    const float depth = sceneDepth.Load(int3(pixel, 0)).r;
    const uint2 grid = min(extent, uint2(SHARC_PAIR_WIDTH, SHARC_PAIR_HEIGHT));
    const uint2 cell = dispatchThreadId.xy * grid / extent;
    const uint2 cellStart = (cell * extent + grid - 1u) / grid;
    const bool probe = (uint(rtgiParams.params3.z) & SHARC_PAIR_TRACE_FLAG) != 0u && all(dispatchThreadId.xy == cellStart);
    if (depth <= 0.0001f)
    {
        if (probe) writeSharcPair(cell, (SharcPair)0);
        rtgiOut[dispatchThreadId.xy] = float4(0, 0, 0, 0);
        specularOut[dispatchThreadId.xy] = float4(0, 0, 0, -1);
        rtTelemetryAdd(kRTTelStageEarlyOut, 1u);
        return;
    }
    rtTelemetryAdd(kRTTelStageRecorded, 1u);

    const float3 worldPos = rtgiReconstructWorldPosition(surfaceUv, depth);
    const float4 packed = gbufferPacked.Load(int3(pixel, 0));
    const float3 normal = rtgiDecodeNormalOct(packed.rg);
    const float metallic = saturate(packed.b);
    const float4 baseColor = gbuffer0.Load(int3(pixel, 0));
    const float perceptualRoughness = saturate(baseColor.a);
    const float3 V = normalize(rtgiParams.cameraPosition.xyz - worldPos);
    const float maxDistance = max(rtgiParams.params0.x, 0.05f);
    const uint bounceCount = max(uint(rtgiParams.params1.w + 0.5f), 1u);
    const uint frameIndex = uint(rtgiParams.params0.w);
    const uint pixelHash = rtgiHash(
        dispatchThreadId.x * 1973u + dispatchThreadId.y * 9277u + frameIndex * 26699u);

    const uint diffuseRays = max(uint(rtgiParams.params5.x + 0.5f), 1u);
    const uint specularRays = max(uint(rtgiParams.params5.y + 0.5f), 1u);

    const float3 origin = worldPos + normal * max(rtgiParams.params1.x, 0.0f);
    // Independently rotate each dimension of the Hammersley set. Reusing pixelHash for
    // both dimensions ties azimuth to elevation even across different frames.
    const float2 diffuseRotation = float2(rtgiRadicalInverse(pixelHash),
                                          rtgiRadicalInverse(rtgiHash(pixelHash ^ 0x85ebca6bu)));
    const float2 specularRotation = float2(rtgiRadicalInverse(rtgiHash(pixelHash ^ 0xc2b2ae35u)),
                                           rtgiRadicalInverse(rtgiHash(pixelHash ^ 0x27d4eb2fu)));

    // Diffuse lobe: cosine-weighted, E = PI * mean(Lo) (cosine pdf = cos/PI).
    float3 diffuseAccum = float3(0.0f, 0.0f, 0.0f);
    for (uint ray = 0u; ray < diffuseRays; ++ray)
    {
        const float2 u = frac(float2(float(ray) / float(diffuseRays), rtgiRadicalInverse(ray)) + diffuseRotation);
        const float3 dir = rtgiCosineHemisphere(u, normal);
        float firstHitDist = maxDistance;
        SharcPair pair;
        const bool selected = probe && ray == frameIndex % diffuseRays;
        diffuseAccum += introIndirectTracePath(origin, normal, dir, pixelHash, bounceCount,
                                              maxDistance, ray, false, selected, pair, firstHitDist);
        if (selected) writeSharcPair(cell, pair);
    }
    const float3 irradiance = diffuseAccum * (kRTGIPi / float(diffuseRays))
        * max(rtgiParams.params0.z, 0.0f);

    // Specular lobe: GGX VNDF around the primary normal, same distribution as the reflection
    // kernel. Apply the primary BRDF weight before reconstruction.
    const float alpha = max(perceptualRoughness * perceptualRoughness, 0.001f);
    // Primary-vertex specular BRDF. With GGX *visible*-normal sampling `f*cos/pdf == F(VdotH)*G2/G1`,
    // so that is the exact per-sample weight and the lighting pass composes traced radiance with unit
    // weight. The split-sum `F0*A+B` is the *average* of this factor, and it is only correct against a
    // prefiltered environment: Monte-Carlo integration of the true directional albedo shows the fit at
    // 0.029 against 0.106 for (NdotV=0.15, roughness=0.8), i.e. 3.6x low exactly where an enclosed
    // interior is viewed edge-on (see verification.md, "specular weight ground truth").
    const float nDotV = max(dot(normal, V), 1e-4f);
    const float3 f0 = lerp(float3(0.04f, 0.04f, 0.04f), max(baseColor.rgb, float3(0, 0, 0)), metallic);
    float3 b1 = float3(0, 0, 0);
    float3 b2 = float3(0, 0, 0);
    rtgiBranchlessONB(normal, b1, b2);
    const float3 Ve = float3(dot(V, b1), dot(V, b2), dot(V, normal));
    float3 specularAccum = float3(0.0f, 0.0f, 0.0f);
    float hitDistanceSum = 0.0f;
    uint hitCount = 0u;
    for (uint ray = 0u; ray < specularRays; ++ray)
    {
        const float2 u = frac(float2(float(ray) / float(specularRays), rtgiRadicalInverse(ray)) + specularRotation);
        const float3 hLocal = rtgiSampleGGXVNDF(Ve, alpha, u.x, u.y);
        const float3 h = normalize(b1 * hLocal.x + b2 * hLocal.y + normal * hLocal.z);
        float3 dir = 2.0f * dot(V, h) * h - V;
        // A VNDF sample whose reflection falls below the tangent plane has BRDF value zero and must
        // contribute zero; the old cosine fallback injected the radiance of the diffuse hemisphere
        // instead, which for this view is the dark corridor floor.
        const float nDotL = dot(normal, dir);
        if (nDotL <= 0.001f)
        {
            continue;
        }
        const float3 primaryWeight = rtSchlickFresnel(f0, saturate(dot(V, h)))
            * rtSmithGGXG2OverG1(alpha, nDotV, nDotL);
        float firstHitDist = maxDistance;
        SharcPair unused;
        const float3 radiance = introIndirectTracePath(
            origin, normal, dir, pixelHash, bounceCount, maxDistance, ray + diffuseRays, true, false, unused,
            firstHitDist);
        specularAccum += primaryWeight * radiance;
        hitDistanceSum += firstHitDist;
        ++hitCount;
    }
    // Same firefly guard as rt_reflection_trace.slang: a 1/p lobe weight can spike when a bright
    // local light is hit through a low-probability lobe, and an unclamped spike biases the temporal
    // denoiser (measured +20% p50 on a 128-local-light scene against +12% with the clamp).
    float3 specular = specularAccum * (1.0f / float(max(specularRays, 1u)));
    specular = clamp(specular, float3(0.0f, 0.0f, 0.0f), float3(64.0f, 64.0f, 64.0f));
    const float meanHitDistance = hitCount > 0u
        ? hitDistanceSum / float(hitCount)
        : maxDistance;

    rtgiOut[dispatchThreadId.xy] = float4(irradiance, 1.0f);
    specularOut[dispatchThreadId.xy] = float4(specular, meanHitDistance);
    rtTelemetryAdd(kRTTelTracedDiffuse, 1u);
    rtTelemetryAdd(kRTTelTracedSpecular, 1u);
}
