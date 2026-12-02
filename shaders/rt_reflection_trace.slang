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
#include "rt_transport.slang"

// Sampling the visible normals of an isotropic GGX distribution (Heitz 2018,
// "Sampling the GGX Distribution of Visible Normals"). Ve is the view direction
// in the local hemisphere frame (macroscopic normal = +z), alpha the GGX width.
float3 rtgiSampleGGXVNDF(float3 Ve, float alpha, float u1, float u2)
{
    // Transform view direction to the hemisphere configuration.
    float3 Vh = normalize(float3(alpha * Ve.x, alpha * Ve.y, Ve.z));
    // Orthonormal basis around Vh.
    float lensq = Vh.x * Vh.x + Vh.y * Vh.y;
    float3 T1 = lensq > 0.0f ? float3(-Vh.y, Vh.x, 0.0f) * rsqrt(lensq) : float3(1, 0, 0);
    float3 T2 = cross(Vh, T1);
    // Parameterization of the projected area of the hemisphere.
    float r = sqrt(u1);
    float phi = kRTGITwoPi * u2;
    float t1 = r * cos(phi);
    float t2 = r * sin(phi);
    float s = 0.5f * (1.0f + Vh.z);
    t2 = (1.0f - s) * sqrt(max(0.0f, 1.0f - t1 * t1)) + s * t2;
    // Reproject onto the hemisphere and transform back to the ellipsoid config.
    float3 Nh = t1 * T1 + t2 * T2 + sqrt(max(0.0f, 1.0f - t1 * t1 - t2 * t2)) * Vh;
    return normalize(float3(alpha * Nh.x, alpha * Nh.y, max(0.0f, Nh.z)));
}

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
        // High-roughness VNDF samples can reflect below the macroscopic tangent plane;
        // clamp back to a valid upper-hemisphere sample instead of self-hitting the floor.
        if (dot(primaryDir, N) <= 0.001f)
        {
            primaryDir = rtgiCosineHemisphere(float2(u0, u1), N);
        }

        // Trace the reflection path with the exact same multi-bounce transport law and
        // shared hit lighting as rtgi_trace.slang so rough specular matches diffuse GI energy.
        float3 throughput = float3(1, 1, 1);
        float3 pathOrigin = baseOrigin;
        float3 pathNormal = N;
        float3 pathDir = primaryDir;
        uint vertexSeed = pixelHash + rayIndex * 2654435761u;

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

            const float3 hitPosition = pathOrigin + pathDir * hitRes.rayT;
            if (bounce == 0u)
            {
                distanceSum += hitRes.rayT;
            }

            const RTHit hit = fetchHit(hitRes, pathDir, bounce == 0u ? perceptualRoughness : 1.0f);
            // SHaRC stores L_out (direct + indirect): a cache hit replaces this vertex's shading,
            // so it must be queried before `shadeHitDirect` and before the albedo multiply.
            const float3 stepNormal = hit.normal;
            if (bounce >= 1u)
            {
                float3 sharcRadiance;
                if (rtQuerySharcIrradiance(hitPosition, stepNormal, hitRes.rayT, sharcRadiance))
                {
                    accumulated += throughput * (1.0f / kRTGIPi) * sharcRadiance;
                    break;
                }
            }

            accumulated += throughput * shadeHitDirect(hit, hitPosition, pathDir, vertexSeed);

            const float3 stepAlbedo = max(hit.albedo, float3(0, 0, 0));
            throughput *= stepAlbedo;
            if (max(throughput.r, max(throughput.g, throughput.b)) < 0.01f)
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
                    accumulated += throughput * (1.0f / kRTGIPi) * cachedIrradiance;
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
                accumulated += throughput * rtTransportTerminal(
                    float3(1, 1, 1),
                    skyNeeActive ? float3(0, 0, 0) : rtgiSampleEnvironment(stepNormal),
                    terminalPropagation, rtgiParams.params3.y);
                break;
            }

            vertexSeed = rtgiHash(vertexSeed ^ 0x9E3779B9u);
            pathOrigin = hitPosition + stepNormal * max(rtgiParams.params1.y, 0.0f);
            pathNormal = stepNormal;
            pathDir = rtgiCosineHemisphere(
                float2(frac(rtgiRadicalInverse(vertexSeed) + jitter),
                       rtgiRadicalInverse(vertexSeed * 2246822519u)),
                stepNormal);
        }
    }

    float3 radiance = accumulated / float(raysPerPixel);
    if (!all(isfinite(radiance)))
        radiance = float3(0, 0, 0);
    radiance = clamp(radiance, float3(0, 0, 0), float3(64, 64, 64));
    rtgiOut[dispatchThreadId.xy] =
        float4(radiance * max(rtgiParams.params0.z, 0.0f), max(distanceSum / float(raysPerPixel), 0.01f));
}