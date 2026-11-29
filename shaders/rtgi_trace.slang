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
        return;
    }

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

        const RTHitResult hitRes = rtTraceClosestHitRay(radianceOffset, rayDir, 0.0f, maxDistance);

        const uint raySeed = pixelHash + rayIndex * 2654435761u;
        if (hitRes.hit)
        {
            const float3 hitPosition = radianceOffset + rayDir * hitRes.rayT;
            const RTHit hit = fetchHit(hitRes, rayDir, 1.0f);
            float3 Lo = shadeHit(hit, hitPosition, rayDir, raySeed);

            // Second bounce: one extra cosine-weighted ray from the primary hit point.
            // Cosine sampling means E_hit = PI * mean(L_in), so the outgoing radiance of the
            // hit surface is albedo * L_in -- no PI factor needed here. Only a fraction of the
            // primary rays carry the extra ray to bound cost, hence the 1/p scaling.
            const uint flags = uint(rtgiParams.params3.z);
            const float secondBounceProbability = rtgiParams.params1.w;
            if ((flags & kRTGIFlagSecondBounce) != 0u && secondBounceProbability > 0.0f)
            {
                const float luck = frac(rtgiRadicalInverse(raySeed ^ 0x6F4F2B1Du)
                                        + jitter * 0.6180339887f);
                const float3 hitAlbedo = max(hit.albedo, float3(0, 0, 0));
                const float albedoPeak = max(hitAlbedo.r, max(hitAlbedo.g, hitAlbedo.b));
                if (luck < secondBounceProbability && albedoPeak > 0.02f)
                {
                    const float3 hitNormal = hit.normal;
                    const float3 secondOrigin =
                        hitPosition + hitNormal * max(rtgiParams.params1.y, 0.0f);
                    const float3 secondDir = rtgiCosineHemisphere(
                        float2(frac(luck + 0.5f), rtgiRadicalInverse(raySeed * 2246822519u)),
                        hitNormal);

                    float3 incoming = float3(0, 0, 0);
                    const RTHitResult secondRes = rtTraceClosestHitRay(
                        secondOrigin, secondDir, 0.0f, maxDistance);
                    if (secondRes.hit)
                    {
                        const float3 secondPos = secondOrigin + secondDir * secondRes.rayT;
                        const RTHit secondHit = fetchHit(secondRes, secondDir, 1.0f);
                        incoming = shadeHit(secondHit, secondPos, secondDir,
                                            rtgiHash(raySeed ^ 0x9E3779B9u));
                    }
                    else
                    {
                        incoming = rtgiSampleEnvironment(secondDir);
                    }
                    if (all(isfinite(incoming)))
                    {
                        Lo += hitAlbedo * clamp(incoming, float3(0, 0, 0), float3(64, 64, 64))
                              * (1.0f / secondBounceProbability);
                    }
                }
            }

            accumulated += Lo;
            hitDistSum += hitRes.rayT;
        }
        else
        {
            accumulated += rtgiSampleEnvironment(rayDir);
            hitDistSum += maxDistance;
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
    // Keep alpha = 1.0 during furnace override (params4.y == 0) so surface readback stays exact.
    const float outAlpha = (rtgiParams.params4.y > 0.5f) ? avgHitDist : 1.0f;
    rtgiOut[dispatchThreadId.xy] =
        float4(irradiance * max(rtgiParams.params0.z, 0.0f), outAlpha);
}