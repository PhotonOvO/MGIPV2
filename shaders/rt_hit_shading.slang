// rt_hit_shading.slang — shared textured hit-point shading + Alpha-Test RayQuery
// helpers for RTGI diffuse and RT specular reflection kernels.
//
// Compiled Slang -> HLSL (cs_6_5) -> DXC -> MSC inline RayQuery. Root signature:
//   SRV t0..t527 (t0..t15 core + t16..t527 bindless material textures),
//   UAV u0..u3, sampler s0..s4, CBV b0.
#ifndef RT_HIT_SHADING_SLANG
#define RT_HIT_SHADING_SLANG

#include "rt_common.slang"
#include "rt_transport.slang"
#include "intro/intro_sharc_common.slang"

// --- Shared resource layout --------------------------------------------------
[[vk::binding(0, 0)]]  Texture2D<float4> environmentTex   DEMO_REGISTER(t0); // equirect environment
[[vk::binding(1, 0)]]  Texture2D<float4> gbufferPacked    DEMO_REGISTER(t1); // oct normal, metallic, ao
[[vk::binding(2, 0)]]  Texture2D<float>  sceneDepth       DEMO_REGISTER(t2); // reverse-Z depth
[[vk::binding(3, 0)]]  RaytracingAccelerationStructure sceneAS DEMO_REGISTER(t10);
[[vk::binding(4, 0)]]  StructuredBuffer<RTInstance> instanceShading DEMO_REGISTER(t3);
[[vk::binding(5, 0)]]  Texture2D<float4> gbuffer0         DEMO_REGISTER(t4); // baseColor + roughness
[[vk::binding(6, 0)]]  ByteAddressBuffer vertexArena      DEMO_REGISTER(t5);
[[vk::binding(7, 0)]]  ByteAddressBuffer indexArena       DEMO_REGISTER(t6);
[[vk::binding(8, 0)]]  StructuredBuffer<LightData> rtPointLightBuffer DEMO_REGISTER(t7);
[[vk::binding(9, 0)]]  StructuredBuffer<LightData> rtSpotLightBuffer  DEMO_REGISTER(t8);
[[vk::binding(10, 0)]] Texture2D<float4> prevHDRTex       DEMO_REGISTER(t9); // multi-bounce feedback
[[vk::binding(11, 0)]] Texture2D<float>  prevDepthTex     DEMO_REGISTER(t11);
[[vk::binding(12, 0)]] StructuredBuffer<RTMaterialData> rtMaterials DEMO_REGISTER(t12);
[[vk::binding(13, 0)]] StructuredBuffer<uint> activeReflectionTiles DEMO_REGISTER(t13);
[[vk::binding(14, 0)]] StructuredBuffer<float4> radianceCacheRead DEMO_REGISTER(t14);
[[vk::binding(15, 0)]] StructuredBuffer<uint> sharcHashEntries DEMO_REGISTER(t15);
// P0-2 emissive-instance list (see render/scene/GPUGeometryMaterialDB.h). float4+uvec4 only so the MSL
// and HLSL strides agree.
struct RTEmissiveLight
{
    float4 emissive;   // rgb = emitted radiance
    uint4 meta;        // x = instanceId, y = triangleCount
};
// Register 528 = after the 512-entry bindless array at t16, which occupies t16..t527.
[[vk::binding(528, 0)]] StructuredBuffer<RTEmissiveLight> rtEmissiveLights DEMO_REGISTER(t528);
[[vk::binding(16, 0)]] Texture2D<float4> rtBindlessTextures[kRTBindlessMaterialTextureCapacity] DEMO_REGISTER(t16);

[[vk::binding(0, 2)]] SamplerState linearSampler          DEMO_REGISTER(s0);
[[vk::binding(0, 1)]] RWTexture2D<float4> rtgiOut         DEMO_REGISTER(u0);
[[vk::binding(1, 1)]] RWStructuredBuffer<float4> radianceCacheWrite DEMO_REGISTER(u1);
// Hybrid telemetry (feature 002 T035): one 16-word counter block shared by both trace kernels.
// Word indices mirror render/rt/RTHybridTelemetry.h (HybridTelemetryCounter).
[[vk::binding(2, 1)]] RWStructuredBuffer<uint> hybridTelemetry DEMO_REGISTER(u2);

static const uint kRTTelTracedDiffuse  = 0u;
static const uint kRTTelTracedSpecular = 1u;
static const uint kRTTelSharcQueries   = 2u;
static const uint kRTTelSharcHits      = 3u;
static const uint kRTTelStageRecorded  = 4u;
static const uint kRTTelStageEarlyOut  = 5u;
static const uint kRTTelSharcEvictions = 6u;

void rtTelemetryAdd(uint index, uint value)
{
    uint previous;
    InterlockedAdd(hybridTelemetry[index], value, previous);
}

struct RTGIParams
{
    float4x4 viewProjection;
    float4x4 inverseViewProjection;
    float4 cameraPosition;     // xyz = camera world position
    float4 sunDirection;       // xyz = normalized direction TO the sun, w = sun intensity
    float4 sunColor;           // rgb = sun radiance
    float4 extentAndInvExtent; // xy = pixel extent, zw = 1/extent
    float4 params0;            // x = maxDistance, y = raysPerPixel, z = intensity, w = frameIndex
    float4 params1;            // x = normalBias, y = hitBias, z = environmentIntensity, w = emitOnly
    float4x4 prevViewProjection;
    float4 params2;            // x = instanceCount, y = pointLightCount, z = spotLightCount, w = maxLocalLights
    float4 params3;            // x = reflectionRoughnessCutoff, y = multiBounceIntensity, z = flags, w = resolutionScale
    float4 params4;            // x = near plane, y = texturedHitShadingEnabled (1=on, 0=furnace override), z = bindlessTexCount, w = radiance cache frame tag
    // Unified indirect (feature 002, T027). x = diffuse rays/px, y = specular rays/px,
    // z/w reserved so a stochastic-lobe variant needs no further ABI change.
    // z = emissive instance count for area-light NEE (P0-2); 0 disables it and keeps hit emission.
    float4 params5;
};
[[vk::push_constant]] ConstantBuffer<RTGIParams> rtgiParams;

// params3.z flags
static const uint kRTGIFlagMultiBounce  = 1u;
static const uint kRTGIFlagLocalLights  = 2u;
static const uint kRTGIFlagEmissive     = 4u;
static const uint kRTGIFlagSunShadow    = 8u;
// Traces one extra indirect ray from the primary hit point. Screen-space feedback
// (kRTGIFlagMultiBounce) cannot cover enclosed interiors -- most secondary hits are
// hidden from the camera and get rejected -- so this is the only way to obtain real
// higher-order bounce energy there. params1.w carries the per-primary-ray probability.
static const uint kRTGIFlagSecondBounce  = 16u;
// Environment (sky) next-event estimation at every vertex, with a visibility ray. Without it an
// interior vertex has no NEE at all (the sun is occluded and there are no local lights), so every
// additional bounce only multiplies throughput by albedo and the path loses energy - measured as
// bounce 2/3/4 giving p50 -27.7% / -30.0% / -29.5% against the reference, i.e. more bounces made the
// image darker instead of brighter.
static const uint kRTGIFlagSkyNee        = 32u;
// Diagnostic: write saturate(dot(N, sunDir)) into .r and the sun visibility into .g for the primary
// surface, so "the reference lights it but we do not" can be attributed to the normal or to the
// occlusion ray. Enabled from the CPU with MGIP_RTGI_DEBUG=12.
static const uint kRTGIFlagSunDiagnostic = 64u;
// Diagnostic (MGIP_HIT_SUN_NEE=0): removes the sun NEE at secondary hits only, so a parity gap can be
// attributed to that term instead of guessed.
static const uint kRTGIFlagHitSunNee    = 512u;
// Reflection kernel indirect tile-list dispatch (keeps params4.w free for radiance-cache tag).
static const uint kRTGIFlagIndirectTileDispatch = 128u;
// Step 5+ SHaRC logarithmic voxel hash cache active on t14 (resolved) + t15 (hashEntries).
static const uint kRTGIFlagUseSharc = 256u;

static const float kRTGITwoPi = 6.28318530718f;
static const float kRTGIPi    = 3.14159265359f;

// True when t14 holds the SHaRC resolved buffer instead of the legacy voxel radiance cache.
bool rtUsesSharcCache()
{
    return (uint(rtgiParams.params3.z + 0.5f) & kRTGIFlagUseSharc) != 0u;
}

// --- Screen-space / environment helpers -------------------------------------
float2 rtgiFramebufferUvToNdc(float2 uv)
{
    float2 ndc = uv * 2.0 - 1.0;
#if DEMO_FRAMEBUFFER_Y_FLIP
    ndc.y = -ndc.y;
#endif
    return ndc;
}

float2 rtgiNdcToFramebufferUv(float2 ndc)
{
    float2 uv = ndc * 0.5 + 0.5;
#if DEMO_FRAMEBUFFER_Y_FLIP
    uv.y = 1.0 - uv.y;
#endif
    return uv;
}

float2 rtgiDirectionToEquirectUV(float3 direction)
{
    float3 d = normalize(direction);
    float u = atan2(d.z, d.x) / kRTGITwoPi + 0.5f;
    float v = asin(clamp(d.y, -1.0f, 1.0f)) / kRTGIPi + 0.5f;
    // Clamp V away from 0/1 so a repeat sampler wraps longitude U seamlessly without pole wrap.
    return float2(u, clamp(1.0f - v, 0.0005f, 0.9995f));
}

float3 rtgiSampleEnvironment(float3 direction)
{
    float3 radiance = max(
        environmentTex.SampleLevel(linearSampler, rtgiDirectionToEquirectUV(direction), 0.0f).rgb,
        float3(0, 0, 0));
    return radiance * max(rtgiParams.params1.z, 0.0f);
}

float3 rtgiDecodeNormalOct(float2 encoded)
{
    float2 f = encoded * 2.0 - 1.0;
    float3 n = float3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
    if (n.z < 0.0)
    {
        float2 signNotZero = float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
        n.xy = (1.0 - abs(n.yx)) * signNotZero;
    }
    return normalize(n);
}

float3 rtgiReconstructWorldPosition(float2 uv, float depth)
{
    float4 clipPos = float4(rtgiFramebufferUvToNdc(uv), depth, 1.0);
    float4 worldPos = mul(rtgiParams.inverseViewProjection, clipPos);
    return worldPos.xyz / worldPos.w;
}

// Sampling the visible normals of an isotropic GGX distribution (Heitz 2018,
// "Sampling the GGX Distribution of Visible Normals"). Ve is the view direction
// in the local hemisphere frame (macroscopic normal = +z), alpha the GGX width.
// Shared by rt_reflection_trace.slang and intro_indirect_pt.slang (T027).
float3 rtgiSampleGGXVNDF(float3 Ve, float alpha, float u1, float u2)
{
    float3 Vh = normalize(float3(alpha * Ve.x, alpha * Ve.y, Ve.z));
    float lensq = Vh.x * Vh.x + Vh.y * Vh.y;
    float3 T1 = lensq > 0.0f ? float3(-Vh.y, Vh.x, 0.0f) * rsqrt(lensq) : float3(1, 0, 0);
    float3 T2 = cross(Vh, T1);
    float r = sqrt(u1);
    float phi = kRTGITwoPi * u2;
    float t1 = r * cos(phi);
    float t2 = r * sin(phi);
    float s = 0.5f * (1.0f + Vh.z);
    t2 = (1.0f - s) * sqrt(max(0.0f, 1.0f - t1 * t1)) + s * t2;
    float3 Nh = t1 * T1 + t2 * T2 + sqrt(max(0.0f, 1.0f - t1 * t1 - t2 * t2)) * Vh;
    return normalize(float3(alpha * Nh.x, alpha * Nh.y, max(0.0f, Nh.z)));
}

void rtgiBranchlessONB(float3 n, out float3 b1, out float3 b2)
{
    float sign = n.z >= 0.0 ? 1.0 : -1.0;
    float a = -1.0 / (sign + n.z);
    float b = n.x * n.y * a;
    b1 = float3(1.0 + sign * n.x * n.x * a, sign * b, -sign * n.x);
    b2 = float3(b, sign + n.y * n.y * a, -n.y);
}

uint rtgiHash(uint value)
{
    value = value * 747796405u + 2891336453u;
    value = ((value >> ((value >> 28u) + 4u)) ^ value) * 277803737u;
    return (value >> 22u) ^ value;
}

float rtgiRadicalInverse(uint bits)
{
    bits = (bits << 16u) | (bits >> 16u);
    bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
    bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
    bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
    bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
    return float(bits) * 2.3283064365386963e-10f;
}

float3 rtgiCosineHemisphere(float2 u, float3 n)
{
    float phi = kRTGITwoPi * u.x;
    float cosTheta = sqrt(saturate(1.0f - u.y));
    float sinTheta = sqrt(saturate(u.y));
    float3 b1, b2;
    rtgiBranchlessONB(n, b1, b2);
    return normalize(b1 * (cos(phi) * sinTheta) + b2 * (sin(phi) * sinTheta) + n * cosTheta);
}

// --- Inline RayQuery Alpha-Test candidate evaluation -------------------------
bool rtAcceptAlphaTestCandidate(uint instanceId, uint primIndex, float2 bary)
{
    const uint texCount = uint(rtgiParams.params4.z);
    if (rtgiParams.params4.y < 0.5f || texCount == 0u)
        return true;

    uint instCount = 0u, instStride = 0u;
    instanceShading.GetDimensions(instCount, instStride);
    if (instanceId >= instCount)
        return true;

    const RTMaterialData mat = rtMaterials[instanceId];
    const uint alphaMode = uint(mat.alphaAndWorkflow.y + 0.5f);
    if (alphaMode == 0u)
        return true;
    if (alphaMode == 2u)
        return false; // transparent blend geometry does not block opaque/shadow rays

    float alpha = mat.baseColorFactor.a;
    const int baseTex = mat.textureIndices0.x;
    if (baseTex >= 0 && uint(baseTex) < texCount && uint(baseTex) < kRTBindlessMaterialTextureCapacity)
    {
        const RTInstance inst = instanceShading[instanceId];
        const float2 uv = rtInterpolateUV(inst, primIndex, bary, vertexArena, indexArena);
        alpha *= rtBindlessTextures[NonUniformResourceIndex(uint(baseTex))]
                     .SampleLevel(linearSampler, uv, 1.0f).a;
    }
    return alpha >= mat.alphaAndWorkflow.x;
}

// Visibility ray (shadow / AO) with while(Proceed()) Alpha-Test support.
bool rtTraceVisibilityRay(float3 origin, float3 dir, float tMin, float tMax)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = dir;
    ray.TMin = tMin;
    ray.TMax = tMax;
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER> q;
    q.TraceRayInline(sceneAS,
        RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER, 0xFF, ray);
    while (q.Proceed())
    {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
        {
            if (rtAcceptAlphaTestCandidate(q.CandidateInstanceID(),
                                           q.CandidatePrimitiveIndex(),
                                           q.CandidateTriangleBarycentrics()))
            {
                q.CommitNonOpaqueTriangleHit();
            }
        }
    }
    return q.CommittedStatus() == COMMITTED_NOTHING;
}

// Plain POD closest-hit result so RayQuery objects stay strictly local (required by MSC DXIL lowering).
struct RTHitResult
{
    bool   hit;
    float  rayT;
    uint   instanceId;
    uint   primIndex;
    float2 bary;
};

// Closest-hit ray with while(Proceed()) Alpha-Test support.
RTHitResult rtTraceClosestHitRay(float3 origin, float3 dir, float tMin, float tMax)
{
    RTHitResult res;
    res.hit = false;
    res.rayT = tMax;
    res.instanceId = 0u;
    res.primIndex = 0u;
    res.bary = float2(0.0f, 0.0f);

    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = dir;
    ray.TMin = tMin;
    ray.TMax = tMax;
    RayQuery<RAY_FLAG_NONE> q;
    q.TraceRayInline(sceneAS, RAY_FLAG_NONE, 0xFF, ray);
    while (q.Proceed())
    {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
        {
            if (rtAcceptAlphaTestCandidate(q.CandidateInstanceID(),
                                           q.CandidatePrimitiveIndex(),
                                           q.CandidateTriangleBarycentrics()))
            {
                q.CommitNonOpaqueTriangleHit();
            }
        }
    }
    if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
    {
        res.hit = true;
        res.rayT = q.CommittedRayT();
        res.instanceId = q.CommittedInstanceID();
        res.primIndex = q.CommittedPrimitiveIndex();
        res.bary = q.CommittedTriangleBarycentrics();
    }
    return res;
}

// --- Hit fetch (interpolated normal + UV + Bindless PBR texture sampling) ----
struct RTHit
{
    float3 albedo;
    float3 normal;
    float metallic;
    float roughness;
    float3 emissive;
    float emissiveStrength;
};

RTHit fetchHit(RTHitResult hitRes, float3 rayDir, float rayConeRoughness)
{
    RTHit hit;
    hit.albedo = float3(0.6f, 0.6f, 0.6f);
    hit.normal = -rayDir;
    hit.metallic = 0.0f;
    hit.roughness = 1.0f;
    hit.emissive = float3(0, 0, 0);
    hit.emissiveStrength = 0.0f;

    uint instanceCount = 0u, instanceStride = 0u;
    instanceShading.GetDimensions(instanceCount, instanceStride);
    const uint instanceId = hitRes.instanceId;
    if (instanceId >= instanceCount)
        return hit;

    const RTInstance inst = instanceShading[instanceId];
    const float3 instanceAlbedo = inst.baseColor.rgb;
    if (max(instanceAlbedo.r, max(instanceAlbedo.g, instanceAlbedo.b)) >= 0.01f)
        hit.albedo = instanceAlbedo;
    hit.metallic = inst.material.x;
    hit.roughness = inst.material.y;
    hit.emissiveStrength = inst.material.z;
    hit.emissive = inst.emissive.rgb;

    float2 uv = float2(0.0f, 0.0f);
    rtInterpolateNormalAndUV(inst, hitRes.primIndex, hitRes.bary, rayDir,
                             vertexArena, indexArena, hit.normal, uv);

    // Forced furnace albedo (params4.y: 2 = white, 3 = strongly tinted). Used by the white /
    // coloured furnace checks: the albedo must be exact, so texture sampling is skipped.
    const uint albedoOverride = uint(max(rtgiParams.params4.y - 1.0f, 0.0f) + 0.5f);
    if (rtgiParams.params4.y > 1.5f)
    {
        const float3 forcedAlbedo = (albedoOverride >= 2u)
            ? float3(1.0f, 0.25f, 0.25f)   // tinted furnace: only the red channel is lit
            : float3(1.0f, 1.0f, 1.0f);   // white furnace: E must equal PI
        hit.albedo = forcedAlbedo;
        hit.metallic = 0.0f;
        hit.roughness = 1.0f;
        hit.emissive = float3(0, 0, 0);
        hit.emissiveStrength = 0.0f;
        return hit;
    }

    // Textured Hit Shading (disabled during white-furnace albedo override checks).
    const uint texCount = uint(rtgiParams.params4.z);
    if (rtgiParams.params4.y > 0.5f && texCount > 0u)
    {
        const RTMaterialData mat = rtMaterials[instanceId];
        const float mip = rtComputeRayConeMip(hitRes.rayT, rayConeRoughness);

        const int baseTex = mat.textureIndices0.x;
        if (baseTex >= 0 && uint(baseTex) < texCount && uint(baseTex) < kRTBindlessMaterialTextureCapacity)
        {
            const float3 texRgb = rtBindlessTextures[NonUniformResourceIndex(uint(baseTex))]
                                      .SampleLevel(linearSampler, uv, mip).rgb;
            hit.albedo = texRgb * mat.baseColorFactor.rgb;
        }
        else
        {
            hit.albedo = mat.baseColorFactor.rgb;
        }

        const uint workflow = uint(mat.alphaAndWorkflow.z + 0.5f);
        hit.metallic = (workflow == 1u) ? 0.0f : saturate(mat.pbrFactors.x);
        hit.roughness = clamp((workflow == 1u) ? (1.0f - mat.pbrFactors.y) : mat.pbrFactors.y, 0.045f, 1.0f);

        const int mrTex = mat.textureIndices0.z;
        if (mrTex >= 0 && uint(mrTex) < texCount && uint(mrTex) < kRTBindlessMaterialTextureCapacity)
        {
            const float4 mr = rtBindlessTextures[NonUniformResourceIndex(uint(mrTex))]
                                  .SampleLevel(linearSampler, uv, mip);
            if (workflow == 1u)
            {
                hit.metallic = 0.0f;
                hit.roughness = saturate(1.0f - mr.a * mat.pbrFactors.y);
            }
            else
            {
                hit.metallic = saturate(mr.b * mat.pbrFactors.x);
                hit.roughness = saturate(mr.g * mat.pbrFactors.y);
            }
        }

        const int emTex = mat.textureIndices1.x;
        if (emTex >= 0 && uint(emTex) < texCount && uint(emTex) < kRTBindlessMaterialTextureCapacity)
        {
            hit.emissive = rtBindlessTextures[NonUniformResourceIndex(uint(emTex))]
                               .SampleLevel(linearSampler, uv, mip).rgb * mat.emissiveFactor.rgb;
        }
    }

    return hit;
}

// --- RIS Local light shading on secondary hits (1 visibility ray instead of K) ---
// Full PBR (diffuse + GGX specular) for a local light at a secondary hit. The specular half is
// required, not cosmetic: the reference adds the same lobe at every vertex (E4 in verification.md) and
// with 128 lights the difference read -18.7% mean on the multilight scene, because the reflected
// highlights of those lights are exactly what a mirror/glossy lane shows.
float3 evaluateUnshadowedLocalLight(LightData light, float3 hitPos, float3 N, float3 albedo,
                                    float metallic, float roughness, float3 rayDir,
                                    out float3 outL, out float outDist)
{
    const float3 toLight = light.positionOrDirection - hitPos;
    outDist = length(toLight);
    if (outDist <= 0.0001f || outDist >= light.range)
    {
        outL = float3(0, 1, 0);
        return float3(0, 0, 0);
    }
    outL = toLight / outDist;
    const float NdotL = saturate(dot(N, outL));
    if (NdotL <= 0.0f)
        return float3(0, 0, 0);

    const float invDistSq = 1.0f / max(outDist * outDist, 0.01f);
    const float dr = outDist / max(light.range, 0.0001f);
    const float rangeAtt = pow(saturate(1.0f - pow(dr, 4.0f)), 2.0f);
    float spotAtt = 1.0f;
    if (light.lightType == LLightTypeSpot)
    {
        const float3 sd = normalize(light.spotDirection);
        const float spotCos = dot(sd, -outL);
        spotAtt = smoothstep(cos(light.spotOuterAngle), cos(light.spotInnerAngle), spotCos);
    }
    const float3 radiance = light.color * light.intensity * invDistSq * rangeAtt * spotAtt;

    const float3 V = -rayDir;
    const float nDotV = max(dot(N, V), 1e-4f);
    const float3 f0 = lerp(float3(0.04f, 0.04f, 0.04f), max(albedo, float3(0, 0, 0)),
                           saturate(metallic));
    const float alphaHit = max(roughness * roughness, 0.002f);
    const float3 H = normalize(V + outL);
    const float nDotH = saturate(dot(N, H));
    const float vDotH = saturate(dot(V, H));
    const float3 F = introSchlickFresnel(f0, vDotH);
    // `albedo` already carries (1 - metallic); kD needs only the Fresnel complement (same form as the
    // sun NEE below, so sun and local lights cannot drift apart).
    const float3 kD = (float3(1.0f, 1.0f, 1.0f) - F);
    const float3 diffBrdf = kD * albedo * (1.0f / kRTGIPi);
    const float a2 = alphaHit * alphaHit;
    const float denomD = nDotH * nDotH * (a2 - 1.0f) + 1.0f;
    const float D = a2 / max(kRTGIPi * denomD * denomD, 1e-6f);
    const float G = introSmithGGXG2(alphaHit, nDotV, NdotL);
    const float3 specBrdf = (D * G * F) / max(4.0f * nDotV * NdotL, 1e-4f);
    return (diffBrdf + specBrdf) * radiance * NdotL;
}

float3 shadeLocalLightsRIS(float3 hitPos, float3 N, float3 albedo, float metallic, float roughness,
                           float3 rayDir, uint seed)
{
    const uint pointCount = uint(rtgiParams.params2.y);
    const uint spotCount = uint(rtgiParams.params2.z);
    const uint totalCount = pointCount + spotCount;
    if (totalCount == 0u)
        return float3(0, 0, 0);

    // Draw M <= 8 candidates, pick 1 via weighted reservoir (RIS), trace 1 visibility ray.
    const uint M = min(max(uint(rtgiParams.params2.w), 4u), min(totalCount, 8u));
    float wSum = 0.0f;
    float selectedTarget = 0.0f;
    float3 selectedContrib = float3(0, 0, 0);
    float3 selectedL = float3(0, 1, 0);
    float selectedDist = 0.0f;

    uint rng = seed;
    for (uint s = 0u; s < M; ++s)
    {
        rng = rtgiHash(rng + s * 2654435761u);
        const uint idx = rng % totalCount;
        const LightData light = (idx < pointCount)
            ? rtPointLightBuffer[idx]
            : rtSpotLightBuffer[idx - pointCount];

        float3 L;
        float dist;
        const float3 contrib = evaluateUnshadowedLocalLight(light, hitPos, N, albedo, metallic, roughness,
                                                            rayDir, L, dist);
        const float targetPdf = dot(contrib, float3(0.2126f, 0.7152f, 0.0722f));
        if (targetPdf <= 1e-6f)
            continue;

        // Uniform proposal pdf = 1 / totalCount -> weight = targetPdf * totalCount.
        const float w = targetPdf * float(totalCount);
        wSum += w;
        const float u = rtgiRadicalInverse(rtgiHash(rng ^ 0x9E3779B9u));
        if (u * wSum < w)
        {
            selectedTarget = targetPdf;
            selectedContrib = contrib;
            selectedL = L;
            selectedDist = dist;
        }
    }

    if (selectedTarget <= 1e-6f || wSum <= 0.0f)
        return float3(0, 0, 0);

    // Depth reconstruction error grows with distance, so a constant metric bias under-corrects far
    // surfaces and they self-occlude. Measured: a 10x larger bias lifted sun visibility on
    // reference-lit pixels from 0.364 to 0.484, so a large part of the "we are darker" deficit was
    // self-shadowing rather than missing light.
    const float camDist = max(length(hitPos - rtgiParams.cameraPosition.xyz), 0.0f);
    const float hitBias = max(rtgiParams.params1.y, 0.0f) * (1.0f + camDist * 0.50f);
    // Slope-scaled guard band. In a crease the selected light is nearly tangent to the surface, so
    // a pure normal offset leaves the ray inside the neighbouring wall and the vertex reads as
    // fully shadowed - the dark halo that shows up in corners and along wall/floor joins.
    // Same origin form the reference tracer uses for a local light (introLocalLightShadowOrigin: a
    // precision (ulp) offset plus a 2 mm push along the light direction). The previous metric bias
    // (`hitBias * (1 + camDist*0.5)` scaled by 1/cos) reached ~1 m at a 20 m hit, which leaked light
    // through architecture at grazing incidence - the same defect that made the sun NEE read +43% on a
    // smooth floor before it was fixed.
    const float risPush = 0.002f;
    const float3 risOrigin = rtTransportPrecisionOrigin(hitPos, N) + selectedL * risPush;
    const float risTMin = risPush;
    if (!rtTraceVisibilityRay(risOrigin, selectedL, risTMin, selectedDist))
        return float3(0, 0, 0);

    const float risWeight = (wSum / float(M)) / selectedTarget;
    return selectedContrib * risWeight;
}

// Jitters a direction inside the sun's angular radius. Sampling the disc instead of the exact
// centre turns the binary "shadowed / not shadowed" test at every secondary hit into a
// penumbra gradient for the cost of the shadow ray we already traced: with only 8 primary
// rays a hard test produced a binomial salt-and-pepper shadow pattern (+/-18 % at 50 %
// occlusion) that the A-Trous filter could not remove, which is what made the indirect
// signal look blotchy instead of smooth.
float3 rtSampleSunCone(float3 dir, float radius, uint seed)
{
    if (radius <= 1.0e-5f)
        return dir;
    const float u1 = rtgiRadicalInverse(rtgiHash(seed ^ 0x51ED270Bu));
    const float u2 = rtgiRadicalInverse(rtgiHash(seed ^ 0x1B56C4E9u));
    const float r = sqrt(u1) * tan(radius);
    const float phi = kRTGITwoPi * u2;
    float3 b1, b2;
    rtgiBranchlessONB(dir, b1, b2);
    return normalize(dir + b1 * (r * cos(phi)) + b2 * (r * sin(phi)));
}

// --- Hit shading (direct shadowed sun + RIS local light + emissive + bounce) -
// Direct terms only (emissive + shadowed sun + local lights) for one path vertex.
// The sky/environment is contributed by the caller when its continuation ray misses,
// so chaining vertices must NOT add an environment term per vertex.
float3 shadeHitDirect(RTHit hit, float3 hitPos, float3 rayDir, uint seed, bool allowSkyNee,
                      bool probeEmitter, out float visibilityPair)
{
    visibilityPair = 0.0f;
    const float3 N = hit.normal;
    // Secondary hits shade the Lambertian diffuse bounce: metallic surfaces have no diffuse lobe
    // (matches shader.gbuffer.slang / intro_reference_pt.slang; furnace forces metallic = 0).
    const float3 albedo = max(hit.albedo, float3(0, 0, 0)) * (1.0f - saturate(hit.metallic));
    const uint flags = uint(rtgiParams.params3.z);
    // Depth reconstruction error grows with distance, so a constant metric bias under-corrects far
    // surfaces and they self-occlude. Measured: a 10x larger bias lifted sun visibility on
    // reference-lit pixels from 0.364 to 0.484, so a large part of the "we are darker" deficit was
    // self-shadowing rather than missing light.
    const float camDist = max(length(hitPos - rtgiParams.cameraPosition.xyz), 0.0f);
    const float hitBias = max(rtgiParams.params1.y, 0.0f) * (1.0f + camDist * 0.50f);
    float3 Lo = float3(0, 0, 0);

    // Multi-bounce feedback from previous-frame HDR when hit reprojects validly.
    if ((flags & kRTGIFlagMultiBounce) != 0u)
    {
        const float4 prevClip = mul(rtgiParams.prevViewProjection, float4(hitPos, 1.0f));
        if (prevClip.w > 0.0f)
        {
            const float2 prevUv = rtgiNdcToFramebufferUv(prevClip.xy / prevClip.w);
            if (all(prevUv >= float2(0, 0)) && all(prevUv <= float2(1, 1)))
            {
                // Keep screen-space taps strictly inside [0, 1] when linearSampler uses repeat wrap.
                const float2 safePrevUv = clamp(prevUv, float2(0.001f, 0.001f), float2(0.999f, 0.999f));
                const float prevDepth = prevDepthTex.SampleLevel(linearSampler, safePrevUv, 0.0f).r;
                // Reject unwritten / stale history: an uninitialised depth texel is NaN or
                // zero, which would otherwise compare arbitrarily against prevClip.w.
                const float prevLinear = rtgiParams.params4.x / max(prevDepth, 1e-7f);
                const bool historySane = isfinite(prevDepth) && prevDepth > 1.0e-4f
                    && isfinite(prevLinear) && prevLinear > 1.0e-3f && prevLinear < 1.0e6f;
                if (historySane && abs(prevLinear - prevClip.w) < 0.05f * prevClip.w)
                {
                    float3 feedback = prevHDRTex.SampleLevel(linearSampler, safePrevUv, 0.0f).rgb;
                    feedback = clamp(feedback, float3(0, 0, 0), float3(64, 64, 64));
                    return feedback * max(rtgiParams.params3.y, 0.0f);
                }
            }
        }
    }

    // Emitter radiance: either gathered by the area-light NEE below (when the emitter list is
    // populated) or added when a path happens to hit the emitter. Doing both double counts, exactly as
    // measured on the reference tracer (2.0x).
    const uint emissiveCount = uint(max(rtgiParams.params5.z, 0.0f) + 0.5f);
    if ((flags & kRTGIFlagEmissive) != 0u && emissiveCount == 0u)
        Lo += hit.emissive * hit.emissiveStrength;

    // --- Emissive area lights (P0-2) -------------------------------------------------------------
    // One emitter instance, one of its triangles and one point on it, all uniformly: the estimator is
    // f * L_e * V * cos_l * cos_s / (dist^2 * pdfArea) with pdfArea = 1/(count*triCount*area). Same
    // estimator as the reference tracer (intro_reference_pt.slang), so the two cannot drift.
    if (emissiveCount > 0u)
    {
        const uint emitterIndex = min(uint(rtgiRadicalInverse(rtgiHash(seed ^ 0x5EEDu)) * float(emissiveCount)),
                                      emissiveCount - 1u);
        const RTEmissiveLight emitter = rtEmissiveLights[emitterIndex];
        const uint triangleCount = emitter.meta.y;
        if (triangleCount > 0u)
        {
            const uint tri = min(uint(rtgiRadicalInverse(rtgiHash(seed ^ 0xA11Cu)) * float(triangleCount)),
                                 triangleCount - 1u);
            const RTInstance eInst = instanceShading[emitter.meta.x];
            if ((eInst.geometry.w & 1u) != 0u)
            {
                const uint indexBase = eInst.geometry.y + tri * 12u;
                const uint stride = eInst.geometry.z;
                const uint vbase = eInst.geometry.x;
                const uint i0 = indexArena.Load(indexBase);
                const uint i1 = indexArena.Load(indexBase + 4u);
                const uint i2 = indexArena.Load(indexBase + 8u);
                const float3 p0 = asfloat(vertexArena.Load3(vbase + i0 * stride));
                const float3 p1 = asfloat(vertexArena.Load3(vbase + i1 * stride));
                const float3 p2 = asfloat(vertexArena.Load3(vbase + i2 * stride));
                const float3 crossE = cross(p1 - p0, p2 - p0);
                const float twiceArea = length(crossE);
                if (twiceArea > 1e-10f)
                {
                    const float ru = rtgiRadicalInverse(rtgiHash(seed ^ 0xB0BAu));
                    const float rv = rtgiRadicalInverse(rtgiHash(seed ^ 0xCAFEu));
                    const float su = sqrt(ru);
                    const float3 lightPoint = p0 * (1.0f - su) + p1 * (su * (1.0f - rv)) + p2 * (su * rv);
                    float3 lightNormal = crossE / twiceArea;
                    const float3 toLight = lightPoint - hitPos;
                    const float distSq = max(dot(toLight, toLight), 1e-6f);
                    const float dist = sqrt(distSq);
                    const float3 L = toLight / dist;
                    if (dot(lightNormal, -L) < 0.0f)
                    {
                        lightNormal = -lightNormal;
                    }
                    const float cosLight = saturate(dot(lightNormal, -L));
                    const float cosSurface = saturate(dot(N, L));
                    if (cosLight > 1e-4f && cosSurface > 0.0f)
                    {
                        if (probeEmitter)
                        {
                            const float oldBias = 0.005f * (1.0f + length(hitPos - rtgiParams.cameraPosition.xyz) * 0.02f);
                            const RTHitResult blocker = rtTraceClosestHitRay(hitPos + N * oldBias, L, 1e-4f, dist - 1e-3f);
                            float3 start, shadowDir;
                            float shadowLength;
                            sharcEmitterSegment(hitPos, N, lightPoint, lightNormal, start, shadowDir, shadowLength);
                            const bool visible = shadowLength > 1e-4f && rtTraceVisibilityRay(start, shadowDir, 1e-4f, shadowLength);
                            visibilityPair = 1.0f + float(!blocker.hit) + 2.0f * float(visible);
                            if (visible && blocker.hit && blocker.instanceId == emitter.meta.x)
                                visibilityPair = 5.0f; // the sampled emitter itself blocked the legacy segment
                        }
                        const float3 origin = rtTransportPrecisionOrigin(hitPos, N);
                        if (rtTraceVisibilityRay(origin, L, 1e-4f, dist - 1e-3f))
                        {
                            const float3 V = -rayDir;
                            const float nDotV = max(dot(N, V), 1e-4f);
                            const float3 f0 = lerp(float3(0.04f, 0.04f, 0.04f),
                                                   max(hit.albedo, float3(0, 0, 0)),
                                                   saturate(hit.metallic));
                            const float alphaE = max(hit.roughness * hit.roughness, 0.002f);
                            const float3 He = normalize(V + L);
                            const float nDotHe = saturate(dot(N, He));
                            const float vDotHe = saturate(dot(V, He));
                            const float3 Fe = introSchlickFresnel(f0, vDotHe);
                            const float3 kDe = (float3(1.0f, 1.0f, 1.0f) - Fe);
                            const float3 diffE = kDe * max(hit.albedo, float3(0, 0, 0))
                                * (1.0f - saturate(hit.metallic)) * (1.0f / kRTGIPi);
                            const float a2e = alphaE * alphaE;
                            const float denomE = nDotHe * nDotHe * (a2e - 1.0f) + 1.0f;
                            const float De = a2e / max(kRTGIPi * denomE * denomE, 1e-6f);
                            const float Ge = introSmithGGXG2(alphaE, nDotV, cosSurface);
                            const float3 specE = (De * Ge * Fe)
                                / max(4.0f * nDotV * cosSurface, 1e-4f);
                            const float area = 0.5f * twiceArea;
                            const float pdfArea = 1.0f / (float(emissiveCount) * float(triangleCount) * area);
                            Lo += (diffE + specE) * emitter.emissive.rgb
                                * (cosSurface * cosLight / (distSq * pdfArea));
                        }
                    }
                }
            }
        }
    }

    const float3 sunDir = normalize(rtgiParams.sunDirection.xyz);
    const float sunNdotL = saturate(dot(N, sunDir));
    // `kRTGIFlagHitSunNee` gates the whole term (visibility *and* radiance). Gating only the visibility
    // ray would leave `shadow = 1` and light every hit with an unshadowed sun.
    if ((flags & kRTGIFlagHitSunNee) != 0u && sunNdotL > 0.0f && rtgiParams.sunDirection.w > 0.0f)
    {
        float shadow = 1.0f;
        if ((flags & kRTGIFlagSunShadow) != 0u)
        {
            // Precision-based (ulp) origin instead of the metric bias. With the metric bias
            // (`hitBias/cos(theta)`, up to ~1 m at a 20 m hit) a shadow ray starts past the occluding
            // architecture and reads as "sun visible". That leak is negligible in the Lambertian term
            // and huge in the GGX specular term: measured on the Sponza view, the metric bias made the
            // floor read +43% against the reference while the same term with this origin reads -11%.
            const float3 sunOrigin = rtTransportPrecisionOrigin(hitPos, N);
            if (!rtTraceVisibilityRay(sunOrigin, sunDir, 1e-4f, 1e4f))
            {
                shadow = 0.0f;
            }
        }
        // Full PBR sun NEE at the hit, not the Lambertian-only response.
        //
        // Reference attribution (`MGIP_REF_TERMS=4`, diffuse-only transport, Sponza cloister): the
        // specular part of this NEE is 47% of the vault, 46% of the far wall and 63% of the floor of the
        // enclosed-region energy, because at grazing incidence the GGX lobe's Schlick Fresnel is
        // 0.3-0.6 rather than F0 = 0.04. Leaving it out was the measured -27% dark-region deficit.
        const float3 V = -rayDir;
        const float nDotV = max(dot(N, V), 1e-4f);
        const float3 f0 = lerp(float3(0.04f, 0.04f, 0.04f), max(hit.albedo, float3(0, 0, 0)),
                               saturate(hit.metallic));
        const float alphaHit = max(hit.roughness * hit.roughness, 0.002f);
        const float3 H = normalize(V + sunDir);
        const float nDotH = saturate(dot(N, H));
        const float vDotH = saturate(dot(V, H));
        const float3 F = introSchlickFresnel(f0, vDotH);
        // `albedo` already carries (1 - metallic); kD needs only the Fresnel complement.
        const float3 kD = (float3(1.0f, 1.0f, 1.0f) - F);
        const float3 diffBrdf = kD * albedo * (1.0f / kRTGIPi);
        const float a2 = alphaHit * alphaHit;
        const float denomD = nDotH * nDotH * (a2 - 1.0f) + 1.0f;
        const float D = a2 / max(kRTGIPi * denomD * denomD, 1e-6f);
        const float G = introSmithGGXG2(alphaHit, nDotV, sunNdotL);
        const float3 specBrdf = (D * G * F) / max(4.0f * nDotV * sunNdotL, 1e-4f);
        Lo += (diffBrdf + specBrdf) * rtgiParams.sunColor.rgb
              * (rtgiParams.sunDirection.w * sunNdotL * shadow);
    }

    if ((flags & kRTGIFlagLocalLights) != 0u)
        Lo += shadeLocalLightsRIS(hitPos, N, albedo, hit.metallic, hit.roughness, rayDir, seed);

    // Sky NEE: one cosine-weighted environment sample with a visibility ray. Only valid at a
    // terminal vertex where no continuation ray is shot; running it at an intermediate bounce
    // double-counts the sky whenever the continuation ray misses.
    if (allowSkyNee && (flags & kRTGIFlagSkyNee) != 0u)
    {
        const float u1 = rtgiRadicalInverse(rtgiHash(seed ^ 0x6D2B79F5u));
        const float u2 = rtgiRadicalInverse(rtgiHash(seed ^ 0x2545F491u));
        const float3 neeDir = rtgiCosineHemisphere(float2(u1, u2), N);
        const float neeOriginPush = 0.002f;
        const float3 neeOrigin = rtTransportPrecisionOrigin(hitPos, N) + neeDir * neeOriginPush;
        if (rtTraceVisibilityRay(neeOrigin, neeDir, neeOriginPush, 1e4f))
        {
            Lo += albedo * rtgiSampleEnvironment(neeDir);
        }
    }

    return Lo;
}

float3 shadeHitDirect(RTHit hit, float3 hitPos, float3 rayDir, uint seed, bool allowSkyNee = true)
{
    float unused;
    return shadeHitDirect(hit, hitPos, rayDir, seed, allowSkyNee, false, unused);
}

// Full shading for a single-scattering usage (RT specular reflection): direct terms plus the
// sky indirect of this vertex, which is where its own continuation ray would have landed.
float3 shadeHit(RTHit hit, float3 hitPos, float3 rayDir, uint seed)
{
    const float3 albedo = max(hit.albedo, float3(0, 0, 0));
    float3 Lo = shadeHitDirect(hit, hitPos, rayDir, seed);
    // Environment (sky) contribution WITH visibility. The previous form, albedo * sky(N), was a
    // pure directional equirect lookup: no occlusion test, and its horizon produced a hard,
    // noise-free edge wherever the shading normal crossed the environment horizon - visible as a
    // curved patch that no amount of extra bounces or shorter rays could remove, because it is a
    // path *termination* term rather than transport. A cosine-weighted sample of the environment
    // with a shadow ray is the same unbiased estimator for a uniform environment (the furnace
    // identity E = PI is preserved) but resolves the arch/alcove occlusion like an offline tracer.
    const float u1 = rtgiRadicalInverse(rtgiHash(seed ^ 0x7A3F19C5u));
    const float u2 = rtgiRadicalInverse(rtgiHash(seed ^ 0x2C6B8DA7u));
    const float3 envDir = rtgiCosineHemisphere(float2(u1, u2), hit.normal);
    // Depth reconstruction error grows with distance, so a constant metric bias under-corrects far
    // surfaces and they self-occlude. Measured: a 10x larger bias lifted sun visibility on
    // reference-lit pixels from 0.364 to 0.484, so a large part of the "we are darker" deficit was
    // self-shadowing rather than missing light.
    const float camDist = max(length(hitPos - rtgiParams.cameraPosition.xyz), 0.0f);
    const float hitBias = max(rtgiParams.params1.y, 0.0f) * (1.0f + camDist * 0.50f);
    const float envVis = rtTraceVisibilityRay(hitPos + hit.normal * hitBias, envDir, hitBias, 1e4f)
        ? 1.0f : 0.0f;
    const float3 envRadiance = rtgiSampleEnvironment(envDir);
    float3 cacheIrradiance;
    const float3 cached = rtQueryRadianceCache(hitPos, hit.normal, rtgiParams.params3.w, cacheIrradiance)
        ? max(cacheIrradiance * (1.0f / kRTGIPi), float3(0, 0, 0))
        : float3(0, 0, 0);
    // Take whichever field actually carries energy in this direction: the propagated neighbourhood
    // irradiance in enclosed volumes, the visible environment in the open.
    // Single transport law (contract C-A-8): never a direction-only environment lookup.
    Lo += rtTransportTerminal(albedo, envRadiance * envVis, cached * kRTTransportPi,
                              rtgiParams.params3.y);
    return Lo;
}

// --- World-space hashed irradiance cache ---------------------------------------
// Entries are 4 x float4 = 64 B: (pos.xyz, cellSize), (normal.xyz, frameTag),
// (E.xyz, weight), (padding). Readers reject entries written more than one frame ago, so the
// two alternating buffers never need clearing.
static const uint kRadianceCacheEntries = 65536u;

uint rtCacheCellIndex(float3 position, float cellSize, out float3 cellBase)
{
    const float3 cell = floor(position / cellSize);
    cellBase = cell * cellSize;
    uint h = rtgiHash(uint(int(cell.x) * 73856093) ^ uint(int(cell.y) * 19349663)
                      ^ uint(int(cell.z) * 83492791));
    return h & (kRadianceCacheEntries - 1u);
}

// Query SHaRC logarithmic voxel hash cache (Step 5+, t14/t15) when kRTGIFlagUseSharc is set,
// returning irradiance E = PI * L_cached; falls back to legacy voxel cache otherwise.
bool rtQuerySharcIrradiance(float3 position, float3 normal, float hitDist, out float3 outIrradiance,
                            out uint packedHistory, out uint resolvedSlot)
{
    packedHistory = 0u;
    resolvedSlot = 0u;
    outIrradiance = float3(0, 0, 0);
    if (!rtUsesSharcCache())
    {
        return false;
    }
    rtTelemetryAdd(kRTTelSharcQueries, 1u);
    const float sceneScale = 1.0f;
    const uint level = sharcComputeVoxelLevel(position, rtgiParams.cameraPosition.xyz, sceneScale);
    const float voxel = sharcVoxelSize(level, sceneScale);
    // Footprint guard (contract intro-sharc-indirect.md): avoid near-field corner leaking.
    if (hitDist < voxel * 0.5f)
    {
        return false;
    }
    uint bucket, tag;
    sharcHashSpatial(position, normal, rtgiParams.cameraPosition.xyz, sceneScale, bucket, tag);
    [unroll]
    for (uint probe = 0u; probe < kSharcProbeLength; ++probe)
    {
        const uint slot = (bucket + probe) & kSharcCapacityMask;
        const uint stored = sharcHashEntries[slot];
        if (stored == tag)
        {
            const float4 raw = radianceCacheRead[slot];
            const uint samples = asuint(raw.w) & 0xFFFFu;
            if (samples > 0u && all(isfinite(raw.rgb)))
            {
                // SHaRC stores outgoing radiance L_out; diffuse irradiance estimator expects E = PI * L.
                packedHistory = asuint(raw.w);
                resolvedSlot = slot;
                outIrradiance = max(raw.rgb, float3(0.0f, 0.0f, 0.0f)) * kRTGIPi;
                rtTelemetryAdd(kRTTelSharcHits, 1u);
                return true;
            }
            return false;
        }
        if (stored == 0u)
        {
            return false;
        }
    }
    return false;
}

bool rtQuerySharcIrradiance(float3 position, float3 normal, float hitDist, out float3 outIrradiance)
{
    uint history, slot;
    return rtQuerySharcIrradiance(position, normal, hitDist, outIrradiance, history, slot);
}

// Returns true and writes the cached irradiance when a valid entry is found.
// Single-cell lookup: strict, used by the tracing kernel to terminate a path with the value of
// the cell it landed in.
bool rtQueryRadianceCacheCell(float3 position, float3 normal, float cellSize, out float3 outIrradiance)
{
    outIrradiance = float3(0, 0, 0);
    if (cellSize <= 0.0f)
    {
        return false;
    }
    // t14 aliases the SHaRC resolved buffer when Step 5+ is active; its element layout and
    // capacity differ from the legacy voxel cache, so the legacy addressing must stay off.
    if (rtUsesSharcCache())
    {
        return false;
    }
    float3 cellBase;
    const uint index = rtCacheCellIndex(position, cellSize, cellBase);
    const float4 e0 = radianceCacheRead[index * 4u + 0u];
    const float4 e1 = radianceCacheRead[index * 4u + 1u];
    const float4 e2 = radianceCacheRead[index * 4u + 2u];
    const float entryCell = e0.w;
    if (entryCell <= 0.0f)
    {
        return false;
    }
    // Written by the immediately preceding frame only.
    const float tag = e1.w;
    const float expectedTag = rtgiParams.params4.w;
    if (abs(tag - expectedTag) > 1.5f)
    {
        return false;
    }
    // Same cell (the hash can alias) and compatible orientation.
    if (!all(isfinite(e0.xyz)) || any(abs(e0.xyz - cellBase) > float3(entryCell * 0.5f)))
    {
        return false;
    }
    const float3 entryNormal = e1.xyz;
    if (!all(isfinite(entryNormal)) || dot(entryNormal, normal) < 0.75f)
    {
        return false;
    }
    const float3 irradiance = e2.xyz;
    if (!all(isfinite(irradiance)))
    {
        return false;
    }
    outIrradiance = clamp(irradiance, float3(0, 0, 0), float3(64, 64, 64));
    return true;
}

// Probe radius in cells. 1 = 3x3x3 (measured default); 2 = 5x5x5 doubles the reach into
// enclosed volumes at the cost of blur (T035 tuning knob).
static const int kRTProbeRadius = 1;

// Neighbour-propagating lookup: averages the surrounding 3x3x3 cells, weighted by distance and by
// normal agreement. This is the far-field half of the hybrid pipeline: a deeply occluded alcove
// whose own hemisphere sees nothing still receives the irradiance measured a few metres away,
// which is exactly what a probe grid (and an offline path tracer with many bounces) does. Without
// it the terminal term degenerates to an environment lookup that is black below the horizon, so
// enclosed corners resolved to a hard zero and no bounce count could change that.
bool rtQueryRadianceCache(float3 position, float3 normal, float cellSize, out float3 outIrradiance)
{
    outIrradiance = float3(0, 0, 0);
    if (cellSize <= 0.0f || rtUsesSharcCache())
    {
        return false;
    }
    float3 sum = float3(0, 0, 0);
    float weightSum = 0.0f;
    [unroll]
    for (int dz = -kRTProbeRadius; dz <= kRTProbeRadius; ++dz)
    {
        [unroll]
        for (int dy = -kRTProbeRadius; dy <= kRTProbeRadius; ++dy)
        {
            [unroll]
            for (int dx = -kRTProbeRadius; dx <= kRTProbeRadius; ++dx)
            {
                float3 probe = position + float3(float(dx), float(dy), float(dz)) * cellSize;
                float3 e;
                if (!rtQueryRadianceCacheCell(probe, normal, cellSize, e))
                {
                    continue;
                }
                const float distanceWeight = 1.0f / (1.0f + float(dx * dx + dy * dy + dz * dz));
                // Entries whose irradiance is negligible must not damp the neighbourhood average
                // (a black cell next to a lit one is the second half of the "hard zero" artefact).
                const float energy = max(max(e.x, e.y), e.z);
                sum += e * (distanceWeight * saturate(energy * 4.0f));
                weightSum += distanceWeight * saturate(energy * 4.0f);
            }
        }
    }
    if (weightSum <= 1.0e-6f)
    {
        return false;
    }
    outIrradiance = sum / weightSum;
    return true;
}

#endif // RT_HIT_SHADING_SLANG
