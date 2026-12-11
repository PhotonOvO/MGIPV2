// rt_reflection_trace.slang — RT specular reflection trace (inline RayQuery).
//
// For every shaded pixel below the roughness cutoff it traces GGX VNDF-sampled
// (Heitz 2018) reflection rays against the scene TLAS. Misses contribute
// environment radiance; hits are shaded by the shared rt_hit_shading module. The
// output is the average incident radiance (NO BRDF weight — the lighting pass
// applies the split-sum weight) with a = average hit distance. Pixels above the
// cutoff (or sky) output (0,0,0,-1) so the lighting pass falls back to prefiltered
// IBL. Shares the resource layout / params with rtgi_trace via rt_hit_shading.
//
// Compiled Slang -> HLSL (cs_6_5) -> DXC -> MSC inline RayQuery kernel. Root
// signature: SRV t0..t15, UAV u0..u3, sampler s0..s4, CBV b0.

#include "rt_hit_shading.slang"
#include "rt_path_continuation.slang"
#include "rt_transport.slang"

// GGX VNDF sampling lives in rt_hit_shading.slang (shared with the unified indirect kernel).

[numthreads(8, 8, 1)]
void CS_TraceRTReflection(uint3 groupId : SV_GroupID,
                          uint3 groupThreadId : SV_GroupThreadID,
                          uint3 rawDispatchId : SV_DispatchThreadID)
{
    uint2 dispatchThreadId = rawDispatchId.xy;
    if ((uint(rtgiParams.params3.z + 0.5f) & kRTGIFlagIndirectTileDispatch) != 0u)
    {
        const uint packedTile = activeReflectionTiles[groupId.x];
        const uint tileX = packedTile & 0xFFFFu;
        const uint tileY = (packedTile >> 16u) & 0xFFFFu;
        dispatchThreadId = uint2(tileX * 8u + groupThreadId.x, tileY * 8u + groupThreadId.y);
    }

    const uint2 extent = uint2(rtgiParams.extentAndInvExtent.xy + 0.5f);
    if (dispatchThreadId.x >= extent.x || dispatchThreadId.y >= extent.y)
        return;

    const float2 uv = (float2(dispatchThreadId.xy) + 0.5f) * rtgiParams.extentAndInvExtent.zw;
    const float depth = sceneDepth.SampleLevel(linearSampler, uv, 0.0f).r;
    if (depth <= 0.0001f)
    {
        rtgiOut[dispatchThreadId.xy] = float4(0, 0, 0, -1);
        rtTelemetryAdd(kRTTelStageEarlyOut, 1u);
        return;
    }

    const float3 worldPos = rtgiReconstructWorldPosition(uv, depth);
    const float3 N = rtgiDecodeNormalOct(gbufferPacked.SampleLevel(linearSampler, uv, 0.0f).rg);
    // gbuffer0.a stores perceptual roughness; GGX alpha = r^2.
    const float perceptualRoughness = saturate(gbuffer0.SampleLevel(linearSampler, uv, 0.0f).a);
    if (perceptualRoughness > rtgiParams.params3.x)
    {
        rtgiOut[dispatchThreadId.xy] = float4(0, 0, 0, -1);
        rtTelemetryAdd(kRTTelStageEarlyOut, 1u);
        return;
    }
    rtTelemetryAdd(kRTTelTracedSpecular, 1u);

    const float3 V = normalize(rtgiParams.cameraPosition.xyz - worldPos);
    const float alpha = max(perceptualRoughness * perceptualRoughness, 0.001f);
    // Exact per-sample primary specular weight (see intro_indirect_pt.slang for the derivation and the
    // Monte-Carlo ground truth that the split-sum average is 3.6x low at grazing on rough surfaces).
    const float4 gb0Refl = gbuffer0.SampleLevel(linearSampler, uv, 0.0f);
    const float metallicRefl = saturate(gbufferPacked.SampleLevel(linearSampler, uv, 0.0f).b);
    const float nDotVRefl = max(dot(N, V), 1e-4f);
    const float3 f0Refl = lerp(float3(0.04f, 0.04f, 0.04f), max(gb0Refl.rgb, float3(0, 0, 0)),
                               metallicRefl);
    const float maxDistance = max(rtgiParams.params0.x, 0.05f);
    const uint raysPerPixel = max(uint(rtgiParams.params0.y), 1u);
    const uint frameIndex = uint(rtgiParams.params0.w);

    const uint pixelHash = rtgiHash(
        dispatchThreadId.x * 1973u + dispatchThreadId.y * 9277u + frameIndex * 26699u);
    const float jitter = rtgiRadicalInverse(pixelHash);

    // Local hemisphere frame around N for VNDF sampling.
    float3 b1, b2;
    rtgiBranchlessONB(N, b1, b2);
    const float3 Ve = float3(dot(V, b1), dot(V, b2), dot(V, N));

    const uint bounceCount = max(uint(rtgiParams.params1.w + 0.5f), 1u);
    const float3 baseOrigin = worldPos + N * max(rtgiParams.params1.x, 0.0f);
    float3 accumulated = float3(0, 0, 0);
    float distanceSum = 0.0f;

    for (uint rayIndex = 0; rayIndex < raysPerPixel; ++rayIndex)
    {
        const float u0 = frac(jitter + float(rayIndex) / float(raysPerPixel));
        const float u1 = rtgiRadicalInverse(rayIndex * 2654435761u + pixelHash);
        const float3 Hlocal = rtgiSampleGGXVNDF(Ve, alpha, u0, u1);
        const float3 H = normalize(b1 * Hlocal.x + b2 * Hlocal.y + N * Hlocal.z);
        float3 primaryDir = 2.0f * dot(V, H) * H - V;
        // A VNDF sample that reflects below the tangent plane has BRDF value zero, so it contributes
        // zero and the path is skipped for this ray.
        const float nDotLRefl = dot(N, primaryDir);
        if (nDotLRefl <= 0.001f)
        {
            continue;
        }
        const float3 primaryWeight = rtSchlickFresnel(f0Refl, saturate(dot(V, H)))
            * rtSmithGGXG2OverG1(alpha, nDotVRefl, nDotLRefl);

        // Trace the reflection path with the exact same multi-bounce transport law and
        // shared hit lighting as rtgi_trace.slang so rough specular matches diffuse GI energy.
        float3 throughput = primaryWeight;
        float3 pathOrigin = baseOrigin;
        float3 pathNormal = N;
        float3 pathDir = primaryDir;
        uint vertexSeed = pixelHash + rayIndex * 2654435761u;
        bool arrivedSpecular = false;

        for (uint bounce = 0u; bounce < bounceCount; ++bounce)
        {
            float pathTMin = 0.0f;
            const float stepBias = bounce == 0u ? rtgiParams.params1.x : rtgiParams.params1.y;
            const float3 pathOriginBiased =
                rtTransportVisibilityOrigin(pathOrigin, pathNormal, pathDir, stepBias, pathTMin);
            const RTHitResult hitRes =
                rtTraceClosestHitRay(pathOriginBiased, pathDir, pathTMin, maxDistance);

            if (!hitRes.hit)
            {
                accumulated += throughput * rtgiSampleEnvironment(pathDir);
                if (bounce == 0u)
                {
                    distanceSum += maxDistance;
                }
                break;
            }

            const float3 hitPosition = pathOriginBiased + pathDir * hitRes.rayT;
            if (bounce == 0u)
            {
                distanceSum += hitRes.rayT;
            }

            const RTHit hit = fetchHit(hitRes, pathDir, bounce == 0u ? perceptualRoughness : 1.0f);
            // SHaRC stores L_out (direct + indirect): a cache hit replaces this vertex's shading,
            // so it must be queried before `shadeHitDirect` and before the albedo multiply.
            const float3 stepNormal = hit.normal;
            // The cache holds diffuse-trained L_out; a vertex reached by a specular continuation must
            // keep tracing (see rt_path_continuation.slang).
            if (bounce >= 1u && !arrivedSpecular)
            {
                float3 sharcRadiance;
                if (rtQuerySharcIrradiance(hitPosition, stepNormal, hitRes.rayT, sharcRadiance))
                {
                    accumulated += throughput * (1.0f / kRTGIPi) * sharcRadiance
                        * max(rtgiParams.params3.y, 1.0f);
                    break;
                }
            }

            accumulated += throughput * shadeHitDirect(
                hit, hitPosition, pathDir, vertexSeed, bounce + 1u >= bounceCount);

            const float3 stepAlbedo =
                max(hit.albedo, float3(0, 0, 0)) * (1.0f - saturate(hit.metallic));
            const float3 shadedThroughput = throughput * stepAlbedo;
            if (max(shadedThroughput.r, max(shadedThroughput.g, shadedThroughput.b)) < 0.01f)
            {
                break;
            }

            // Legacy voxel cache stores incoming irradiance E, so it composes with the shaded vertex.
            if (bounce >= 1u)
            {
                float3 cachedIrradiance;
                if (rtgiParams.params4.w >= 0.0f && rtgiParams.params3.w > 0.0f
                    && rtQueryRadianceCache(hitPosition, stepNormal, rtgiParams.params3.w, cachedIrradiance))
                {
                    accumulated += shadedThroughput * (1.0f / kRTGIPi) * cachedIrradiance;
                    break;
                }
            }

            if (bounce + 1u >= bounceCount)
            {
                // SHaRC hits already terminated above; only the legacy incoming-irradiance cache
                // can still contribute propagation here.
                float3 terminalPropagation = float3(0, 0, 0);
                float3 cachedTerminal;
                if (rtgiParams.params4.w >= 0.0f && rtgiParams.params3.w > 0.0f
                    && rtQueryRadianceCache(hitPosition, stepNormal, rtgiParams.params3.w, cachedTerminal))
                {
                    terminalPropagation = cachedTerminal;
                }
                const bool skyNeeActive = (uint(rtgiParams.params3.z + 0.5f) & kRTGIFlagSkyNee) != 0u;
                accumulated += shadedThroughput * rtTransportTerminal(
                    float3(1, 1, 1),
                    skyNeeActive ? float3(0, 0, 0) : rtgiSampleEnvironment(stepNormal),
                    terminalPropagation, rtgiParams.params3.y);
                break;
            }

            vertexSeed = rtgiHash(vertexSeed ^ 0x9E3779B9u);
            pathOrigin = hitPosition + stepNormal * max(rtgiParams.params1.y, 0.0f);
            pathNormal = stepNormal;
            const float2 contU = float2(frac(rtgiRadicalInverse(vertexSeed) + jitter),
                                        rtgiRadicalInverse(vertexSeed * 2246822519u));
            const RTContinuationSample cont = rtSamplePathContinuation(
                -pathDir, stepNormal, stepNormal, hit.albedo, hit.metallic, hit.roughness,
                contU, false);
            if (!cont.valid)
            {
                break;
            }
            throughput *= cont.weight;
            pathDir = cont.direction;
            arrivedSpecular = cont.specular;
        }
    }

    float3 radiance = accumulated / float(raysPerPixel);
    if (!all(isfinite(radiance)))
        radiance = float3(0, 0, 0);
    radiance = clamp(radiance, float3(0, 0, 0), float3(64, 64, 64));
    rtgiOut[dispatchThreadId.xy] =
        float4(radiance * max(rtgiParams.params0.z, 0.0f), max(distanceSum / float(raysPerPixel), 0.01f));
}