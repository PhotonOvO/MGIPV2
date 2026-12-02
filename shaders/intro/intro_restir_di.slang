// intro_restir_di.slang - Step 8 ReSTIR DI temporal reuse (feature 002, T031).
//
// Contract: specs/002-rtxpt-hybrid-pipeline/contracts/intro-direct-restir.md (FR-010)
//
// This is a *temporal-only* ReSTIR DI stage: it builds the initial RIS reservoir in registers,
// reuses the previous frame's reservoir through a world-position reprojection with a disocclusion
// test, combines them with the pairwise-MIS confidence rule, and shades the chosen light with one
// visibility ray. Spatial reuse (pairwise taps over neighbours) is the next increment; it needs a
// second reservoir buffer because neighbours must read the current frame's initial reservoir.
//
// Why one kernel instead of four: with temporal reuse only, every thread reads and writes its own
// history entry, so a single RW buffer is race-free and the initial reservoir never has to hit
// memory. The four-shader split only becomes necessary with spatial reuse.
//
// Reservoir layout (32 B, all float4 rows so MSL and HLSL agree on the stride):
//   meta    : x = light index (0xFFFFFFFF = invalid), y = M, z = asuint(wSum), w = asuint(targetPdf)
//   surface : xyz = world position that produced the estimate, w = reserved
//   normal  : xyz = surface normal, w = reserved
//
// MSC root signature: SRV 528, UAV 4 (u0/u1 direct outputs, u2 history reservoir), SMP 2, CBV b0.

#include "../rt_direct_light.slang"

struct DirectReservoir
{
    uint4  meta;
    float4 surface;
    float4 normal;
};

[[vk::binding(2, 1)]] RWStructuredBuffer<DirectReservoir> reservoirHistory DEMO_REGISTER(u2);

static const uint kReservoirInvalidLight = 0xFFFFFFFFu;

// A reservoir with no sample is a legal result: it contributes nothing and must not overwrite a
// valid history entry, so the write is guarded instead of storing an invalid one.
struct DirectSample
{
    uint lightIndex;
    uint sampleCount;
    float weightSum;
    float targetPdf;
    float3 surfacePos;
    float3 normal;
    bool valid;
};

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
        reservoirHistory[reservoirIndex] = empty;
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
    uint rng = directHash(tid.x * 1973u + tid.y * 9277u + frameIndex * 26699u + 91u);

    const uint pointCount = uint(directParams.params0.y);
    const uint spotCount = uint(directParams.params0.z);
    const uint totalLocal = pointCount + spotCount;
    const uint maxTemporalM = max(min(uint(directParams.params2.y + 0.5f), 32u), 1u);

    // ---- initial RIS reservoir (no visibility ray yet) ----
    DirectSample current;
    current.lightIndex = kReservoirInvalidLight;
    current.sampleCount = 0u;
    current.weightSum = 0.0f;
    current.targetPdf = 0.0f;
    current.surfacePos = worldPos;
    current.normal = N;
    current.valid = false;

    if (totalLocal > 0u)
    {
        const uint M = clamp(uint(directParams.params0.w), 1u, min(totalLocal, 8u));
        const float proposalScale = (totalLocal <= M) ? float(M) : float(totalLocal);
        float wSum = 0.0f;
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
            wSum += w;
            if (directRand(rng) * wSum < w)
            {
                current.lightIndex = idx;
                current.targetPdf = targetPdf;
            }
        }
        if (current.targetPdf > 1e-6f && wSum > 0.0f)
        {
            current.weightSum = wSum;
            current.sampleCount = M;
            current.valid = true;
        }
    }

    // ---- temporal reuse ----
    DirectSample history;
    history.lightIndex = kReservoirInvalidLight;
    history.sampleCount = 0u;
    history.weightSum = 0.0f;
    history.targetPdf = 0.0f;
    history.surfacePos = float3(0, 0, 0);
    history.normal = float3(0, 0, 0);
    history.valid = false;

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
                const DirectReservoir h = reservoirHistory[prevCoord.y * extent.x + prevCoord.x];
                const uint hLight = h.meta.x;
                const uint hM = h.meta.y;
                const float hW = asfloat(h.meta.z);
                const float hTarget = asfloat(h.meta.w);
                const bool plausible = hLight != kReservoirInvalidLight && hM > 0u && hM <= 64u
                    && hLight < totalLocal && isfinite(hW) && hW > 0.0f && isfinite(hTarget)
                    && hTarget > 0.0f;
                // Disocclusion: the stored surface must still be the surface at this pixel, and the
                // normal must agree. No previous depth buffer is needed because the reservoir
                // carries the world position it was built from.
                const float surfaceTol = 0.02f + 0.02f * camDist;
                const bool surfaceMatch = plausible
                    && length(h.surface.xyz - worldPos) <= surfaceTol;
                const bool normalMatch = surfaceMatch
                    && dot(normalize(h.normal.xyz), N) > 0.9f;
                if (normalMatch)
                {
                    history.lightIndex = hLight;
                    history.sampleCount = hM;
                    history.weightSum = hW;
                    history.targetPdf = hTarget;
                    history.surfacePos = h.surface.xyz;
                    history.normal = h.normal.xyz;
                    history.valid = true;
                }
            }
        }
    }

    // Pairwise confidence-weighted combination of the current and reprojected reservoirs.
    DirectSample chosen = current;
    if (history.valid && current.valid)
    {
        const float mCur = float(current.sampleCount);
        const float mHist = float(history.sampleCount);
        const float mSum = max(mCur + mHist, 1.0f);
        const float combinedM = min(mSum, float(maxTemporalM));
        const float weightCur = current.weightSum
            / max(float(current.sampleCount) * current.targetPdf, 1e-6f);
        const float weightHist = history.weightSum
            / max(float(history.sampleCount) * history.targetPdf, 1e-6f);
        // Confidence-weighted combination (ReSTIR paper, Algorithm 4): the surviving sample is
        // chosen with probability m_i / m_sum, but the weight is the sample-count-weighted average
        // of the two reservoir weights. Keeping only the chosen reservoir's weight biased the
        // result by ~12 % here, because history reservoirs carry most of the confidence.
        const float combinedWeight = (weightCur * mCur + weightHist * mHist) / mSum;
        const bool pickHistory = directRand(rng) < (mHist / mSum);
        chosen = pickHistory ? history : current;
        chosen.sampleCount = uint(combinedM);
        chosen.weightSum = combinedWeight * combinedM * chosen.targetPdf;
        chosen.valid = true;
    }
    else if (history.valid)
    {
        chosen = history;
    }

    // ---- final shading: re-evaluate the chosen light at this surface ----
    float3 totalDemodDiffuse = float3(0, 0, 0);
    float3 totalSpecular = float3(0, 0, 0);
    float occluderHitDist = 0.0f;

    if (chosen.valid && chosen.lightIndex < totalLocal && chosen.targetPdf > 1e-6f
        && chosen.sampleCount > 0u && isfinite(chosen.weightSum))
    {
        const LightData light = (chosen.lightIndex < pointCount)
            ? pointLightBuffer[chosen.lightIndex]
            : spotLightBuffer[chosen.lightIndex - pointCount];
        float3 dDiff, dSpec, L;
        float dist;
        evalLocalLightUnshadowed(light, worldPos, N, V, F0, roughness, dDiff, dSpec, L, dist);
        if (dist > 0.0f)
        {
            const float slopeBias = normalBias / max(dot(N, L), 0.15f);
            const float3 localOrigin = rayOrigin + L * slopeBias;
            if (directTraceVisibility(localOrigin, L, slopeBias, max(dist - 0.02f, 0.0f)))
            {
                // The weight's denominator must be the target of the chosen light *at this pixel*,
                // not the value stored when the reservoir was created. Using the stored target
                // makes the estimator a ratio of an independent sample over another frame's target,
                // which is convex in the target and inflated the mean by ~12 % (see tasks.md).
                const float3 approxTotal = kD * baseColor * dDiff + dSpec;
                const float currentTarget =
                    dot(approxTotal, float3(0.2126f, 0.7152f, 0.0722f));
                const float reuseWeight = chosen.weightSum
                    / max(float(chosen.sampleCount) * currentTarget, 1e-6f);
                totalDemodDiffuse += dDiff * reuseWeight;
                totalSpecular += dSpec * reuseWeight;
            }
        }
    }

    // Sun stays a plain NEE shadow ray; ReSTIR only reuses the local-light estimator.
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

    // Store the reservoir this frame's estimate came from; invalid is a legal state (the next
    // frame's validation rejects it and falls back to its own initial reservoir).
    if (chosen.valid && chosen.lightIndex < totalLocal)
    {
        DirectReservoir outEntry;
        outEntry.meta = uint4(chosen.lightIndex, chosen.sampleCount,
                              asuint(chosen.weightSum), asuint(chosen.targetPdf));
        outEntry.surface = float4(worldPos, 0.0f);
        outEntry.normal = float4(N, 0.0f);
        reservoirHistory[reservoirIndex] = outEntry;
    }
    else
    {
        DirectReservoir outEntry;
        outEntry.meta = uint4(kReservoirInvalidLight, 0u, 0u, 0u);
        outEntry.surface = float4(worldPos, 0.0f);
        outEntry.normal = float4(N, 0.0f);
        reservoirHistory[reservoirIndex] = outEntry;
    }
}
