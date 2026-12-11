// intro_reference_pt.slang - the built-in accumulating reference path tracer (T016 entry point).
//
// Contract: specs/002-rtxpt-hybrid-pipeline/contracts/intro-frame-schedule.md (C-FS-2)
// Mirrors Rtxpt/Shaders/IntroSample/IntroPathTracer.hlsl in role: an unbiased-in-the-limit tracer that
// runs on the same scene, the same grouped light list and the same helpers as the real-time steps, so
// comparing the two needs no external renderer and no unit conversion.
//
// Deliberate first-version scope, stated rather than hidden:
//   - primary visibility is ray traced here (a reference tracer must not depend on the G-Buffer it is
//     supposed to validate);
//   - materials are evaluated from the instance record's factor colour only. Texture sampling needs the
//     512-entry bindless range; that follow-up reuses intro_material_simplified.slang unchanged.
#define INTRO_REFERENCE_ENABLED 1

#include "../shader_io.h"
#include "../rt_common.slang"
#include "intro_common.slang"
#include "intro_hit_lighting.slang"
#include "intro_reference.slang"

// Binding layout follows the MSC root-signature ABI the other RT kernels use: one descriptor table
// per resource kind, each enumerated 0..N-1 inside its own space (space 0 SRV, 1 UAV, 2 sampler, 3 CBV).
// rhi/metal/MetalMscDescriptorBridge builds exactly these four tables, so:
//   SRV  0 scene TLAS, 1 instance records (RTInstance), 2 environment, 3 grouped lights,
//        4 vertex arena, 5 index arena, 6 material records (RTMaterialData),
//        7 point lights, 8 spot lights,
//        16..527 bindless material textures
//   UAV  0 accumulation
//   SMP  0 linear sampler
// and the C++ side must mirror that order in its ArgumentLayouts. A mismatch here is silent at
// runtime - the dispatch succeeds and reads whatever happens to be in the slot.
[[vk::binding(0, 0)]]  RaytracingAccelerationStructure introScene       DEMO_REGISTER(t0);
[[vk::binding(1, 0)]]  StructuredBuffer<RTInstance>    introInstances   DEMO_REGISTER(t1);
[[vk::binding(2, 0)]]  Texture2D<float4>               introEnvironment DEMO_REGISTER(t2);
[[vk::binding(3, 0)]]  StructuredBuffer<LightData>    introPointLights DEMO_REGISTER(t3);
[[vk::binding(7, 0)]]  StructuredBuffer<LightData>    introSpotLights  DEMO_REGISTER(t7);
[[vk::binding(4, 0)]]  ByteAddressBuffer               introVertexArena DEMO_REGISTER(t4);
[[vk::binding(5, 0)]]  ByteAddressBuffer               introIndexArena  DEMO_REGISTER(t5);
[[vk::binding(6, 0)]]  StructuredBuffer<RTMaterialData> introMaterials  DEMO_REGISTER(t6);
// P0-2 emissive-instance list (built by GPUGeometryMaterialDB). float4 + uvec4 only, so the MSL and
// HLSL strides agree (rhi/metal/README.md, "Struct layout hazard").
struct IntroEmissiveLight
{
    float4 emissive;   // rgb = emitted radiance (factor * strength)
    uint4 meta;        // x = instanceId, y = triangleCount, zw reserved
};
[[vk::binding(9, 0)]]  StructuredBuffer<IntroEmissiveLight> introEmissiveLights DEMO_REGISTER(t9);
[[vk::binding(16, 0)]] Texture2D<float4>               introBindlessTextures[kRTBindlessMaterialTextureCapacity] DEMO_REGISTER(t16);
[[vk::binding(0, 1)]]  RWTexture2D<float4>             introAccum       DEMO_REGISTER(u0);
[[vk::binding(0, 2)]]  SamplerState                    introLinear      DEMO_REGISTER(s0);

struct IntroReferenceConstants
{
    float4 cameraPosition;      // xyz, w = furnaceMode (0=normal, 1=white, 2=tinted (1,0.25,0.25))
    float4 cameraForward;       // xyz, w = tanHalfFovY
    float4 cameraRight;         // xyz, w = aspect
    float4 sunDirection;        // xyz = to-light, w = intensity
    float4 sunColor;            // rgb, w = bindlessTexCount (0 = factor fallback)
    float4 params0;             // x = accumulatedSamples, y = maxBounces, z = maxDiffuseBounces, w = restarted
    float4 params1;             // x = fireflyThreshold, y = samplesPerDispatch, z = lightCount, w = envIntensity
    float4 extentAndInv;        // xy = extent, zw = 1/extent
    float4 params2;             // x = pointLightCount, y = spotLightCount,
                                // z = diagnostic term-disable mask (bit0 sun NEE, bit1 local lights,
                                //     bit2 specular in sun NEE), w = forceDiffuseOnly
    // Sun model shared with the real-time direct path (`stochastic`/ReSTIR DI). Both must use the same
    // angular radius: the real-time path samples a sun *disc* and clamps the specular lobe width to it,
    // while this tracer used a delta light, so their penumbra and specular sun response could not agree.
    float4 params3;             // x = sunAngularRadius (radians, 0 = delta light), y = emissiveLightCount
};
[[vk::push_constant]] ConstantBuffer<IntroReferenceConstants> introConst;

float2 introDirectionToEquirect(float3 d)
{
    d = normalize(d);
    const float u = atan2(d.z, d.x) / (2.0 * kIntroPi) + 0.5;
    const float v = asin(clamp(d.y, -1.0, 1.0)) / kIntroPi + 0.5;
    // Clamp V away from 0/1 so a repeat sampler wraps longitude U seamlessly without pole wrap.
    return float2(u, clamp(1.0 - v, 0.0005, 0.9995));
}

// Cone sample of the sun disc, identical in distribution to `sampleSunConeDirection`
// (rt_direct_light.slang) so the reference and the real-time direct path cannot disagree on the sun's
// angular extent - the penumbra width and the specular sun response both depend on it.
float3 introSampleSunCone(float3 sunDir, float angularRadius, float2 u)
{
    if (angularRadius <= 1e-5f)
    {
        return sunDir;
    }
    const float r = sqrt(saturate(u.x)) * tan(angularRadius);
    const float phi = 6.28318530718f * u.y;
    float3 b1;
    float3 b2;
    introBranchlessONB(sunDir, b1, b2);
    return normalize(sunDir + b1 * (r * cos(phi)) + b2 * (r * sin(phi)));
}

float3 introEnvironmentRadiance(float3 d)
{
    const float4 s = introEnvironment.SampleLevel(introLinear, introDirectionToEquirect(d), 0.0);
    return max(s.rgb, float3(0.0, 0.0, 0.0)) * max(introConst.params1.w, 0.0);
}

struct IntroHit
{
    bool hit;
    float t;
    uint instance;
    float3 position;
    float3 geoNormal;
    float3 shadingNormal;
    float3 albedo;
    float3 emissive;
    float roughness;
    float metallic;
};

float3 introTriangleGeoNormal(RTInstance inst, uint primIndex, float3 rayDir)
{
    if ((inst.geometry.w & 1u) == 0u)
    {
        return normalize(-rayDir);
    }
    const uint indexBase = inst.geometry.y + primIndex * 12u;
    const uint i0 = introIndexArena.Load(indexBase);
    const uint i1 = introIndexArena.Load(indexBase + 4u);
    const uint i2 = introIndexArena.Load(indexBase + 8u);
    const uint stride = inst.geometry.z;
    const uint vbase = inst.geometry.x;
    const float3 p0 = asfloat(introVertexArena.Load3(vbase + i0 * stride));
    const float3 p1 = asfloat(introVertexArena.Load3(vbase + i1 * stride));
    const float3 p2 = asfloat(introVertexArena.Load3(vbase + i2 * stride));
    const float3 geoLocal = cross(p1 - p0, p2 - p0);
    float3 geoWorld = float3(
        dot(inst.normalRow0.xyz, geoLocal),
        dot(inst.normalRow1.xyz, geoLocal),
        dot(inst.normalRow2.xyz, geoLocal));
    if (dot(geoWorld, geoWorld) <= 1e-12f)
    {
        return normalize(-rayDir);
    }
    geoWorld = normalize(geoWorld);
    if (dot(geoWorld, -rayDir) < 0.0f)
    {
        geoWorld = -geoWorld;
    }
    return geoWorld;
}

bool introAcceptAlphaTest(uint instanceId, uint primIndex, float2 bary)
{
    const uint texCount = uint(max(introConst.sunColor.w, 0.0f) + 0.5f);
    if (texCount == 0u)
    {
        return true;
    }
    uint instCount = 0u, instStride = 0u;
    introInstances.GetDimensions(instCount, instStride);
    if (instanceId >= instCount)
    {
        return true;
    }
    const RTMaterialData mat = introMaterials[instanceId];
    const uint alphaMode = uint(mat.alphaAndWorkflow.y + 0.5f);
    if (alphaMode == 0u)
    {
        return true;
    }
    if (alphaMode == 2u)
    {
        return false; // transparent blend geometry does not block opaque/shadow rays
    }
    float alpha = mat.baseColorFactor.a;
    const int baseTex = mat.textureIndices0.x;
    if (baseTex >= 0 && uint(baseTex) < texCount && uint(baseTex) < kRTBindlessMaterialTextureCapacity)
    {
        const RTInstance inst = introInstances[instanceId];
        const float2 uv = rtInterpolateUV(inst, primIndex, bary, introVertexArena, introIndexArena);
        alpha *= introBindlessTextures[NonUniformResourceIndex(uint(baseTex))]
                     .SampleLevel(introLinear, uv, 1.0f).a;
    }
    return alpha >= mat.alphaAndWorkflow.x;
}

IntroHit introTraceClosest(float3 origin, float3 dir, uint bounce)
{
    IntroHit h;
    h.hit = false;
    h.t = 1e9;
    h.instance = 0u;
    h.position = float3(0.0, 0.0, 0.0);
    h.geoNormal = float3(0.0, 1.0, 0.0);
    h.shadingNormal = float3(0.0, 1.0, 0.0);
    h.albedo = float3(0.0, 0.0, 0.0);
    h.emissive = float3(0.0, 0.0, 0.0);
    h.roughness = 1.0;
    h.metallic = 0.0;

    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = dir;
    ray.TMin = 0.0;
    ray.TMax = 1.0e4;
    // RayQuery stays local to this function: MSC requires it.
    RayQuery<RAY_FLAG_NONE> q;
    q.TraceRayInline(introScene, RAY_FLAG_NONE, 0xFF, ray);
    while (q.Proceed())
    {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
        {
            if (introAcceptAlphaTest(q.CandidateInstanceID(), q.CandidatePrimitiveIndex(),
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
    h.instance = q.CommittedInstanceID();
    h.position = origin + dir * h.t;

    const RTInstance inst = introInstances[h.instance];
    const uint primIndex = q.CommittedPrimitiveIndex();
    const float2 bary = q.CommittedTriangleBarycentrics();
    h.geoNormal = introTriangleGeoNormal(inst, primIndex, dir);
    float3 shadeN;
    float2 uv;
    rtInterpolateNormalAndUV(inst, primIndex, bary, dir,
                             introVertexArena, introIndexArena, shadeN, uv);
    if (dot(shadeN, h.geoNormal) < 0.0f)
    {
        shadeN = -shadeN;
    }
    h.shadingNormal = shadeN;

    h.albedo = saturate(inst.baseColor.rgb);
    h.metallic = saturate(inst.material.x);
    h.roughness = clamp(inst.material.y, 0.045, 1.0);
    h.emissive = max(inst.emissive.rgb, float3(0.0, 0.0, 0.0)) * max(inst.material.z, 0.0);

    const uint furnaceMode = uint(max(introConst.cameraPosition.w, 0.0f) + 0.5f);
    if (furnaceMode >= 1u)
    {
        h.albedo = (furnaceMode >= 2u) ? float3(1.0f, 0.25f, 0.25f) : float3(1.0f, 1.0f, 1.0f);
        h.metallic = 0.0f;
        h.roughness = 1.0f;
        h.emissive = float3(0.0f, 0.0f, 0.0f);
        return h;
    }

    const uint texCount = uint(max(introConst.sunColor.w, 0.0f) + 0.5f);
    if (texCount > 0u)
    {
        const RTMaterialData mat = introMaterials[h.instance];
        const float mip = bounce == 0u ? 0.0f : rtComputeRayConeMip(h.t, 0.5f);

        const int baseTex = mat.textureIndices0.x;
        if (baseTex >= 0 && uint(baseTex) < texCount && uint(baseTex) < kRTBindlessMaterialTextureCapacity)
        {
            const float3 texRgb = introBindlessTextures[NonUniformResourceIndex(uint(baseTex))]
                                      .SampleLevel(introLinear, uv, mip).rgb;
            h.albedo = saturate(texRgb * mat.baseColorFactor.rgb);
        }
        else
        {
            h.albedo = saturate(mat.baseColorFactor.rgb);
        }

        const uint workflow = uint(mat.alphaAndWorkflow.z + 0.5f);
        // Match shader.gbuffer.slang exactly even when metallicRoughnessTextureIndex < 0:
        // specular-glossiness materials (workflow == 1) have metallic = 0 and roughness = 1 - gloss.
        h.metallic = (workflow == 1u) ? 0.0f : saturate(mat.pbrFactors.x);
        h.roughness = clamp((workflow == 1u) ? (1.0f - mat.pbrFactors.y) : mat.pbrFactors.y, 0.045f, 1.0f);

        const int mrTex = mat.textureIndices0.z;
        if (mrTex >= 0 && uint(mrTex) < texCount && uint(mrTex) < kRTBindlessMaterialTextureCapacity)
        {
            const float4 mr = introBindlessTextures[NonUniformResourceIndex(uint(mrTex))]
                                  .SampleLevel(introLinear, uv, mip);
            if (workflow == 1u)
            {
                h.metallic = 0.0f;
                h.roughness = clamp(1.0f - mr.a * mat.pbrFactors.y, 0.045f, 1.0f);
            }
            else
            {
                h.metallic = saturate(mr.b * mat.pbrFactors.x);
                h.roughness = clamp(mr.g * mat.pbrFactors.y, 0.045f, 1.0f);
            }
        }

        const int emTex = mat.textureIndices1.x;
        if (emTex >= 0 && uint(emTex) < texCount && uint(emTex) < kRTBindlessMaterialTextureCapacity)
        {
            h.emissive = max(introBindlessTextures[NonUniformResourceIndex(uint(emTex))]
                                 .SampleLevel(introLinear, uv, mip).rgb * mat.emissiveFactor.rgb,
                             float3(0.0, 0.0, 0.0)) * max(mat.emissiveFactor.a, 0.0f);
        }
    }
    return h;
}

bool introTraceVisibility(float3 origin, float3 dir, float tmin, float tmax)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = dir;
    ray.TMin = tmin;
    ray.TMax = tmax;
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER> q;
    q.TraceRayInline(introScene,
        RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER, 0xFF, ray);
    while (q.Proceed())
    {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
        {
            if (introAcceptAlphaTest(q.CandidateInstanceID(), q.CandidatePrimitiveIndex(),
                                     q.CandidateTriangleBarycentrics()))
            {
                q.CommitNonOpaqueTriangleHit();
            }
        }
    }
    return q.CommittedStatus() == COMMITTED_NOTHING;
}

// One gathered sample for this pixel.
float3 introGatherSample(uint2 pixel, IntroRng rng, IntroReferenceParams policy)
{
    const float2 uv = (float2(pixel) + introRngNext2(rng)) * introConst.extentAndInv.zw;
    const float tanHalfFov = introConst.cameraForward.w;
    // tid.y = 0 is the top row of the texture on every backend; map top -> +up (cross(right, forward)).
    const float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    const float3 dir = normalize(introConst.cameraForward.xyz
                                 + introConst.cameraRight.xyz * (ndc.x * tanHalfFov * introConst.cameraRight.w)
                                 + cross(introConst.cameraRight.xyz, introConst.cameraForward.xyz)
                                       * (ndc.y * tanHalfFov));
    const float3 origin = introConst.cameraPosition.xyz;

    float3 radiance = float3(0.0, 0.0, 0.0);
    float3 throughput = float3(1.0, 1.0, 1.0);
    float3 rayOrigin = origin;
    float3 rayDir = dir;
    uint diffuseBounces = 0u;

    const bool furnaceActive = uint(max(introConst.cameraPosition.w, 0.0f) + 0.5f) >= 1u;
    // Diagnostic (MGIP_REF_TERMS): disables individual transport terms so a parity gap can be
    // attributed to a term instead of guessed. 0 = all terms on.
    const uint termMask = uint(max(introConst.params2.z, 0.0f) + 0.5f);
    const bool useSunNee = (termMask & 1u) == 0u;
    const bool useLocalLights = (termMask & 2u) == 0u;
    const bool useSunSpecular = (termMask & 4u) == 0u;
    // Diagnostic: restrict local-light NEE to the primary vertex (params3.z), used to split the reference
    // into the same primary/secondary lanes the real-time ablation reports.
    const uint localNeePrimaryOnly = uint(max(introConst.params3.z, 0.0f) + 0.5f);

    for (uint bounce = 0u; bounce < policy.maxBounces; ++bounce)
    {
        const IntroHit h = introTraceClosest(rayOrigin, rayDir, bounce);
        if (!h.hit)
        {
            radiance += throughput * introEnvironmentRadiance(rayDir);
            break;
        }

        const float3 V = -rayDir;
        const float3 N = h.shadingNormal;
        const float NdotV = max(dot(N, V), 1e-4f);
        const float3 F0 = furnaceActive
            ? float3(0.0f, 0.0f, 0.0f)
            : lerp(float3(0.04f, 0.04f, 0.04f), h.albedo, h.metallic);
        const float alpha = max(h.roughness * h.roughness, 0.002f);

        // Sun NEE with one visibility ray: full PBR (Lambertian + GGX microfacet specular)
        // matching shader.light.slang / rt_direct_light.slang.
        const float3 sunCenterDir = normalize(introConst.sunDirection.xyz);
        // Same sun model as the real-time direct path: a disc of angular radius `sunAngularRadius`. One
        // cone sample per path is unbiased (the accumulator averages it), and it reproduces the soft
        // shadow edge and the widened specular lobe the real-time path gets from `evalGGXSpecular`'s
        // minLobeWidth without touching the diffuse response.
        const float sunRadius = max(introConst.params3.x, 0.0f);
        const float3 sunDir = sunRadius > 0.0f
            ? introSampleSunCone(sunCenterDir, sunRadius, introRngNext2(rng))
            : sunCenterDir;
        const float ndotl = saturate(dot(N, sunDir));
        if (useSunNee && ndotl > 0.0f && dot(h.geoNormal, sunCenterDir) > 0.0f
            && introConst.sunDirection.w > 0.0f)
        {
            const float3 shadowOrigin = introOffsetRay(h.position, h.geoNormal);
            if (introTraceVisibility(shadowOrigin, sunDir, 1e-4f, 1.0e4f))
            {
                const float3 H = normalize(V + sunDir);
                const float NdotH = saturate(dot(N, H));
                const float VdotH = saturate(dot(V, H));
                const float3 F = furnaceActive ? float3(0.0f, 0.0f, 0.0f) : introSchlickFresnel(F0, VdotH);
                const float3 kD = (float3(1.0f, 1.0f, 1.0f) - F) * (1.0f - h.metallic);
                const float3 diffBrdf = kD * h.albedo * (1.0f / kIntroPi);

                float3 specBrdf = float3(0.0f, 0.0f, 0.0f);
                if (!furnaceActive && useSunSpecular)
                {
                    // minLobeWidth == sunAngularRadius, exactly as evalGGXSpecular does it, so a
                    // near-mirror surface cannot produce a firefly the real-time path would not also
                    // produce (and vice versa).
                    const float a2 = max(alpha, sunRadius) * max(alpha, sunRadius);
                    const float denom = NdotH * NdotH * (a2 - 1.0f) + 1.0f;
                    const float D = a2 / max(kIntroPi * denom * denom, 1e-6f);
                    const float G = introSmithGGXG2(max(alpha, sunRadius), NdotV, ndotl);
                    specBrdf = (D * G * F) / max(4.0f * NdotV * ndotl, 1e-4f);
                }

                radiance += throughput * (diffBrdf + specBrdf) * introConst.sunColor.rgb
                    * (introConst.sunDirection.w * ndotl);
            }
        }

        // Local analytic lights (point + spot) use the same estimator as the SHaRC training pass:
        // one uniform pick from (point ++ spot), one visibility ray, 1/pickPdf. The real-time kernels
        // replace the uniform pick with a RIS reservoir, so the reference is the unbiased ground truth
        // that reservoir is validated against (FR-003).
        if (!furnaceActive && useLocalLights && (localNeePrimaryOnly == 0u || bounce == 0u))
        {
            // Same RIS estimator the SHaRC training pass runs (intro_hit_lighting.slang), so a
            // converged reference and a trained cache agree on local-light energy (FR-003).
            const float3 Hdiffuse =
                (float3(1.0f, 1.0f, 1.0f) - introSchlickFresnel(F0, NdotV)) * (1.0f - h.metallic);
            const IntroLocalLightSample localSample = introPickLocalLight(
                introPointLights, introSpotLights,
                uint(max(introConst.params2.x, 0.0f) + 0.5f),
                uint(max(introConst.params2.y, 0.0f) + 0.5f),
                rng, h.position, N, h.geoNormal, Hdiffuse * h.albedo);
            if (localSample.valid)
            {
                const float3 shadowOrigin = introLocalLightShadowOrigin(
                    h.position, h.geoNormal, localSample.direction, 0.002f);
                const float localVis = introTraceVisibility(
                    shadowOrigin, localSample.direction, 1e-4f, localSample.distance) ? 1.0f : 0.0f;
                radiance += throughput * introLocalLightContribution(
                    localSample, Hdiffuse * h.albedo, localVis);
                // Specular lobe for the local light. The real-time direct pass evaluates
                // `evalGGXSpecular` for every local-light candidate, while this reference used the
                // Lambertian term only - which is why a 128-light scene read +17% against it
                // (verification.md, E4): the reference was missing the highlight energy, not the
                // real-time path over-counting it.
                const float3 Ll = localSample.direction;
                const float ndlL = saturate(dot(N, Ll));
                if (ndlL > 0.0f)
                {
                    const float3 Hl = normalize(V + Ll);
                    const float nDotHl = saturate(dot(N, Hl));
                    const float vDotHl = saturate(dot(V, Hl));
                    const float3 Fl = furnaceActive
                        ? float3(0.0f, 0.0f, 0.0f) : introSchlickFresnel(F0, vDotHl);
                    const float a2l = alpha * alpha;
                    const float denomL = nDotHl * nDotHl * (a2l - 1.0f) + 1.0f;
                    const float Dl = a2l / max(kIntroPi * denomL * denomL, 1e-6f);
                    const float Gl = introSmithGGXG2(alpha, NdotV, ndlL);
                    const float3 specBrdfL = (Dl * Gl * Fl) / max(4.0f * NdotV * ndlL, 1e-4f);
                    radiance += throughput * specBrdfL * localSample.radiance
                        * (ndlL * localSample.weight) * localVis;
                }
            }
        }

        // Emitter radiance is gathered by the area-light NEE below when the emitter list is populated;
        // adding it again when a path happens to hit the emitter would count it twice (NEE + BSDF
        // sampling). Measured on the emitter room before this gate: 0.3133 against 0.1556, i.e. exactly
        // the 2x of double counting.
        const uint emissiveCountForHit = uint(max(introConst.params3.y, 0.0f) + 0.5f);
        if (furnaceActive || emissiveCountForHit == 0u)
        {
            radiance += throughput * h.emissive;
        }

        // --- Emissive area lights (P0-2, FR-003/FR-010) -----------------------------------------
        // Without this the reference (and every real-time step) only sees an emitter when a path
        // happens to hit it, which in a room lit by one ceiling panel means almost never. One
        // emitter instance is picked uniformly, one of its triangles uniformly, and a point uniformly
        // on that triangle; the estimator is f * L_e * V * cos_l * cos_s / (pdf_area * dist^2) with
        // pdf_area = 1 / (instanceCount * triangleCount * area).
        const uint emissiveCount = emissiveCountForHit;
        if (!furnaceActive && emissiveCount > 0u)
        {
            const uint emitterIndex =
                min(uint(introRngNext(rng) * float(emissiveCount)), emissiveCount - 1u);
            const IntroEmissiveLight emitter = introEmissiveLights[emitterIndex];
            const uint emitterInstance = emitter.meta.x;
            const uint triangleCount = emitter.meta.y;
            if (triangleCount > 0u)
            {
                const uint tri = min(uint(introRngNext(rng) * float(triangleCount)), triangleCount - 1u);
                const RTInstance eInst = introInstances[emitterInstance];
                if ((eInst.geometry.w & 1u) != 0u)
                {
                    const uint indexBase = eInst.geometry.y + tri * 12u;
                    const uint stride = eInst.geometry.z;
                    const uint vbase = eInst.geometry.x;
                    const uint i0 = introIndexArena.Load(indexBase);
                    const uint i1 = introIndexArena.Load(indexBase + 4u);
                    const uint i2 = introIndexArena.Load(indexBase + 8u);
                    const float3 p0 = asfloat(introVertexArena.Load3(vbase + i0 * stride));
                    const float3 p1 = asfloat(introVertexArena.Load3(vbase + i1 * stride));
                    const float3 p2 = asfloat(introVertexArena.Load3(vbase + i2 * stride));
                    const float3 e1 = p1 - p0;
                    const float3 e2 = p2 - p0;
                    const float3 crossE = cross(e1, e2);
                    const float twiceArea = length(crossE);
                    if (twiceArea > 1e-10f)
                    {
                        // Uniform barycentric sample (sqrt warp keeps it uniform on the triangle).
                        const float ru = introRngNext(rng);
                        const float rv = introRngNext(rng);
                        const float su = sqrt(ru);
                        const float b0 = 1.0f - su;
                        const float b1 = su * (1.0f - rv);
                        const float b2 = su * rv;
                        const float3 lightPoint = p0 * b0 + p1 * b1 + p2 * b2;
                        float3 lightNormal = crossE / twiceArea;
                        const float3 toLight = lightPoint - h.position;
                        const float distSq = max(dot(toLight, toLight), 1e-6f);
                        const float dist = sqrt(distSq);
                        const float3 L = toLight / dist;
                        if (dot(lightNormal, -L) < 0.0f)
                        {
                            lightNormal = -lightNormal; // two-sided emitter
                        }
                        const float cosLight = saturate(dot(lightNormal, -L));
                        const float cosSurface = saturate(dot(N, L));
                        if (cosLight > 1e-4f && cosSurface > 0.0f && dot(h.geoNormal, L) > 0.0f)
                        {
                            const float3 shadowOrigin = introOffsetRay(h.position, h.geoNormal);
                            if (introTraceVisibility(shadowOrigin, L, 1e-4f, dist - 1e-3f))
                            {
                                const float3 Hl = normalize(V + L);
                                const float VdotHl = saturate(dot(V, Hl));
                                const float3 Fl = furnaceActive
                                    ? float3(0.0f, 0.0f, 0.0f) : introSchlickFresnel(F0, VdotHl);
                                const float3 kDl = (float3(1.0f, 1.0f, 1.0f) - Fl) * (1.0f - h.metallic);
                                const float3 diffL = kDl * h.albedo * (1.0f / kIntroPi);
                                const float NdotHl = saturate(dot(N, Hl));
                                const float a2l = alpha * alpha;
                                const float denomL = NdotHl * NdotHl * (a2l - 1.0f) + 1.0f;
                                const float Dl = a2l / max(kIntroPi * denomL * denomL, 1e-6f);
                                const float Gl = introSmithGGXG2(alpha, NdotV, cosSurface);
                                const float3 specL = (Dl * Gl * Fl) / max(4.0f * NdotV * cosSurface, 1e-4f);
                                const float area = 0.5f * twiceArea;
                                const float pdfArea =
                                    1.0f / (float(emissiveCount) * float(triangleCount) * area);
                                // Contribution: it's an integral over area, so multiply by the pdf
                                // in area measure, then convert with the solid-angle Jacobian.
                                const float3 contribution = (diffL + specL) * emitter.emissive.xyz
                                    * (cosSurface * cosLight / (distSq * pdfArea));
                                radiance += throughput * contribution;
                            }
                        }
                    }
                }
            }
        }

        // Continuation: furnace mode stays pure Lambertian for the exact E = pi identity;
        // normal rendering selects specular (VNDF GGX) vs diffuse (cosine) via Fresnel-weighted
        // lobe probability matching the realtime PBR material model.
        rayOrigin = introOffsetRay(h.position, h.geoNormal);
        const float2 bounceU = introRngNext2(rng);

        if (furnaceActive)
        {
            throughput *= h.albedo;
            rayDir = introCosineHemisphere(bounceU, N);
            if (dot(rayDir, h.geoNormal) <= 0.0f)
            {
                rayDir = introCosineHemisphere(bounceU, h.geoNormal);
            }
            ++diffuseBounces;
        }
        else if (introConst.params2.w > 0.5f)
        {
            // Diagnostic only (MGIP_REF_FORCE_DIFFUSE=1): the specular lobe is skipped and the
            // throughput is the pure cosine albedo chain, i.e. exactly the transport the real-time
            // diffuse kernels trace past the primary vertex.
            float3 L = introCosineHemisphere(bounceU, N);
            if (dot(L, h.geoNormal) <= 0.0f)
            {
                L = introCosineHemisphere(bounceU, h.geoNormal);
            }
            throughput *= h.albedo * (1.0f - h.metallic);
            rayDir = L;
            ++diffuseBounces;
        }
        else
        {
            const float3 Fview = introSchlickFresnel(F0, NdotV);
            const float3 diffReflect = h.albedo * (1.0f - h.metallic) * (float3(1.0f, 1.0f, 1.0f) - Fview);
            const float specWeight = max(Fview.r, max(Fview.g, Fview.b));
            const float diffWeight = max(diffReflect.r, max(diffReflect.g, diffReflect.b));
            const float totalWeight = specWeight + diffWeight;
            if (totalWeight <= 1e-6f)
            {
                break;
            }
            const float specProb = (diffWeight <= 1e-5f)
                ? 1.0f
                : clamp(specWeight / totalWeight, 0.05f, 0.95f);

            const float uLobe = introRngNext(rng);
            if (uLobe < specProb)
            {
                float3 T, B;
                introBranchlessONB(N, T, B);
                const float3 Ve = float3(dot(V, T), dot(V, B), NdotV);
                const float3 Hlocal = introSampleVNDF(bounceU, Ve, N, alpha);
                const float3 H = normalize(T * Hlocal.x + B * Hlocal.y + N * Hlocal.z);
                const float3 L = 2.0f * dot(V, H) * H - V;
                const float NdotL = dot(N, L);
                if (NdotL <= 1e-4f || dot(h.geoNormal, L) <= 1e-4f)
                {
                    break;
                }
                const float VdotH = saturate(dot(V, H));
                const float3 Fs = introSchlickFresnel(F0, VdotH);
                const float g2OverG1 = introSmithGGXG2OverG1v(alpha, NdotV, NdotL);
                throughput *= (Fs * g2OverG1) / specProb;
                rayDir = L;
            }
            else
            {
                float3 L = introCosineHemisphere(bounceU, N);
                if (dot(L, h.geoNormal) <= 0.0f)
                {
                    L = introCosineHemisphere(bounceU, h.geoNormal);
                }
                const float3 H = normalize(V + L);
                const float VdotH = saturate(dot(V, H));
                const float3 Fd = introSchlickFresnel(F0, VdotH);
                throughput *= (h.albedo * (1.0f - h.metallic) * (float3(1.0f, 1.0f, 1.0f) - Fd))
                    / max(1.0f - specProb, 1e-4f);
                rayDir = L;
                ++diffuseBounces;
            }
        }

        if (introPathFinished(bounce + 1u, diffuseBounces, policy))
        {
            // Analytic 1-vertex furnace closure (SC-003): only active when furnaceMode != 0.
            // Normal rendering must never add unoccluded sky on max-bounce termination.
            if (furnaceActive)
            {
                radiance += throughput * introEnvironmentRadiance(rayDir);
            }
            break;
        }
        if (max(throughput.r, max(throughput.g, throughput.b)) < 0.01f)
        {
            break;
        }
    }
    return radiance;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void CS_ReferencePathTrace(uint3 tid : SV_DispatchThreadID)
{
    const uint2 extent = uint2(introConst.extentAndInv.xy + 0.5);
    if (tid.x >= extent.x || tid.y >= extent.y)
    {
        return;
    }

    IntroReferenceParams policy;
    policy.accumulatedSamples = uint(introConst.params0.x + 0.5);
    policy.maxBounces = uint(max(introConst.params0.y, 1.0));
    policy.maxDiffuseBounces = uint(max(introConst.params0.z, 1.0));
    policy.fireflyClampThreshold = introConst.params1.x;
    policy.restartedThisFrame = uint(introConst.params0.w + 0.5);

    // Gather a block of samples in fp32 registers and merge once. The accumulator target is
    // rgba16Sfloat: merging a single sample with weight 1/(n+1) stops being representable once n reaches
    // a few thousand, which silently froze/drifted the "converged" reference (see
    // render/rt/intro/ReferencePathTracer.h, kReferenceSamplesPerDispatch). With a block merge the weight
    // is N/(n+N), N times larger, so the same target stays accurate for the sample counts this pipeline
    // compares against.
    const uint blockSize = max(uint(introConst.params1.y + 0.5f), 1u);
    float3 blockSum = float3(0.0f, 0.0f, 0.0f);
    for (uint k = 0u; k < blockSize; ++k)
    {
        IntroReferenceParams samplePolicy = policy;
        samplePolicy.accumulatedSamples = policy.accumulatedSamples + k;
        IntroRng rng;
        introRngInit(rng, tid.xy, samplePolicy.accumulatedSamples, 0u);
        blockSum += introClampFirefly(introGatherSample(tid.xy, rng, samplePolicy),
                                      samplePolicy.fireflyClampThreshold);
    }
    const float3 blockMean = blockSum * (1.0f / float(blockSize));
    const float3 previous = introAccum[tid.xy].rgb;
    float3 merged;
    if (policy.restartedThisFrame != 0u || policy.accumulatedSamples == 0u)
    {
        merged = blockMean;
    }
    else
    {
        const float w = float(blockSize) / float(policy.accumulatedSamples + blockSize);
        merged = lerp(previous, blockMean, w);
    }
    introAccum[tid.xy] = float4(max(merged, float3(0.0f, 0.0f, 0.0f)), 1.0);
}
