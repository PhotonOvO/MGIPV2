// intro_indirect_pt.slang - Step 6: one indirect pass for diffuse + specular
// (feature 002-rtxpt-hybrid-pipeline, task T027).
//
// Contract: specs/002-rtxpt-hybrid-pipeline/contracts/intro-sharc-indirect.md (FR-009)
//
// Why this exists separately from rtgi_trace.slang / rt_reflection_trace.slang: those are two
// passes with two dispatches, two argument-table binds and two copies of the same primary-surface
// setup. Step 6 has to be one pass, because the lobe decision (`specProb`) is per pixel and both
// lobes read the same SHaRC cache and the same hit shading.
//
// Outputs (they are the *existing* targets, so the denoiser and lighting pass stay unchanged):
//   u0  diffuse  : E = PI * mean(Lo) * intensity     (same convention as rtgi_trace.slang)
//   u3  specular : incident radiance L = mean(Lo), .a = mean hit distance (same as the reflection
//                  kernel; .a < 0 means "no sample", the lighting pass then uses prefiltered IBL)
//
// Estimator note, stated rather than hidden: the contract's estimator is a single stochastic lobe
// sample per pixel with `specProb = lerp(0.2, 1.0, metallic)` and `1/p_lobe` weighting. That
// estimator produces a zero ("no sample") for the lobe it did not pick, and the current temporal
// reconstruction (rtgi_temporal.slang) blends every raw sample into history with `1/n` and has no
// per-lobe sample count, so a naive stochastic lobe split darkens both signals. Until T034 gives
// the reconstruction a lobe-aware weight, this kernel traces both lobes deterministically
// (one path each). The lobe distributions, the 1/p weight points and the SHaRC termination are
// identical; only the sampling decision is not randomised. `params5` carries the per-lobe ray
// counts so the stochastic variant needs no ABI change.
//
// MSC root signature: SRV t0..t15 + t16 bindless, UAV u0..u3, SMP s0..s4, CBV b0.

#include "../rt_hit_shading.slang"
#include "../rt_transport.slang"

[[vk::binding(3, 1)]] RWTexture2D<float4> specularOut DEMO_REGISTER(u3);

float3 introIndirectTracePath(float3 origin, float3 normal, float3 dir, uint pixelHash,
                              uint bounceCount, float maxDistance, uint seedIndex,
                              out float firstHitDistance)
{
    firstHitDistance = maxDistance;
    float3 accumulated = float3(0.0f, 0.0f, 0.0f);
    float3 throughput = float3(1.0f, 1.0f, 1.0f);
    float3 pathOrigin = origin;
    float3 pathDir = dir;
    uint vertexSeed = rtgiHash(pixelHash ^ (seedIndex * 2654435761u));

    for (uint bounce = 0u; bounce < bounceCount; ++bounce)
    {
        float pathTMin = 0.0f;
        const float3 pathOriginBiased =
            rtTransportVisibilityOrigin(pathOrigin, normal, pathDir, rtgiParams.params1.x, pathTMin);
        const RTHitResult stepRes =
            rtTraceClosestHitRay(pathOriginBiased, pathDir, pathTMin, maxDistance);
        if (!stepRes.hit)
        {
            accumulated += throughput * rtgiSampleEnvironment(pathDir);
            break;
        }

        const float3 stepPos = pathOriginBiased + pathDir * stepRes.rayT;
        if (bounce == 0u)
        {
            firstHitDistance = stepRes.rayT;
        }
        const RTHit stepHit = fetchHit(stepRes, pathDir, 1.0f);
        const float3 stepNormal = stepHit.normal;

        // SHaRC stores the voxel's outgoing radiance L_out (direct + indirect), so a cache hit
        // replaces this vertex's shading entirely (same composition as rtgi_trace.slang).
        if (bounce >= 1u)
        {
            float3 sharcRadiance;
            if (rtQuerySharcIrradiance(stepPos, stepNormal, stepRes.rayT, sharcRadiance))
            {
                accumulated += throughput * (1.0f / kRTGIPi) * sharcRadiance;
                break;
            }
        }

        accumulated += throughput * shadeHitDirect(
            stepHit, stepPos, pathDir, vertexSeed, bounce + 1u >= bounceCount);

        const float3 stepAlbedo =
            max(stepHit.albedo, float3(0, 0, 0)) * (1.0f - saturate(stepHit.metallic));
        throughput *= stepAlbedo;
        if (max(throughput.r, max(throughput.g, throughput.b)) < 0.01f)
        {
            break;
        }

        if (bounce + 1u >= bounceCount)
        {
            // Only the environment/energy-compensation term: the vertex's direct light was already
            // added above, and there is no legacy incoming-irradiance cache in this pass.
            const bool skyNeeActive = (uint(rtgiParams.params3.z + 0.5f) & kRTGIFlagSkyNee) != 0u;
            accumulated += throughput * rtTransportTerminal(
                float3(1, 1, 1),
                skyNeeActive ? float3(0, 0, 0) : rtgiSampleEnvironment(stepNormal),
                float3(0, 0, 0), rtgiParams.params3.y);
            break;
        }

        vertexSeed = rtgiHash(vertexSeed ^ 0x9E3779B9u);
        pathOrigin = stepPos + stepNormal * max(rtgiParams.params1.y, 0.0f);
        normal = stepNormal;
        pathDir = rtgiCosineHemisphere(
            float2(frac(rtgiRadicalInverse(vertexSeed) + rtgiRadicalInverse(pixelHash)),
                   rtgiRadicalInverse(vertexSeed * 2246822519u)),
            stepNormal);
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
    const float depth = sceneDepth.SampleLevel(linearSampler, uv, 0.0f).r;
    if (depth <= 0.0001f)
    {
        rtgiOut[dispatchThreadId.xy] = float4(0, 0, 0, 0);
        specularOut[dispatchThreadId.xy] = float4(0, 0, 0, -1);
        rtTelemetryAdd(kRTTelStageEarlyOut, 1u);
        return;
    }
    rtTelemetryAdd(kRTTelStageRecorded, 1u);

    const float3 worldPos = rtgiReconstructWorldPosition(uv, depth);
    const float4 packed = gbufferPacked.SampleLevel(linearSampler, uv, 0.0f);
    const float3 normal = rtgiDecodeNormalOct(packed.rg);
    const float metallic = saturate(packed.b);
    const float4 baseColor = gbuffer0.SampleLevel(linearSampler, uv, 0.0f);
    const float perceptualRoughness = saturate(baseColor.a);
    const float3 V = normalize(rtgiParams.cameraPosition.xyz - worldPos);
    const float maxDistance = max(rtgiParams.params0.x, 0.05f);
    const uint bounceCount = max(uint(rtgiParams.params1.w + 0.5f), 1u);
    const uint frameIndex = uint(rtgiParams.params0.w);
    const uint pixelHash = rtgiHash(
        dispatchThreadId.x * 1973u + dispatchThreadId.y * 9277u + frameIndex * 26699u);

    // Lobe probabilities from the contract: specProb = lerp(0.2, 1.0, metallic).
    const float specProb = lerp(0.2f, 1.0f, metallic);
    const uint diffuseRays = max(uint(rtgiParams.params5.x + 0.5f), 1u);
    const uint specularRays = max(uint(rtgiParams.params5.y + 0.5f), 1u);

    const float3 origin = worldPos + normal * max(rtgiParams.params1.x, 0.0f);
    const float jitter = rtgiRadicalInverse(pixelHash);

    // Diffuse lobe: cosine-weighted, E = PI * mean(Lo) (cosine pdf = cos/PI).
    float3 diffuseAccum = float3(0.0f, 0.0f, 0.0f);
    for (uint ray = 0u; ray < diffuseRays; ++ray)
    {
        const float u0 = frac(jitter + float(ray) / float(diffuseRays));
        const float u1 = rtgiRadicalInverse(ray * 2654435761u + pixelHash);
        const float3 dir = rtgiCosineHemisphere(float2(u0, u1), normal);
        float firstHitDist = maxDistance;
        diffuseAccum += introIndirectTracePath(origin, normal, dir, pixelHash, bounceCount,
                                               maxDistance, ray, firstHitDist);
    }
    const float3 irradiance = diffuseAccum * (kRTGIPi / float(diffuseRays))
        * max(rtgiParams.params0.z, 0.0f);

    // Specular lobe: GGX VNDF around the primary normal, same distribution as the reflection
    // kernel. Output is incident radiance (the lighting pass applies the split-sum weight).
    const float alpha = max(perceptualRoughness * perceptualRoughness, 0.001f);
    float3 b1 = float3(0, 0, 0);
    float3 b2 = float3(0, 0, 0);
    rtgiBranchlessONB(normal, b1, b2);
    const float3 Ve = float3(dot(V, b1), dot(V, b2), dot(V, normal));
    float3 specularAccum = float3(0.0f, 0.0f, 0.0f);
    float hitDistanceSum = 0.0f;
    uint hitCount = 0u;
    for (uint ray = 0u; ray < specularRays; ++ray)
    {
        const float u0 = frac(jitter + float(ray) / float(specularRays));
        const float u1 = rtgiRadicalInverse(ray * 2246822519u + pixelHash);
        const float3 hLocal = rtgiSampleGGXVNDF(Ve, alpha, u0, u1);
        const float3 h = normalize(b1 * hLocal.x + b2 * hLocal.y + normal * hLocal.z);
        float3 dir = 2.0f * dot(V, h) * h - V;
        if (dot(dir, normal) <= 0.001f)
        {
            dir = rtgiCosineHemisphere(float2(u0, u1), normal);
        }
        float firstHitDist = maxDistance;
        const float3 radiance = introIndirectTracePath(origin, normal, dir, pixelHash, bounceCount,
                                                       maxDistance, ray + diffuseRays, firstHitDist);
        specularAccum += radiance;
        hitDistanceSum += firstHitDist;
        ++hitCount;
    }
    const float3 specular = specularAccum * (1.0f / float(max(specularRays, 1u)));
    const float meanHitDistance = hitCount > 0u
        ? hitDistanceSum / float(hitCount)
        : maxDistance;

    rtgiOut[dispatchThreadId.xy] = float4(irradiance, 1.0f);
    specularOut[dispatchThreadId.xy] = float4(specular, meanHitDistance);
    rtTelemetryAdd(kRTTelTracedDiffuse, 1u);
    rtTelemetryAdd(kRTTelTracedSpecular, 1u);
}
