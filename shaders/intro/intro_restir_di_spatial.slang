// intro_restir_di_spatial.slang - Step 8 ReSTIR DI unbiased spatial reuse (feature 002, T031).
//
// Contract: specs/002-rtxpt-hybrid-pipeline/contracts/intro-direct-restir.md (FR-010, C-DI-1/2)
//
// Reads post-temporal reservoirs (`u2`, written by CS_ReSTIRDIReuse) and performs defensive
// pairwise MIS spatial resampling (Bitterli 2022, Alg. 1) across `K` geometric neighbours
// within `spatialRadiusPx` (params2.z = K, params2.w = radius), then casts one final
// visibility ray for the winning local light plus the directional sun NEE shadow ray and
// writes demodulated diffuse (`u0`) and GGX specular (`u1`).
//
// Pairwise MIS identity (exact partition of unity for any sample x and confidences c_0, c_i):
//   m_i(x) = (c_i * p_i(x)) / (s * c_i * p_i(x) + c_0 * p_0(x))
//   m_0(x) = (1 / s) * sum_{i=1..s} [ (c_0 * p_0(x)) / (s * c_i * p_i(x) + c_0 * p_0(x)) ]
//   => m_0(x) + sum_{i=1..s} m_i(x) == 1.0 identically, so W_out = sum(w_ris) / p_0(y_out).
//
// MSC root signature: SRV 528, UAV 4 (u0/u1 direct outputs, u2 temporal reservoirs read-only,
// u3 unused/scratch binding to share the ReSTIR UAV layout), SMP 2, CBV b0.

#include "../rt_direct_light.slang"

struct DirectReservoir
{
    uint4  meta;    // x = lightIndex, y = M, z = asuint(W), w = asuint(p_hat)
    float4 surface; // xyz = worldPos, w = reserved
    float4 normal;  // xyz = shading normal, w = reserved
};

[[vk::binding(2, 1)]] RWStructuredBuffer<DirectReservoir> spatialInReservoirs DEMO_REGISTER(u2);
[[vk::binding(3, 1)]] RWStructuredBuffer<DirectReservoir> spatialUnusedReservoirs DEMO_REGISTER(u3);

static const uint kSpatialInvalidLight = 0xFFFFFFFFu;
static const uint kMaxSpatialNeighbors = 8u;

float evalLocalTargetPdf(uint lightIdx, uint pointCount,
                         float3 worldPos, float3 N, float3 V,
                         float3 baseColor, float3 F0, float3 kD, float roughness)
{
    const LightData light = (lightIdx < pointCount)
        ? pointLightBuffer[lightIdx]
        : spotLightBuffer[lightIdx - pointCount];
    float3 dDiff, dSpec, L;
    float dist;
    evalLocalLightUnshadowed(light, worldPos, N, V, F0, roughness, dDiff, dSpec, L, dist);
    const float3 approxTotal = kD * baseColor * dDiff + dSpec;
    return dot(approxTotal, float3(0.2126f, 0.7152f, 0.0722f));
}

[numthreads(8, 8, 1)]
void CS_ReSTIRDISpatial(uint3 tid : SV_DispatchThreadID)
{
    const uint2 extent = uint2(directParams.extentAndInvExtent.xy);
    if (tid.x >= extent.x || tid.y >= extent.y)
        return;

    const float2 uv = (float2(tid.xy) + 0.5f) * directParams.extentAndInvExtent.zw;
    uint fullW = extent.x, fullH = extent.y;
    sceneDepth.GetDimensions(fullW, fullH);
    const int2 fullCoord = clamp(int2(uv * float2(fullW, fullH)), int2(0, 0),
                                 int2(fullW - 1u, fullH - 1u));
    const uint reservoirIndex = tid.y * extent.x + tid.x;

    const float depth = sceneDepth.Load(int3(fullCoord, 0));
    if (depth <= 0.0001f)
    {
        directDiffuseOut[tid.xy] = float4(0, 0, 0, 1);
        directSpecularOut[tid.xy] = float4(0, 0, 0, 1);
        return;
    }

    const float4 gb0 = gbuffer0.Load(int3(fullCoord, 0));
    const float4 gb1 = gbuffer1.Load(int3(fullCoord, 0));
    const float3 baseColor = saturate(gb0.rgb);
    const float roughness = clamp(gb0.a, 0.045f, 1.0f);
    const float metallic = saturate(gb1.b);
    const float3 N = directDecodeNormalOct(gb1.rg);
    const float3 worldPos = directReconstructWorld(uv, depth);
    const float3 V = normalize(directParams.cameraPosition.xyz - worldPos);
    const float3 F0 = lerp(float3(0.04f, 0.04f, 0.04f), baseColor, metallic);
    const float3 kD = (1.0f - F0) * (1.0f - metallic);

    const float camDist = length(directParams.cameraPosition.xyz - worldPos);
    const float normalBias = max(directParams.params1.x, 0.005f) * (1.0f + camDist * 0.002f);
    const float3 rayOrigin = worldPos + N * normalBias;

    const uint frameIndex = uint(directParams.params0.x);
    uint rng = directHash(tid.x * 3571u + tid.y * 7919u + frameIndex * 40507u + 137u);

    const uint pointCount = uint(directParams.params0.y);
    const uint spotCount = uint(directParams.params0.z);
    const uint totalLocal = pointCount + spotCount;

    // ---- 1. Canonical (post-temporal) reservoir ----
    const DirectReservoir canonical = spatialInReservoirs[reservoirIndex];
    const uint  cLight  = canonical.meta.x;
    const uint  cM      = canonical.meta.y;
    const float cW      = asfloat(canonical.meta.z);
    const float cTarget = asfloat(canonical.meta.w);
    const bool  cValid  = (totalLocal > 0u) && (cLight != kSpatialInvalidLight)
        && (cLight < totalLocal) && isfinite(cW) && (cW > 0.0f) && isfinite(cTarget) && (cTarget > 1e-6f);

    uint  outLight  = kSpatialInvalidLight;
    float outTarget = 0.0f;
    float outW      = 0.0f;

    if (totalLocal > 0u)
    {
        const uint requestedNeighbors = clamp(uint(directParams.params2.z + 0.5f), 0u, kMaxSpatialNeighbors);
        const float radiusPx = clamp(directParams.params2.w, 2.0f, 48.0f);
        const float planeTol = 0.02f + 0.015f * camDist;
        const float distTol = 0.15f * max(camDist, 1.0f);

        // Gather geometrically valid neighbours first so the defensive pairwise MIS factor `s`
        // equals the exact count of valid neighbours entering the combination.
        int2 validCoords[kMaxSpatialNeighbors];
        uint validCount = 0u;

        if (requestedNeighbors > 0u)
        {
            const float baseAngle = directRand(rng) * kDirectTwoPi;
            const float goldenAngle = 2.39996323f;
            for (uint k = 0u; k < requestedNeighbors; ++k)
            {
                const float r = sqrt((float(k) + directRand(rng)) / float(requestedNeighbors)) * radiusPx;
                const float theta = baseAngle + float(k) * goldenAngle;
                const int2 offset = int2(round(float2(cos(theta), sin(theta)) * r));
                if (offset.x == 0 && offset.y == 0)
                    continue;
                const int2 nc = int2(tid.xy) + offset;
                if (nc.x < 0 || nc.y < 0 || nc.x >= int(extent.x) || nc.y >= int(extent.y))
                    continue;

                const DirectReservoir nr = spatialInReservoirs[uint(nc.y) * extent.x + uint(nc.x)];
                if (nr.meta.y == 0u)
                    continue;
                const float3 nPos = nr.surface.xyz;
                const float3 nNorm = nr.normal.xyz;
                const float nNormLenSq = dot(nNorm, nNorm);
                if (nNormLenSq < 0.25f)
                    continue;
                const float3 nN = nNorm * rsqrt(nNormLenSq);
                const float3 delta = nPos - worldPos;
                const float planeErr = abs(dot(delta, N));
                const float worldErr = length(delta);
                if (planeErr <= planeTol && worldErr <= distTol && dot(nN, N) > 0.90f)
                {
                    validCoords[validCount++] = nc;
                }
            }
        }

        if (validCount == 0u)
        {
            if (cValid)
            {
                outLight = cLight;
                outTarget = cTarget;
                outW = cW;
            }
        }
        else
        {
            const float c0 = float(max(cM, 1u));
            const float sF = float(validCount);
            float wSum = 0.0f;
            float m0Acc = 0.0f;

            for (uint i = 0u; i < validCount; ++i)
            {
                const int2 nc = validCoords[i];
                const DirectReservoir nr = spatialInReservoirs[uint(nc.y) * extent.x + uint(nc.x)];
                const float ci = float(nr.meta.y);
                const uint  nLight  = nr.meta.x;
                const float nW      = asfloat(nr.meta.z);
                const float nTarget = asfloat(nr.meta.w);

                // Neighbour i -> canonical c contribution.
                if (nLight != kSpatialInvalidLight && nLight < totalLocal
                    && isfinite(nW) && nW > 0.0f && isfinite(nTarget) && nTarget > 1e-6f)
                {
                    const float p0AtYi = evalLocalTargetPdf(nLight, pointCount, worldPos, N, V,
                                                            baseColor, F0, kD, roughness);
                    if (p0AtYi > 1e-6f)
                    {
                        const float num = ci * nTarget;
                        const float den = max(sF * num + c0 * p0AtYi, 1e-12f);
                        const float mi = num / den;
                        const float wRis = mi * p0AtYi * nW;
                        if (isfinite(wRis) && wRis > 0.0f)
                        {
                            wSum += wRis;
                            if (directRand(rng) * wSum < wRis)
                            {
                                outLight = nLight;
                                outTarget = p0AtYi;
                            }
                        }
                    }
                }

                // Canonical c MIS weight contribution against neighbour i's surface.
                if (cValid)
                {
                    const float2 nUv = (float2(nc) + 0.5f) * directParams.extentAndInvExtent.zw;
                    const int2 nFull = clamp(int2(nUv * float2(fullW, fullH)), int2(0, 0),
                                             int2(fullW - 1u, fullH - 1u));
                    const float4 nGb0 = gbuffer0.Load(int3(nFull, 0));
                    const float4 nGb1 = gbuffer1.Load(int3(nFull, 0));
                    const float3 nBase = saturate(nGb0.rgb);
                    const float nRough = clamp(nGb0.a, 0.045f, 1.0f);
                    const float nMetal = saturate(nGb1.b);
                    const float3 nN = normalize(nr.normal.xyz);
                    const float3 nPos = nr.surface.xyz;
                    const float3 nV = normalize(directParams.cameraPosition.xyz - nPos);
                    const float3 nF0 = lerp(float3(0.04f, 0.04f, 0.04f), nBase, nMetal);
                    const float3 nKD = (1.0f - nF0) * (1.0f - nMetal);
                    const float piAtY0 = evalLocalTargetPdf(cLight, pointCount, nPos, nN, nV,
                                                            nBase, nF0, nKD, nRough);
                    const float num0 = c0 * cTarget;
                    const float den0 = max(sF * ci * piAtY0 + num0, 1e-12f);
                    m0Acc += num0 / den0;
                }
            }

            // Canonical reservoir c contribution.
            if (cValid)
            {
                const float m0 = m0Acc / sF;
                const float wRis0 = m0 * cTarget * cW;
                if (isfinite(wRis0) && wRis0 > 0.0f)
                {
                    wSum += wRis0;
                    if (directRand(rng) * wSum < wRis0)
                    {
                        outLight = cLight;
                        outTarget = cTarget;
                    }
                }
            }

            if (outLight != kSpatialInvalidLight && outTarget > 1e-6f && wSum > 0.0f)
            {
                outW = wSum / outTarget;
                if (!isfinite(outW) || outW < 0.0f)
                {
                    outW = 0.0f;
                    outLight = kSpatialInvalidLight;
                }
            }
        }
    }

    // ---- 2. Final shading: 1 visibility ray for the surviving local light ----
    float3 totalDemodDiffuse = float3(0, 0, 0);
    float3 totalSpecular = float3(0, 0, 0);
    float occluderHitDist = 0.0f;

    if (outLight != kSpatialInvalidLight && outLight < totalLocal && outW > 0.0f)
    {
        const LightData light = (outLight < pointCount)
            ? pointLightBuffer[outLight]
            : spotLightBuffer[outLight - pointCount];
        float3 dDiff, dSpec, L;
        float dist;
        evalLocalLightUnshadowed(light, worldPos, N, V, F0, roughness, dDiff, dSpec, L, dist);
        if (dist > 0.0f)
        {
            const float slopeBias = normalBias / max(dot(N, L), 0.15f);
            const float3 localOrigin = rayOrigin + L * slopeBias;
            if (directTraceVisibility(localOrigin, L, slopeBias, max(dist - 0.02f, 0.0f)))
            {
                totalDemodDiffuse += dDiff * outW;
                totalSpecular += dSpec * outW;
            }
        }
    }

    // ---- 3. Directional Sun (direct NEE shadow ray, identical to Step 4/7) ----
    {
        const float sunIntensity = directParams.sunDirection.w;
        if (sunIntensity > 0.0f)
        {
            const float3 sunDir = normalize(directParams.sunDirection.xyz);
            const float sunRadius = directParams.sunColorAndRadius.w;
            const float3 sunRadiance = directParams.sunColorAndRadius.rgb * sunIntensity;
            const uint sunSamples = clamp(uint(directParams.params1.w), 1u, 4u);
            float hitDistSum = 0.0f;
            uint hitCount = 0u;
            float3 diffSum = float3(0, 0, 0);
            float3 specSum = float3(0, 0, 0);
            for (uint s = 0u; s < sunSamples; ++s)
            {
                const float2 u = float2(directRand(rng), directRand(rng));
                const float3 L = sampleSunConeDirection(sunDir, sunRadius, u);
                const float NdotL = saturate(dot(N, L));
                if (NdotL > 0.0f)
                {
                    float hitT = 0.0f;
                    const float slopeBias = normalBias / max(dot(N, L), 0.15f);
                    const float3 sunOrigin = rayOrigin + L * slopeBias;
                    if (directTraceSunShadow(sunOrigin, L, slopeBias, 1e4f, hitT))
                    {
                        diffSum += sunRadiance * (NdotL / kDirectPi);
                        specSum += sunRadiance
                            * evalGGXSpecular(N, V, L, F0, roughness, sunRadius) * NdotL;
                    }
                    else
                    {
                        hitDistSum += hitT;
                        hitCount += 1u;
                    }
                }
            }
            const float invS = 1.0f / float(sunSamples);
            if (hitCount > 0u)
                occluderHitDist = hitDistSum / float(hitCount);
            totalDemodDiffuse += diffSum * invS;
            totalSpecular += specSum * invS;
        }
    }

    if (!all(isfinite(totalDemodDiffuse)))
        totalDemodDiffuse = float3(0, 0, 0);
    if (!all(isfinite(totalSpecular)))
        totalSpecular = float3(0, 0, 0);
    if (!isfinite(occluderHitDist))
        occluderHitDist = 0.0f;

    directDiffuseOut[tid.xy] = float4(clamp(max(totalDemodDiffuse, float3(0, 0, 0)),
                                            float3(0, 0, 0), float3(1024, 1024, 1024)),
                                      occluderHitDist);
    directSpecularOut[tid.xy] = float4(clamp(max(totalSpecular, float3(0, 0, 0)),
                                             float3(0, 0, 0), float3(1024, 1024, 1024)),
                                       occluderHitDist);
}
