// rtgi_trace.slang — RTGI indirect-diffuse trace (inline RayQuery).
//
// For every shaded pixel it traces cosine-weighted hemisphere rays against the
// scene TLAS. Misses contribute environment radiance; hits are shaded by the
// shared rt_hit_shading module (shadowed sun + local lights + emissive + sky
// indirect). The cosine-weighted estimator is multiplied by PI so the output is
// true irradiance E; shader.light.slang consumes E * baseColor / PI.
//
// Compiled Slang -> HLSL (cs_6_5) -> DXC -> MSC inline RayQuery kernel. Root
// signature: SRV t0..t15, UAV u0..u3, sampler s0..s4, CBV b0 (see rt_hit_shading).

#include "rt_hit_shading.slang"
#include "rt_path_continuation.slang"
#include "rt_transport.slang"

[numthreads(8, 8, 1)]
void CS_TraceRTGI(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    const uint2 extent = uint2(rtgiParams.extentAndInvExtent.xy + 0.5f);
    if (dispatchThreadId.x >= extent.x || dispatchThreadId.y >= extent.y)
        return;

    const float2 uv = (float2(dispatchThreadId.xy) + 0.5f) * rtgiParams.extentAndInvExtent.zw;
    const float depth = sceneDepth.SampleLevel(linearSampler, uv, 0.0f).r;
    if (depth <= 0.0001f)
    {
        rtgiOut[dispatchThreadId.xy] = float4(0, 0, 0, 0);
        rtTelemetryAdd(kRTTelStageEarlyOut, 1u);
        return;
    }
    rtTelemetryAdd(kRTTelStageRecorded, 1u);
    rtTelemetryAdd(kRTTelTracedDiffuse, 1u);

    const float3 worldPos = rtgiReconstructWorldPosition(uv, depth);
    const float3 normal = rtgiDecodeNormalOct(gbufferPacked.SampleLevel(linearSampler, uv, 0.0f).rg);
    const float maxDistance = max(rtgiParams.params0.x, 0.05f);
    const uint raysPerPixel = max(uint(rtgiParams.params0.y), 1u);
    const uint frameIndex = uint(rtgiParams.params0.w);

    // Per-pixel/per-frame decorrelated seed for the hemisphere sequence.
    const uint pixelHash = rtgiHash(
        dispatchThreadId.x * 1973u + dispatchThreadId.y * 9277u + frameIndex * 26699u);
    const float jitter = rtgiRadicalInverse(pixelHash);

    const float3 radianceOffset = worldPos + normal * max(rtgiParams.params1.x, 0.0f);
    float3 accumulated = float3(0, 0, 0);
    float hitDistSum = 0.0f;

    for (uint rayIndex = 0; rayIndex < raysPerPixel; ++rayIndex)
    {
        const float u0 = frac(jitter + float(rayIndex) / float(raysPerPixel));
        const float u1 = rtgiRadicalInverse(rayIndex * 2654435761u + pixelHash);
        const float3 rayDir = rtgiCosineHemisphere(float2(u0, u1), normal);

        // Path trace: up to `bounceCount` vertices. Cosine sampling means each vertex
        // contributes albedo * L_in, so the running throughput is just the product of the
        // albedos along the path; a miss terminates the path with the sky radiance.
        const uint bounceCount = max(uint(rtgiParams.params1.w + 0.5f), 1u);
        float3 throughput = float3(1, 1, 1);
        float3 pathOrigin = radianceOffset;
        float3 pathNormal = normal;
        float3 pathDir = rayDir;
        uint vertexSeed = pixelHash + rayIndex * 2654435761u;

        for (uint bounce = 0u; bounce < bounceCount; ++bounce)
        {
            // Slope-scaled guard band from the transport law: a purely normal offset re-hits the
            // emitting surface at grazing angles, truncating the path at every vertex. The furnace
            // test cannot see this (a uniform field integrates to the same value for any topology),
            // which is why it passed while the interior stayed dark.
            float pathTMin = 0.0f;
            const float3 pathOriginBiased =
                rtTransportVisibilityOrigin(pathOrigin, pathNormal, pathDir, rtgiParams.params1.x, pathTMin);
            const RTHitResult stepRes =
                rtTraceClosestHitRay(pathOriginBiased, pathDir, pathTMin, maxDistance);
            if (!stepRes.hit)
            {
                accumulated += throughput * rtgiSampleEnvironment(pathDir);
                if (bounce == 0u)
                {
                    hitDistSum += maxDistance;
                }
                break;
            }

            const float3 stepPos = pathOriginBiased + pathDir * stepRes.rayT;
            if (bounce == 0u)
            {
                hitDistSum += stepRes.rayT;
            }

            const RTHit stepHit = fetchHit(stepRes, pathDir, bounce == 0u ? 0.0f : 0.5f);
            // SHaRC stores the voxel's outgoing radiance L_out (direct + indirect), so a cache hit
            // must *replace* this vertex's shading. Query before shading: otherwise the vertex
            // direct term is counted twice and the cached value is scaled by one extra albedo,
            // which measured as a 5-11 pp over-brightening against the reference.
            const float3 stepNormal = stepHit.normal;
            if (bounce >= 1u)
            {
                float3 sharcRadiance;
                if (rtQuerySharcIrradiance(stepPos, stepNormal, stepRes.rayT, sharcRadiance))
                {
                    // Multi-scatter compensation must apply to the cached term too: the cache stands
                    // in for the terminal bounce, and the cache-off path multiplies its terminal by
                    // `rtgiMultiBounceIntensity`, which measured as ~11 pp of the dark-region gap.
                    accumulated += throughput * (1.0f / kRTGIPi) * sharcRadiance
                        * max(rtgiParams.params3.y, 1.0f);
                    break;
                }
            }

            accumulated += throughput * shadeHitDirect(
                stepHit, stepPos, pathDir, vertexSeed, bounce + 1u >= bounceCount);

            // The Lambertian throughput factor is kept separate from `throughput` until the path is
            // either continued (where rtSamplePathContinuation supplies the full f*cos/pdf weight) or
            // terminated (where the transport law expects the albedo chain folded in).
            const float3 stepAlbedo =
                max(stepHit.albedo, float3(0, 0, 0)) * (1.0f - saturate(stepHit.metallic));
            const float3 shadedThroughput = throughput * stepAlbedo;
            if (max(shadedThroughput.r, max(shadedThroughput.g, shadedThroughput.b)) < 0.01f)
            {
                break;
            }

            // The legacy voxel cache stores *incoming* irradiance E, so it composes with the
            // already-shaded vertex and needs the albedo-multiplied throughput.
            if (bounce >= 1u)
            {
                float3 cachedIrradiance;
                if (rtgiParams.params4.w >= 0.0f && rtgiParams.params3.w > 0.0f
                    && rtQueryRadianceCache(stepPos, stepNormal, rtgiParams.params3.w, cachedIrradiance))
                {
                    accumulated += shadedThroughput * (1.0f / kRTGIPi) * cachedIrradiance;
                    break;
                }
            }
            // Terminal vertex: closing the path with the analytic albedo * sky(N) keeps the
            // estimator energy-conserving in closed environments. Without it every path that
            // ends on a surface would contribute nothing (the white-furnace hit test lost
            // 80% of its expected irradiance at 2 vertices).
            if (bounce + 1u >= bounceCount)
            {
                // Terminal vertex, routed through the single transport law instead of a bare
                // direction-only environment lookup. The bare lookup ignored the propagation volume
                // (so an enclosed interior could never receive energy from nearby lit geometry) and
                // ignored energy compensation, which is why MGIP_RTGI_ENERGY measured as inert.
                // `throughput` already carries the albedo chain, so albedo stays 1 here.
                // A SHaRC hit already broke out above; only the legacy *incoming* irradiance
                // cache can still contribute propagation here.
                float3 terminalPropagation = float3(0, 0, 0);
                float3 cachedTerminal;
                if (rtgiParams.params4.w >= 0.0f && rtgiParams.params3.w > 0.0f
                    && rtQueryRadianceCache(stepPos, stepNormal, rtgiParams.params3.w, cachedTerminal))
                {
                    terminalPropagation = cachedTerminal;
                }
                // The environment is already sampled at every vertex by sky NEE (flag 32), so the
                // terminal only contributes the propagation irradiance; otherwise the env term would
                // be counted twice.
                const bool skyNeeActive = (uint(rtgiParams.params3.z) & 32u) != 0u;
                accumulated += shadedThroughput * rtTransportTerminal(
                    float3(1, 1, 1),
                    skyNeeActive ? float3(0, 0, 0) : rtgiSampleEnvironment(stepNormal),
                    terminalPropagation, rtgiParams.params3.y);
                break;
            }

            // Cosine continuation only. This kernel accumulates the diffuse *irradiance* signal
            // (E = PI * mean(Lo)), and the lighting pass multiplies that by albedo/PI; a specular
            // BRDF term injected here would be attenuated by the diffuse albedo a second time and
            // measured as -3 pp of near-black. A vertex whose diffuse albedo is ~0 (metal) therefore
            // ends its diffuse contribution here, which is correct: its specular energy belongs to
            // the reflection signal produced by rt_reflection_trace / intro_indirect_pt.
            vertexSeed = rtgiHash(vertexSeed ^ 0x9E3779B9u);
            pathOrigin = stepPos + stepNormal * max(rtgiParams.params1.y, 0.0f);
            pathNormal = stepNormal;
            throughput = shadedThroughput;
            pathDir = rtgiCosineHemisphere(
                float2(frac(rtgiRadicalInverse(vertexSeed) + jitter),
                       rtgiRadicalInverse(vertexSeed * 2246822519u)),
                stepNormal);
        }
    }

    // Cosine-weighted sampling pdf = cos/PI, so the irradiance estimator is
    // E = PI * mean(Lo). Misses contribute environment radiance directly.
    float3 irradiance = accumulated * (kRTGIPi / float(raysPerPixel));
    // Guard against NaN/inf from degenerate directions; the tone mapper would turn
    // those into pure black and hide the whole indirect term.
    if (!all(isfinite(irradiance)))
        irradiance = float3(0.0f, 0.0f, 0.0f);
    irradiance = clamp(irradiance, float3(0.0f, 0.0f, 0.0f), float3(64.0f, 64.0f, 64.0f));
    const float avgHitDist = max(hitDistSum / float(raysPerPixel), 0.01f);

    // Sun diagnostic (flag 64): R = saturate(dot(N, sunDir)), G = sun visibility at the primary
    // surface. Distinguishes a wrong normal from an over-occluding visibility ray without touching
    // the shading path.
    if ((uint(rtgiParams.params3.z) & 64u) != 0u)
    {
        const float3 sunDir = normalize(rtgiParams.sunDirection.xyz);
        const float ndl = saturate(dot(normal, sunDir));
        float diagTMin = 0.0f;
        const float diagDist = max(length(worldPos - rtgiParams.cameraPosition.xyz), 0.0f);
        const float diagBias = rtgiParams.params1.x * (1.0f + diagDist * 0.50f);
        const float3 diagOrigin =
            rtTransportVisibilityOrigin(worldPos, normal, sunDir, diagBias, diagTMin);
        const float vis = rtTraceVisibilityRay(diagOrigin, sunDir, diagTMin, 1e4f) ? 1.0f : 0.0f;
        // .b = saturate(dot(N, -sunDir)): if this is large exactly where .r is small, the shading
        // normal is flipped rather than the occlusion being wrong.
        const float ndlFlipped = saturate(dot(normal, -sunDir));
        // .b = world-space normal .y so a "floor vs wall" mix-up is directly visible.
        rtgiOut[dispatchThreadId.xy] = float4(ndl, vis, normal.y * 0.5f + 0.5f, 1.0f);
        return;
    }

    // Insert this pixel's reconstructed primary-surface irradiance into the world-space cache
    // for the next frame. Entries are keyed by a hashed grid cell around the primary hit; the
    // last writer per cell wins, which is fine because the value is already temporally
    // denoised upstream and readers only need a smooth low-frequency estimate.
    if (rtgiParams.params3.z > 0.0f)
    {
        float3 cellBase;
        const uint cellIndex = rtCacheCellIndex(worldPos, rtgiParams.params3.z, cellBase);
        const uint base = cellIndex * 4u;
        radianceCacheWrite[base + 0u] = float4(cellBase, rtgiParams.params3.z);
        radianceCacheWrite[base + 1u] = float4(normal, rtgiParams.params4.w);
        radianceCacheWrite[base + 2u] = float4(irradiance, 1.0f);
        radianceCacheWrite[base + 3u] = float4(0, 0, 0, 0);
    }
    // Keep alpha = 1.0 during furnace override (params4.y == 0) so surface readback stays exact.
    const float outAlpha = (rtgiParams.params4.y > 0.5f) ? avgHitDist : 1.0f;
    rtgiOut[dispatchThreadId.xy] =
        float4(irradiance * max(rtgiParams.params0.z, 0.0f), outAlpha);
}