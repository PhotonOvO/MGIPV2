// intro_restir_di.slang - Step 8 ReSTIR DI temporal reuse (feature 002, T031).
//
// Contract: specs/002-rtxpt-hybrid-pipeline/contracts/intro-direct-restir.md (FR-010)
//
// Implements unbiased temporal ReSTIR DI (Bitterli et al. 2020, Algorithm 4) over local
// point/spot lights with ping-pong reservoir buffers (`u2` prev read, `u3` curr write)
// so camera motion is 100 % race-free:
//   1. Initial RIS in registers (`M = clamp(params0.w, 1, min(totalLocal, 8))` candidates).
//   2. World-position reprojection + surface/normal disocclusion test against `prevReservoirs`.
//   3. Exact RIS combination using `w_cur = curWSum` and `w_hist = p_hat_cur(y_hist) * W_hist * m_hist`,
//      always keeping deterministic candidate counts `m_cur = M` and `m_hist = min(h.M, maxFrames * M)`
//      even for zero-weight reservoirs (prevents survivorship bias when lights are out of range).
//   4. Single visibility ray shading the surviving sample with `W_out = (totalW / mSum) / p_hat_cur(y_out)`.
//   5. Sun remains a direct NEE shadow ray (ReSTIR only resamples the local-light list).
//
// Reservoir layout (48 B, three 16-byte rows so MSL/HLSL/SPIR-V agree on stride):
//   meta    : x = lightIndex (0xFFFFFFFF = empty), y = M (candidates), z = asuint(W), w = asuint(p_hat)
//   surface : xyz = world position, w = reserved
//   normal  : xyz = shading normal, w = reserved
//
// MSC root signature: SRV 528, UAV 4 (u0/u1 direct outputs, u2 prev reservoirs, u3 curr reservoirs),
// SMP 2, CBV b0.

#include "../rt_direct_light.slang"

struct DirectReservoir
{
    uint4  meta;
    float4 surface;
    float4 normal;
};

[[vk::binding(2, 1)]] RWStructuredBuffer<DirectReservoir> prevReservoirs DEMO_REGISTER(u2);
[[vk::binding(3, 1)]] RWStructuredBuffer<DirectReservoir> currReservoirs DEMO_REGISTER(u3);

static const uint kReservoirInvalidLight = 0xFFFFFFFFu;

[numthreads(8, 8, 1)]
void CS_ReSTIRDIReuse(uint3 tid : SV_DispatchThreadID)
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
        DirectReservoir empty;
        empty.meta = uint4(kReservoirInvalidLight, 0u, 0u, 0u);
        empty.surface = float4(0, 0, 0, 0);
        empty.normal = float4(0, 0, 0, 0);
        currReservoirs[reservoirIndex] = empty;
        return;
    }

    const float4 gb0 = gbuffer0.Load(int3(fullCoord, 0));
    const float4 gb1 = gbuffer1.Load(int3(fullCoord, 0));
    const float3 baseColor = saturate(gb0.rgb);
    const float roughness = clamp(gb0.a, 0.045f, 1.0f);
    const float metallic = saturate(gb1.b);
    const float3 N = directDecodeNormalOct(gb1.rg);
    const float2 surfaceUv = (float2(fullCoord) + 0.5f) / float2(fullW, fullH);
    const float3 worldPos = directReconstructWorld(surfaceUv, depth);
    const float3 V = normalize(directParams.cameraPosition.xyz - worldPos);
    const float3 F0 = lerp(float3(0.04f, 0.04f, 0.04f), baseColor, metallic);
    const float3 kD = (1.0f - F0) * (1.0f - metallic);

    const float camDist = length(directParams.cameraPosition.xyz - worldPos);
    const float normalBias = max(directParams.params1.x, 0.005f) * (1.0f + camDist * 0.002f);
    const float3 rayOrigin = worldPos + N * normalBias;

    const uint frameIndex = uint(directParams.params0.x);
    uint rng = directHash(tid.x * 1973u + tid.y * 9277u + frameIndex * 26699u + 91u);

    const uint pointCount = uint(directParams.params0.y);
    const uint spotCount = uint(directParams.params0.z);
    const uint totalLocal = pointCount + spotCount;
    const uint maxTemporalFrames = max(min(uint(directParams.params2.y + 0.5f), 32u), 1u);

    // ---- 1. Initial RIS reservoir (no visibility ray yet) ----
    uint  curLight  = kReservoirInvalidLight;
    uint  curM      = 0u;
    float curWSum   = 0.0f;
    float curTarget = 0.0f;

    if (totalLocal > 0u)
    {
        const uint M = clamp(uint(directParams.params0.w), 1u, min(totalLocal, 8u));
        const float proposalScale = (totalLocal <= M) ? float(M) : float(totalLocal);
        curM = M; // Deterministic: counts all M candidates even if every candidate has targetPdf == 0.
        for (uint c = 0u; c < M; ++c)
        {
            rng = directHash(rng + c * 2654435761u);
            const uint idx = (totalLocal <= M) ? c : (rng % totalLocal);
            const LightData light = (idx < pointCount)
                ? pointLightBuffer[idx]
                : spotLightBuffer[idx - pointCount];

            float3 dDiff, dSpec, L;
            float dist;
            evalLocalLightUnshadowed(light, worldPos, N, V, F0, roughness, dDiff, dSpec, L, dist);
            const float3 approxTotal = kD * baseColor * dDiff + dSpec;
            const float targetPdf = dot(approxTotal, float3(0.2126f, 0.7152f, 0.0722f));
            if (targetPdf <= 1e-6f)
                continue;

            const float w = targetPdf * proposalScale;
            curWSum += w;
            if (directRand(rng) * curWSum < w)
            {
                curLight = idx;
                curTarget = targetPdf;
            }
        }
    }

    // ---- 2. Temporal reprojection & disocclusion ----
    uint  histLight  = kReservoirInvalidLight;
    uint  histM      = 0u;
    float histTarget = 0.0f;
    float histWeight = 0.0f; // w_hist = p_hat_cur(y_hist) * W_hist * m_hist

    const uint maxCombinedM = max(curM * maxTemporalFrames, 1u);

    if (totalLocal > 0u)
    {
        const float4 prevClip = mul(directParams.prevViewProjection, float4(worldPos, 1.0f));
        if (prevClip.w > 1e-4f)
        {
            float2 prevNdc = prevClip.xy / prevClip.w;
#if DEMO_FRAMEBUFFER_Y_FLIP
            prevNdc.y = -prevNdc.y;
#endif
            const float2 prevUv = prevNdc * 0.5f + 0.5f;
            if (all(prevUv >= float2(0.0f, 0.0f)) && all(prevUv <= float2(1.0f, 1.0f)))
            {
                const int2 prevCoord = clamp(int2(prevUv * float2(extent)),
                                             int2(0, 0), int2(extent - 1u));
                const DirectReservoir h = prevReservoirs[prevCoord.y * extent.x + prevCoord.x];
                const uint hRawM = h.meta.y;
                const float surfaceTol = 0.02f + 0.02f * camDist;
                const bool surfaceMatch = (hRawM > 0u)
                    && (length(h.surface.xyz - worldPos) <= surfaceTol)
                    && (dot(normalize(h.normal.xyz), N) > 0.9f);
                if (surfaceMatch)
                {
                    // Clamp history sample count BEFORE combining; keep histM even when W_hist == 0
                    // so empty previous frames still dilute non-empty current frames (unbiased).
                    histM = min(hRawM, maxCombinedM);
                    const uint hLight = h.meta.x;
                    const float hW = asfloat(h.meta.z);
                    if (hLight != kReservoirInvalidLight && hLight < totalLocal
                        && isfinite(hW) && hW > 0.0f)
                    {
                        const LightData light = (hLight < pointCount)
                            ? pointLightBuffer[hLight]
                            : spotLightBuffer[hLight - pointCount];
                        float3 dDiff, dSpec, L;
                        float dist;
                        evalLocalLightUnshadowed(light, worldPos, N, V, F0, roughness,
                                                 dDiff, dSpec, L, dist);
                        const float3 approxTotal = kD * baseColor * dDiff + dSpec;
                        const float targetAtCur =
                            dot(approxTotal, float3(0.2126f, 0.7152f, 0.0722f));
                        if (targetAtCur > 1e-6f)
                        {
                            histLight = hLight;
                            histTarget = targetAtCur;
                            histWeight = targetAtCur * hW * float(histM);
                        }
                    }
                }
            }
        }
    }

    // ---- 3. Exact Algorithm 4 RIS combination ----
    const float totalW = curWSum + histWeight;
    const uint mSum = curM + histM;

    uint  outLight  = kReservoirInvalidLight;
    float outTarget = 0.0f;
    float outW      = 0.0f;
    const uint outM = min(mSum, maxCombinedM);

    if (totalW > 0.0f && mSum > 0u)
    {
        const bool pickHistory = (histWeight > 0.0f)
            && (curWSum <= 0.0f || directRand(rng) * totalW < histWeight);
        outLight  = pickHistory ? histLight  : curLight;
        outTarget = pickHistory ? histTarget : curTarget;
        if (outTarget > 1e-6f)
        {
            outW = (totalW / float(mSum)) / outTarget;
        }
        if (!isfinite(outW) || outW < 0.0f)
        {
            outW = 0.0f;
            outLight = kReservoirInvalidLight;
        }
    }

    // ---- 4. Visibility reuse (and final shading when no spatial pass follows) ----
    const bool spatialFollows = (directParams.params2.z >= 0.5f);
    float3 totalDemodDiffuse = float3(0, 0, 0);
    float3 totalSpecular = float3(0, 0, 0);
    float occluderHitDist = 0.0f;

    if (outLight != kReservoirInvalidLight && outLight < totalLocal && outW > 0.0f)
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
                if (!spatialFollows)
                {
                    totalDemodDiffuse += dDiff * outW;
                    totalSpecular += dSpec * outW;
                }
            }
            else
            {
                // Visibility reuse (Bitterli et al. 2020, §4.3): zero outW on occlusion while
                // keeping outM intact, so occluded lights are pruned from future frames without
                // biasing the estimator (V^2 = V on static surfaces, and mSum still accounts for
                // all tested candidates).
                outW = 0.0f;
                outLight = kReservoirInvalidLight;
            }
        }
    }

    // ---- 5. Write post-temporal reservoir (always preserves outM even when outW == 0) ----
    DirectReservoir outEntry;
    outEntry.meta = uint4(outLight, outM, asuint(outW), asuint(outTarget));
    outEntry.surface = float4(worldPos, 0.0f);
    outEntry.normal = float4(N, 0.0f);
    currReservoirs[reservoirIndex] = outEntry;

    if (spatialFollows)
    {
        return;
    }

    // ---- 6. Directional Sun (direct NEE shadow ray when single-pass) ----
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
                    if (directTraceSunShadow(worldPos, N, L, hitT))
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

    // ---- Emissive area lights (P0-2) -------------------------------------------------------------
    // Same estimator as Step 4 (`evalEmissiveDirectLight`, shared through the rt_direct_light include):
    // without it the ReSTIR direct path samples only point/spot candidates and an emitter-only room
    // reads -43.8% against the reference while Step 4 reads -8.9%.
    {
        float3 eDiff, eSpec;
        float eHitDist = 0.0f;
        evalEmissiveDirectLight(worldPos, N, V, F0, roughness, rng, eDiff, eSpec, eHitDist);
        totalDemodDiffuse += eDiff;
        totalSpecular += eSpec;
        if (eHitDist > 0.0f)
        {
            occluderHitDist = eHitDist;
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
