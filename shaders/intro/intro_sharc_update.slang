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
#include "intro_hit_lighting.slang"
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
[[vk::binding(9, 0)]]  StructuredBuffer<LightData>     sharcPointLights DEMO_REGISTER(t9);
[[vk::binding(10, 0)]] StructuredBuffer<LightData>     sharcSpotLights  DEMO_REGISTER(t10);
// P0-2 emissive instances for area-light NEE during training: without this the cache stores zero
// radiance in a room lit only by an emitter, and every cache-terminated path is black.
struct SharcEmissiveLight
{
    float4 emissive;   // rgb = emitted radiance
    uint4 meta;        // x = instanceId, y = triangleCount
};
[[vk::binding(11, 0)]] StructuredBuffer<SharcEmissiveLight> sharcEmissiveLights DEMO_REGISTER(t11);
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
    float3 baseColor;
    float metallic;
    float roughness;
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
    h.baseColor = float3(0, 0, 0);
    h.metallic = 0.0f;
    h.roughness = 1.0f;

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
    h.baseColor = h.albedo;
    h.metallic = saturate(inst.material.x);
    h.roughness = clamp(inst.material.y, 0.045f, 1.0f);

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
        const uint workflow = uint(mat.alphaAndWorkflow.z + 0.5f);
        float metallic = (workflow == 1u) ? 0.0f : saturate(mat.pbrFactors.x);
        const int mrTex = mat.textureIndices0.z;
        if (mrTex >= 0 && uint(mrTex) < texCount && uint(mrTex) < kRTBindlessMaterialTextureCapacity)
        {
            const float4 mr = sharcBindless[NonUniformResourceIndex(uint(mrTex))]
                                  .SampleLevel(sharcSampler, uv, mip);
            metallic = (workflow == 1u) ? 0.0f : saturate(mr.b * mat.pbrFactors.x);
        }
        // Cache stores diffuse bounce radiance: metallic surfaces have no Lambertian diffuse lobe.
        h.baseColor = h.albedo;
        h.metallic = metallic;
        h.albedo *= (1.0f - metallic);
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
    const float3 primaryAlbedo = saturate(gb0.rgb) * (1.0f - saturate(gb1.b));

    IntroRng rng;
    introRngInit(rng, pixel, frameIndex, 7u);

    // 4-vertex sliding propagation window in thread-local registers.
    uint   winSlot[4]   = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
    float3 winWeight[4] = { float3(0,0,0), float3(0,0,0), float3(0,0,0), float3(0,0,0) };
    float3 winRad[4]    = { float3(0,0,0), float3(0,0,0), float3(0,0,0), float3(0,0,0) };
    uint winCount = 0u;

    // Do NOT deposit the primary (bounce 0) surface into the cache with raw G-Buffer normal:
    // G-Buffer normals are normal-mapped (tilted at brick bevels) and dark shadowed pixels
    // at 1/4 res produce massive redundant deposits into the same few near-camera voxels
    // (causing uint32 fixed-point wraparound and normal-octant mismatch against secondary hits).
    // Seed the propagation window starting from the first traced secondary hit instead, matching
    // NVIDIA SHaRC's update pass (which trains cache voxels along secondary vertices).
    float3 curPos = primaryPos;
    float3 curNormal = primaryNormal;
    float3 curAlbedo = primaryAlbedo;

    // Deep multi-bounce path (Russian Roulette DISABLED per contract).
    for (uint bounce = 0u; bounce < maxBounces; ++bounce)
    {
        // Bounce 0 starts from G-Buffer reconstructed depth + normal-mapped shading normal,
        // where `introOffsetRay` (ULP scale ~1e-4) self-intersects tilted normal-map bevels.
        // Use a small metric normal offset on bounce 0, and ULP offset on ray-hit vertices.
        const float3 rayDir = introCosineHemisphere(introRngNext2(rng), curNormal);
        const float3 rayOrigin = (bounce == 0u)
            ? (curPos + curNormal * 0.02f)
            : introOffsetRay(curPos, curNormal);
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

        // Direct sun NEE + local analytic lights + emissive at hit vertex.
        const uint sharcEmissiveCount = uint(max(sharcParams.localLightCounts.z, 0.0f) + 0.5f);
        // NEE-only emission when the emitter list is populated (adding both double counts, measured
        // 2.0x on the reference tracer).
        float3 localRad = sharcEmissiveCount > 0u ? float3(0.0f, 0.0f, 0.0f) : h.emissive;
        const float ndotl = saturate(dot(h.normal, sunDir));
        if (ndotl > 0.0f && sunIntensity > 0.0f)
        {
            // Match rt_hit_shading.slang's bias against grazing interpolated-normal self-shadowing.
            const float sunBias = 0.005f * (1.0f + length(h.position - cameraPos) * 0.02f);
            if (sharcTraceVisibility(h.position + h.normal * sunBias, sunDir, 1.0e4f))
            {
                localRad += h.albedo * (1.0f / kIntroPi) * sunColor * (sunIntensity * ndotl);
            }
        }

        // Emissive area lights (P0-2): one instance, one triangle, one point on it.
        if (sharcEmissiveCount > 0u)
        {
            const uint eIdx = min(uint(introRngNext(rng) * float(sharcEmissiveCount)), sharcEmissiveCount - 1u);
            const SharcEmissiveLight e = sharcEmissiveLights[eIdx];
            const uint triCount = e.meta.y;
            if (triCount > 0u)
            {
                const uint tri = min(uint(introRngNext(rng) * float(triCount)), triCount - 1u);
                const RTInstance eInst = sharcInstances[e.meta.x];
                if ((eInst.geometry.w & 1u) != 0u)
                {
                    const uint ib = eInst.geometry.y + tri * 12u;
                    const uint st = eInst.geometry.z;
                    const uint vb = eInst.geometry.x;
                    const uint i0 = sharcIndexArena.Load(ib);
                    const uint i1 = sharcIndexArena.Load(ib + 4u);
                    const uint i2 = sharcIndexArena.Load(ib + 8u);
                    const float3 p0 = asfloat(sharcVertexArena.Load3(vb + i0 * st));
                    const float3 p1 = asfloat(sharcVertexArena.Load3(vb + i1 * st));
                    const float3 p2 = asfloat(sharcVertexArena.Load3(vb + i2 * st));
                    const float3 cr = cross(p1 - p0, p2 - p0);
                    const float twiceArea = length(cr);
                    if (twiceArea > 1e-10f)
                    {
                        const float ru = introRngNext(rng);
                        const float rv = introRngNext(rng);
                        const float su = sqrt(ru);
                        const float3 lp = p0 * (1.0f - su) + p1 * (su * (1.0f - rv)) + p2 * (su * rv);
                        float3 ln = cr / twiceArea;
                        const float3 toLight = lp - h.position;
                        const float distSq = max(dot(toLight, toLight), 1e-6f);
                        const float dist = sqrt(distSq);
                        const float3 Ld = toLight / dist;
                        if (dot(ln, -Ld) < 0.0f)
                        {
                            ln = -ln;
                        }
                        const float cosL = saturate(dot(ln, -Ld));
                        const float cosS = saturate(dot(h.normal, Ld));
                        if (cosL > 1e-4f && cosS > 0.0f)
                        {
                            float3 origin, shadowDir;
                            float shadowLength;
                            sharcEmitterSegment(h.position, h.normal, lp, ln, origin, shadowDir, shadowLength);
                            if (shadowLength > 1e-4f && sharcTraceVisibility(origin, shadowDir, shadowLength))
                            {
                                const float area = 0.5f * twiceArea;
                                const float pdfArea = 1.0f / (float(sharcEmissiveCount) * float(triCount) * area);
                                const float3 radianceE = e.emissive.rgb
                                    * (cosL / (distSq * pdfArea));
                                const float3 f0E = lerp(float3(0.04f, 0.04f, 0.04f),
                                                        h.baseColor, h.metallic);
                                const float3 VE = -rayDir;
                                const float nDotVE = max(dot(h.normal, VE), 1e-4f);
                                const float alphaE = max(h.roughness * h.roughness, 0.002f);
                                const float3 HE = normalize(VE + Ld);
                                const float nDotHE = saturate(dot(h.normal, HE));
                                const float vDotHE = saturate(dot(VE, HE));
                                const float3 FE = introSchlickFresnel(f0E, vDotHE);
                                const float3 diffuseE = h.baseColor * (1.0f - h.metallic) * (1.0f - FE) / kIntroPi;
                                const float a2E = alphaE * alphaE;
                                const float denomE = nDotHE * nDotHE * (a2E - 1.0f) + 1.0f;
                                const float DE = a2E / max(kIntroPi * denomE * denomE, 1e-6f);
                                const float GE = introSmithGGXG2(alphaE, nDotVE, cosS);
                                const float3 specE = (DE * GE * FE)
                                    / max(4.0f * nDotVE * cosS, 1e-4f);
                                // Diffuse (Lambert) + the specular lobe, matching the tracing kernels:
                                // the cache previously stored Lambert only, which measured ~8% dark.
                                localRad += (diffuseE + specE) * radianceE * cosS;
                            }
                        }
                    }
                }
            }
        }

        // Local analytic lights (point + spot): the same full-list RIS estimator the reference
        // tracer runs (intro_hit_lighting.slang), so cache voxels trained here carry the same
        // local-light energy the reference mode converges to. Without this step the cache only ever
        // stored sun + sky + emissive, so an interior lit by point lights had no multi-bounce GI at
        // all and Step 5 could not converge toward Reference mode (FR-003 / FR-008).
        if (sharcParams.localLightCounts.x + sharcParams.localLightCounts.y > 0.0f)
        {
            // The training hit carries a single interpolated normal; using it for both the BRDF and
            // the hemisphere test is what the rest of this pass already assumes.
            const IntroLocalLightSample localSample = introPickLocalLight(
                sharcPointLights, sharcSpotLights,
                uint(sharcParams.localLightCounts.x + 0.5f),
                uint(sharcParams.localLightCounts.y + 0.5f),
                rng, h.position, h.normal, h.normal, h.albedo);
            if (localSample.valid)
            {
                const float localBias = 0.005f * (1.0f + length(h.position - cameraPos) * 0.02f);
                const float3 localOrigin = introLocalLightShadowOrigin(
                    h.position, h.normal, localSample.direction, localBias);
                const float localVis = sharcTraceVisibility(
                    localOrigin, localSample.direction, localSample.distance) ? 1.0f : 0.0f;
                localRad += introLocalLightContribution(localSample, h.albedo, localVis);
            }
        }

        // At the terminal bounce, bootstrap from the previous frame's resolved SHaRC cache
        // (NVIDIA SHaRC temporal multi-bounce feedback) BEFORE propagating into the window so
        // `h`'s direct light is never double-counted. If the cache misses at the terminal bounce,
        // shoot one cosine Sky NEE visibility ray (matching rt_hit_shading.slang) so exterior
        // skylight still reaches the last vertex instead of truncating to zero.
        float3 termRad = localRad;
        if (bounce + 1u >= maxBounces)
        {
            bool bootstrapped = false;
            uint prevBucket, prevTag;
            sharcHashSpatial(h.position, h.normal, cameraPos, sceneScale, prevBucket, prevTag);
            [unroll]
            for (uint probe = 0u; probe < kSharcProbeLength; ++probe)
            {
                const uint slot = (prevBucket + probe) & kSharcCapacityMask;
                const uint stored = sharcHashEntries[slot];
                if (stored == prevTag)
                {
                    const uint base = slot * 4u;
                    const uint packed = sharcResolvedUints[base + 3u];
                    if ((packed & 0xFFFFu) > 0u)
                    {
                        const float3 prevRad = float3(asfloat(sharcResolvedUints[base + 0u]),
                                                      asfloat(sharcResolvedUints[base + 1u]),
                                                      asfloat(sharcResolvedUints[base + 2u]));
                        if (all(isfinite(prevRad)))
                        {
                            termRad = max(prevRad, float3(0.0f, 0.0f, 0.0f));
                            bootstrapped = true;
                        }
                    }
                    break;
                }
                if (stored == 0u)
                {
                    break;
                }
            }
            if (!bootstrapped)
            {
                const float3 skyDir = introCosineHemisphere(introRngNext2(rng), h.normal);
                const float skyBias = 0.005f * (1.0f + length(h.position - cameraPos) * 0.02f);
                if (sharcTraceVisibility(h.position + h.normal * skyBias, skyDir, 1.0e4f))
                {
                    termRad += h.albedo * sharcSampleEnv(skyDir);
                }
            }
        }

        // Propagate incoming radiance backward into all active window vertices and attenuate weights.
        [unroll]
        for (uint w = 0u; w < 4u; ++w)
        {
            if (w < winCount)
            {
                winRad[w] += winWeight[w] * termRad;
                winWeight[w] *= h.albedo;
            }
        }

        // Push intermediate hit vertices into the 4-vertex propagation window.
        // The terminal vertex is NOT pushed because it has no further continuation bounces.
        if (bounce + 1u < maxBounces)
        {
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
