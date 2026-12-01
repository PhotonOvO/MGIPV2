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
#include "intro_reference.slang"

// Binding layout follows the MSC root-signature ABI the other RT kernels use: one descriptor table
// per resource kind, each enumerated 0..N-1 inside its own space (space 0 SRV, 1 UAV, 2 sampler, 3 CBV).
// rhi/metal/MetalMscDescriptorBridge builds exactly these four tables, so:
//   SRV  0 scene TLAS, 1 instance records (RTInstance), 2 environment, 3 grouped lights,
//        4 vertex arena, 5 index arena, 6 material records (RTMaterialData),
//        16..527 bindless material textures
//   UAV  0 accumulation
//   SMP  0 linear sampler
// and the C++ side must mirror that order in its ArgumentLayouts. A mismatch here is silent at
// runtime - the dispatch succeeds and reads whatever happens to be in the slot.
[[vk::binding(0, 0)]]  RaytracingAccelerationStructure introScene       DEMO_REGISTER(t0);
[[vk::binding(1, 0)]]  StructuredBuffer<RTInstance>    introInstances   DEMO_REGISTER(t1);
[[vk::binding(2, 0)]]  Texture2D<float4>               introEnvironment DEMO_REGISTER(t2);
[[vk::binding(3, 0)]]  StructuredBuffer<float4>        introLights      DEMO_REGISTER(t3);
[[vk::binding(4, 0)]]  ByteAddressBuffer               introVertexArena DEMO_REGISTER(t4);
[[vk::binding(5, 0)]]  ByteAddressBuffer               introIndexArena  DEMO_REGISTER(t5);
[[vk::binding(6, 0)]]  StructuredBuffer<RTMaterialData> introMaterials  DEMO_REGISTER(t6);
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
    float4 params1;             // x = fireflyThreshold, y = sunAngularRadius, z = lightCount, w = envIntensity
    float4 extentAndInv;        // xy = extent, zw = 1/extent
};
[[vk::push_constant]] ConstantBuffer<IntroReferenceConstants> introConst;

float2 introDirectionToEquirect(float3 d)
{
    d = normalize(d);
    const float u = atan2(d.z, d.x) / (2.0 * kIntroPi) + 0.5;
    const float v = asin(clamp(d.y, -1.0, 1.0)) / kIntroPi + 0.5;
    return float2(u, 1.0 - v);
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

        const int mrTex = mat.textureIndices0.z;
        if (mrTex >= 0 && uint(mrTex) < texCount && uint(mrTex) < kRTBindlessMaterialTextureCapacity)
        {
            const float4 mr = introBindlessTextures[NonUniformResourceIndex(uint(mrTex))]
                                  .SampleLevel(introLinear, uv, mip);
            const uint workflow = uint(mat.alphaAndWorkflow.z + 0.5f);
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

    for (uint bounce = 0u; bounce < policy.maxBounces; ++bounce)
    {
        const IntroHit h = introTraceClosest(rayOrigin, rayDir, bounce);
        if (!h.hit)
        {
            radiance += throughput * introEnvironmentRadiance(rayDir);
            break;
        }

        // Sun NEE with one visibility ray, divided by its selection probability (1 for the sun).
        const float3 sunDir = normalize(introConst.sunDirection.xyz);
        const float ndotl = saturate(dot(h.shadingNormal, sunDir));
        if (ndotl > 0.0 && dot(h.geoNormal, sunDir) > 0.0 && introConst.sunDirection.w > 0.0)
        {
            const float3 shadowOrigin = introOffsetRay(h.position, h.geoNormal);
            if (introTraceVisibility(shadowOrigin, sunDir, 1e-4, 1.0e4))
            {
                radiance += throughput * h.albedo * (1.0 / kIntroPi) * introConst.sunColor.rgb
                    * (introConst.sunDirection.w * ndotl);
            }
        }

        radiance += throughput * h.emissive;

        // Cosine-weighted continuation around the shading normal, kept strictly above the
        // geometric plane so rays cannot plunge back into the triangle they just hit.
        throughput *= h.albedo;
        rayOrigin = introOffsetRay(h.position, h.geoNormal);
        const float2 bounceU = introRngNext2(rng);
        rayDir = introCosineHemisphere(bounceU, h.shadingNormal);
        if (dot(rayDir, h.geoNormal) <= 0.0)
        {
            rayDir = introCosineHemisphere(bounceU, h.geoNormal);
        }
        ++diffuseBounces;

        if (introPathFinished(bounce + 1u, diffuseBounces, policy))
        {
            // Analytic 1-vertex furnace closure (SC-003): only active when furnaceMode != 0.
            // Normal rendering must never add unoccluded sky on max-bounce termination.
            if (uint(max(introConst.cameraPosition.w, 0.0f) + 0.5f) >= 1u)
            {
                radiance += throughput * introEnvironmentRadiance(rayDir);
            }
            break;
        }
        if (max(throughput.r, max(throughput.g, throughput.b)) < 0.01)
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

    IntroRng rng;
    introRngInit(rng, tid.xy, policy.accumulatedSamples, 0u);

    const float3 sample = introClampFirefly(introGatherSample(tid.xy, rng, policy),
                                            policy.fireflyClampThreshold);
    const float3 previous = introAccum[tid.xy].rgb;
    introAccum[tid.xy] = float4(introAccumulateSample(previous, sample, policy), 1.0);
}
