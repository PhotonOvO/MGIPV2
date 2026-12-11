// rt_direct_light.slang — 2.B Full-Light Stochastic RT Direct Lighting.
//
// Replaces CSM + Shadow Atlas on PC Hybrid RT with inline-RayQuery visibility:
//   - Directional Sun: soft area-disc sampling (cosine penumbra) + Alpha-Test RayQuery.
//   - All Point & Spot Lights: Resampled Importance Sampling (RIS, M <= 8 candidates)
//     -> 1 bounded Alpha-Test visibility ray per pixel.
//   - Outputs demodulated Diffuse Irradiance (u0) and GGX Specular Radiance (u1)
//     for unified SignalReconstruction denoising before re-modulation in shader.light.slang.
//
// Root signature: SRV t0..t527, UAV u0..u3, SMP s0..s4, CBV b0.

#include "rt_common.slang"
#include "rt_transport.slang"
#include "intro/intro_common.slang"

[[vk::binding(0, 0)]]  Texture2D<float4> gbuffer0         DEMO_REGISTER(t0); // baseColor.rgb + roughness.a
[[vk::binding(1, 0)]]  Texture2D<float4> gbuffer1         DEMO_REGISTER(t1); // oct normal.rg, metallic.b, ao.a
[[vk::binding(2, 0)]]  Texture2D<float>  sceneDepth       DEMO_REGISTER(t2); // reverse-Z depth
[[vk::binding(3, 0)]]  StructuredBuffer<RTInstance> instanceShading DEMO_REGISTER(t3);
[[vk::binding(5, 0)]]  ByteAddressBuffer vertexArena      DEMO_REGISTER(t5);
[[vk::binding(6, 0)]]  ByteAddressBuffer indexArena       DEMO_REGISTER(t6);
[[vk::binding(7, 0)]]  StructuredBuffer<LightData> pointLightBuffer DEMO_REGISTER(t7);
[[vk::binding(8, 0)]]  StructuredBuffer<LightData> spotLightBuffer  DEMO_REGISTER(t8);
[[vk::binding(10, 0)]] RaytracingAccelerationStructure sceneAS DEMO_REGISTER(t10);
[[vk::binding(12, 0)]] StructuredBuffer<RTMaterialData> rtMaterials DEMO_REGISTER(t12);
// P0-2 emissive instances: the direct pass evaluates them as an area light so the *primary* visible
// surface receives the emitter's direct contribution (previously only secondary hits did).
struct DirectEmissiveLight
{
    float4 emissive;   // rgb = emitted radiance
    uint4 meta;        // x = instanceId, y = triangleCount
};
[[vk::binding(9, 0)]] StructuredBuffer<DirectEmissiveLight> directEmissiveLights DEMO_REGISTER(t9);
[[vk::binding(16, 0)]] Texture2D<float4> rtBindlessTextures[kRTBindlessMaterialTextureCapacity] DEMO_REGISTER(t16);

[[vk::binding(0, 2)]] SamplerState linearSampler          DEMO_REGISTER(s0);
[[vk::binding(0, 1)]] RWTexture2D<float4> directDiffuseOut  DEMO_REGISTER(u0);
[[vk::binding(1, 1)]] RWTexture2D<float4> directSpecularOut DEMO_REGISTER(u1);

struct RTDirectParams
{
    float4x4 inverseViewProjection;
    float4 cameraPosition;      // xyz = camera world pos
    float4 sunDirection;        // xyz = normalized direction TO sun, w = sun intensity
    float4 sunColorAndRadius;   // rgb = sun color, w = sun angular radius (radians)
    float4 extentAndInvExtent;  // xy = extent, zw = 1/extent
    float4 params0;             // x = frameIndex, y = pointLightCount, z = spotLightCount, w = maxRisCandidates
    float4 params1;             // x = normalBias, y = alphaTestEnabled, z = bindlessTexCount, w = sunSamples
    // ReSTIR DI (feature 002, T031). Previously unused by the legacy entry.
    float4x4 prevViewProjection; // reprojects a world position into the previous frame
    float4 params2;              // x = light layout revision, y = max temporal M, z = spatial neighbors,
                                // w = spatial radius px
    float4 params3;              // x = emissiveLightCount (P0-2), yzw reserved
};
[[vk::push_constant]] ConstantBuffer<RTDirectParams> directParams;

static const float kDirectPi    = 3.14159265359f;
static const float kDirectTwoPi = 6.28318530718f;

float2 directFbUvToNdc(float2 uv)
{
    float2 ndc = uv * 2.0f - 1.0f;
#if DEMO_FRAMEBUFFER_Y_FLIP
    ndc.y = -ndc.y;
#endif
    return ndc;
}

float3 directDecodeNormalOct(float2 encoded)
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

float3 directReconstructWorld(float2 uv, float depth)
{
    float4 clip = float4(directFbUvToNdc(uv), depth, 1.0f);
    float4 w = mul(directParams.inverseViewProjection, clip);
    return w.xyz / w.w;
}

void directBranchlessONB(float3 n, out float3 b1, out float3 b2)
{
    float sign = n.z >= 0.0f ? 1.0f : -1.0f;
    float a = -1.0f / (sign + n.z);
    float b = n.x * n.y * a;
    b1 = float3(1.0f + sign * n.x * n.x * a, sign * b, -sign * n.x);
    b2 = float3(b, sign + n.y * n.y * a, -n.y);
}

uint directHash(uint v)
{
    v = v * 747796405u + 2891336453u;
    v = ((v >> ((v >> 28u) + 4u)) ^ v) * 277803737u;
    return (v >> 22u) ^ v;
}

float directRand(inout uint state)
{
    state = directHash(state);
    return float(state & 0x00FFFFFFu) * (1.0f / 16777216.0f);
}

// GGX microfacet specular BRDF matching shader.light.slang.
//
// `minLobeWidth` widens the GGX lobe to at least the light's angular extent. A directional
// light is a delta distribution in the deferred path, so a near-mirror surface produced a
// spike orders of magnitude brighter than the actual sun-disc integral that an offline
// renderer resolves -- that was the over-bright highlight tail (p95 0.39 vs Blender 0.25).
// Clamping alpha to the disc radius keeps D's energy (integral ~1) while spreading it, so
// the peak drops without darkening the average.
float3 evalGGXSpecular(float3 N, float3 V, float3 L, float3 F0, float roughness,
                       float minLobeWidth = 0.0f)
{
    const float NdotL = saturate(dot(N, L));
    const float NdotV = max(dot(N, V), 1e-4f);
    if (NdotL <= 0.0f)
        return float3(0, 0, 0);

    const float3 H = normalize(V + L);
    const float NdotH = saturate(dot(N, H));
    const float VdotH = saturate(dot(V, H));

    const float a = max(max(roughness * roughness, 0.002f), minLobeWidth);
    const float a2 = a * a;
    const float denom = NdotH * NdotH * (a2 - 1.0f) + 1.0f;
    const float D = a2 / max(kDirectPi * denom * denom, 1e-6f);

    // Height-correlated Smith G2, i.e. the same visibility term the reference tracer and the RT path use
    // (`introSmithGGXG2`). This used to be the Smith-Schlick-k approximation
    // (k = (r+1)^2/8, gV*gL), which disagrees with the exact G2 by up to ~3x at grazing incidence. Measured
    // on a sunlit wall seen edge-on (`camera-pos=8,1.7,-12`), the k-approximation read -21% against the
    // reference while the exact form removes that gap (verification.md, 2026-12-08).
    const float G = introSmithGGXG2(a, NdotV, NdotL);

    const float3 F = F0 + (1.0f - F0) * pow(1.0f - VdotH, 5.0f);
    return (D * G * F) / max(4.0f * NdotV * NdotL, 1e-4f);
}

bool directAcceptAlphaTest(uint instanceId, uint primIndex, float2 bary)
{
    const uint texCount = uint(directParams.params1.z);
    if (directParams.params1.y < 0.5f || texCount == 0u)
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
        return false;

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

// Closest-hit sun shadow ray returning physical occluder distance for SIGMA penumbra filtering.
// Returns true if lit (miss), false if shadowed (and writes occluderHitDist > 0).
// Overload used by the ReSTIR direct kernels (intro_restir_di*.slang): the caller passes the surface
// normal instead of explicit ray bounds, and the sun is treated as infinitely far.
bool directTraceSunShadow(float3 worldPos, float3 normal, float3 dir, out float outHitDist)
{
    const float3 org = rtTransportPrecisionOrigin(worldPos, normal);
    return directTraceSunShadow(org, dir, 1e-4f, 1e4f, outHitDist);
}

bool directTraceSunShadow(float3 origin, float3 dir, float tMin, float tMax, out float outHitDist)
{
    outHitDist = 0.0f;
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = dir;
    ray.TMin = tMin;
    ray.TMax = tMax;
    RayQuery<RAY_FLAG_SKIP_CLOSEST_HIT_SHADER> q;
    q.TraceRayInline(sceneAS, RAY_FLAG_SKIP_CLOSEST_HIT_SHADER, 0xFF, ray);
    while (q.Proceed())
    {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
        {
            if (directAcceptAlphaTest(q.CandidateInstanceID(),
                                      q.CandidatePrimitiveIndex(),
                                      q.CandidateTriangleBarycentrics()))
            {
                q.CommitNonOpaqueTriangleHit();
            }
        }
    }
    if (q.CommittedStatus() == COMMITTED_NOTHING)
        return true;
    outHitDist = q.CommittedRayT();
    return false;
}

bool directTraceVisibility(float3 origin, float3 dir, float tMin, float tMax)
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
            if (directAcceptAlphaTest(q.CandidateInstanceID(),
                                      q.CandidatePrimitiveIndex(),
                                      q.CandidateTriangleBarycentrics()))
            {
                q.CommitNonOpaqueTriangleHit();
            }
        }
    }
    return q.CommittedStatus() == COMMITTED_NOTHING;
}

float3 sampleSunConeDirection(float3 sunDir, float angularRadius, float2 u)
{
    if (angularRadius <= 1e-5f)
        return sunDir;
    const float r = sqrt(saturate(u.x)) * tan(angularRadius);
    const float phi = kDirectTwoPi * u.y;
    float3 b1, b2;
    directBranchlessONB(sunDir, b1, b2);
    return normalize(sunDir + b1 * (r * cos(phi)) + b2 * (r * sin(phi)));
}

void evalLocalLightUnshadowed(LightData light, float3 worldPos, float3 N, float3 V,
                              float3 F0, float roughness,
                              out float3 outDemodDiff, out float3 outSpec,
                              out float3 outL, out float outDist)
{
    outDemodDiff = float3(0, 0, 0);
    outSpec = float3(0, 0, 0);
    outL = float3(0, 1, 0);
    outDist = 0.0f;

    const float3 toLight = light.positionOrDirection - worldPos;
    outDist = length(toLight);
    if (outDist <= 1e-4f || outDist >= light.range)
        return;

    outL = toLight / outDist;
    const float NdotL = saturate(dot(N, outL));
    if (NdotL <= 0.0f)
        return;

    const float invDistSq = 1.0f / max(outDist * outDist, 0.01f);
    const float dr = outDist / max(light.range, 1e-4f);
    const float rangeAtt = pow(saturate(1.0f - pow(dr, 4.0f)), 2.0f);
    float spotAtt = 1.0f;
    if (light.lightType == LLightTypeSpot)
    {
        const float3 sd = normalize(light.spotDirection);
        const float spotCos = dot(sd, -outL);
        spotAtt = smoothstep(cos(light.spotOuterAngle), cos(light.spotInnerAngle), spotCos);
    }
    const float3 radiance = light.color * (light.intensity * invDistSq * rangeAtt * spotAtt);
    outDemodDiff = radiance * (NdotL / kDirectPi);
    outSpec = radiance * evalGGXSpecular(N, V, outL, F0, roughness) * NdotL;
}

// Emissive area-light contribution at the primary visible surface (P0-2 / FR-003/FR-010).
//
// One emitter instance, one of its triangles, one point on it, all uniformly; the visibility ray is
// bounded by the light distance (the sun helper uses TMax = 1e4 and would treat the emitter itself as an
// occluder, which silently zeroed this term when it was first wired). Shared with the ReSTIR direct
// kernel through this include, so Step 4 and Step 8 cannot disagree on emitter lighting.
void evalEmissiveDirectLight(float3 worldPos, float3 N, float3 V, float3 F0, float roughness,
                             inout uint rng, out float3 outDemodDiff, out float3 outSpec,
                             out float outHitDist)
{
    outDemodDiff = float3(0, 0, 0);
    outSpec = float3(0, 0, 0);
    outHitDist = 0.0f;

    const uint emissiveCount = uint(max(directParams.params3.x, 0.0f) + 0.5f);
    if (emissiveCount == 0u)
    {
        return;
    }
    const uint eIdx = min(uint(directRand(rng) * float(emissiveCount)), emissiveCount - 1u);
    const DirectEmissiveLight e = directEmissiveLights[eIdx];
    const uint triCount = e.meta.y;
    if (triCount == 0u)
    {
        return;
    }
    const uint tri = min(uint(directRand(rng) * float(triCount)), triCount - 1u);
    const RTInstance eInst = instanceShading[e.meta.x];
    if ((eInst.geometry.w & 1u) == 0u)
    {
        return;
    }
    const uint ib = eInst.geometry.y + tri * 12u;
    const uint st = eInst.geometry.z;
    const uint vb = eInst.geometry.x;
    const uint i0 = indexArena.Load(ib);
    const uint i1 = indexArena.Load(ib + 4u);
    const uint i2 = indexArena.Load(ib + 8u);
    const float3 p0 = asfloat(vertexArena.Load3(vb + i0 * st));
    const float3 p1 = asfloat(vertexArena.Load3(vb + i1 * st));
    const float3 p2 = asfloat(vertexArena.Load3(vb + i2 * st));
    const float3 cr = cross(p1 - p0, p2 - p0);
    const float twiceArea = length(cr);
    if (twiceArea <= 1e-10f)
    {
        return;
    }
    const float ru = directRand(rng);
    const float rv = directRand(rng);
    const float su = sqrt(ru);
    const float3 lp = p0 * (1.0f - su) + p1 * (su * (1.0f - rv)) + p2 * (su * rv);
    float3 ln = cr / twiceArea;
    const float3 toLight = lp - worldPos;
    const float distSq = max(dot(toLight, toLight), 1e-6f);
    const float dist = sqrt(distSq);
    const float3 Le = toLight / dist;
    if (dot(ln, -Le) < 0.0f)
    {
        ln = -ln;
    }
    const float cosL = saturate(dot(ln, -Le));
    const float cosS = saturate(dot(N, Le));
    if (cosL <= 1e-4f || cosS <= 0.0f)
    {
        return;
    }
    const float3 org = rtTransportPrecisionOrigin(worldPos, N);
    if (!directTraceVisibility(org, Le, 1e-4f, dist - 1e-3f))
    {
        outHitDist = dist;
        return;
    }
    const float area = 0.5f * twiceArea;
    const float pdfArea = 1.0f / (float(emissiveCount) * float(triCount) * area);
    const float3 radiance = e.emissive.rgb * (cosL / (distSq * pdfArea));
    outDemodDiff = radiance * (cosS / kDirectPi);
    outSpec = radiance * evalGGXSpecular(N, V, Le, F0, roughness) * cosS;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void CS_StochasticDirectLight(uint3 tid : SV_DispatchThreadID)
{
    const uint2 extent = uint2(directParams.extentAndInvExtent.xy);
    if (tid.x >= extent.x || tid.y >= extent.y)
        return;

    const float2 uv = (float2(tid.xy) + 0.5f) * directParams.extentAndInvExtent.zw;
    uint fullW = extent.x, fullH = extent.y;
    sceneDepth.GetDimensions(fullW, fullH);
    const int2 fullCoord = clamp(int2(uv * float2(fullW, fullH)), int2(0, 0), int2(fullW - 1u, fullH - 1u));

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

    // Distance-scaled bias prevents self-intersection on grazing surfaces far from camera.
    const float camDist = length(directParams.cameraPosition.xyz - worldPos);
    const float normalBias = max(directParams.params1.x, 0.005f) * (1.0f + camDist * 0.002f);
    // Slope-scaled offset: at grazing angles (wall/floor creases, arch corners) a purely normal
    // offset is not enough and the shadow ray immediately re-hits its own surface, which shows up
    // as a dark halo in the corner. Scaling by 1/max(N.L, 0.15) keeps the offset perpendicular to
    // the *ray* rather than to the surface, and starting the ray past that offset (tMin) removes
    // the self-intersection that survives the origin shift.
    const float3 rayOrigin = worldPos + N * normalBias;

    const uint frameIndex = uint(directParams.params0.x);
    uint rng = directHash(tid.x * 1973u + tid.y * 9277u + frameIndex * 26699u + 17u);

    float3 totalDemodDiffuse = float3(0, 0, 0);
    float3 totalSpecular = float3(0, 0, 0);
    float occluderHitDist = 0.0f;

    // 1. Directional Sun (soft area-disc shadow ray + SIGMA occluder hit distance)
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
                // Advance both the origin and tMin along L: the shadow-ray origin is pushed off the
                // surface in the light direction so coplanar/creased geometry cannot self-occlude.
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

    // 1b. Emissive area lights (P0-2), shared with the ReSTIR direct kernel.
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

    // 2. Local Point & Spot Lights via RIS (M <= 8 candidates -> 1 visibility ray)
    const uint pointCount = uint(directParams.params0.y);
    const uint spotCount = uint(directParams.params0.z);
    const uint totalLocal = pointCount + spotCount;
    if (totalLocal > 0u)
    {
        // M=1 is Step 4's plain single-sample MC NEE; the old floor of 4 made the Step 4
        // preset identical to Step 7 (T030).
        const uint M = clamp(uint(directParams.params0.w), 1u, min(totalLocal, 8u));
        float wSum = 0.0f;
        float selTarget = 0.0f;
        float3 selDiff = float3(0, 0, 0);
        float3 selSpec = float3(0, 0, 0);
        float3 selL = float3(0, 1, 0);
        float selDist = 0.0f;

        const float3 kD = (1.0f - F0) * (1.0f - metallic);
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

            const float proposalScale = (totalLocal <= M) ? float(M) : float(totalLocal);
            const float w = targetPdf * proposalScale;
            wSum += w;
            if (directRand(rng) * wSum < w)
            {
                selTarget = targetPdf;
                selDiff = dDiff;
                selSpec = dSpec;
                selL = L;
                selDist = dist;
            }
        }

        if (selTarget > 1e-6f && wSum > 0.0f)
        {
            const float localSlopeBias = normalBias / max(dot(N, selL), 0.15f);
            const float3 localOrigin = rayOrigin + selL * localSlopeBias;
            if (directTraceVisibility(localOrigin, selL, localSlopeBias, max(selDist - 0.02f, 0.0f)))
            {
                const float risWeight = (wSum / float(M)) / selTarget;
                totalDemodDiffuse += selDiff * risWeight;
                totalSpecular += selSpec * risWeight;
            }
        }
    }

    // Sanitise before writing: a single Inf/NaN texel would permanently poison the
    // temporal history, and modulated NaN survives the lighting composite as black.
    if (!all(isfinite(totalDemodDiffuse)))
        totalDemodDiffuse = float3(0, 0, 0);
    if (!all(isfinite(totalSpecular)))
        totalSpecular = float3(0, 0, 0);
    if (!isfinite(occluderHitDist))
        occluderHitDist = 0.0f;

    // Carry physical occluder hit distance in .a for SIGMA penumbra-adaptive SignalReconstruction.
    directDiffuseOut[tid.xy] = float4(clamp(max(totalDemodDiffuse, float3(0, 0, 0)),
                                            float3(0, 0, 0), float3(1024, 1024, 1024)),
                                      occluderHitDist);
    directSpecularOut[tid.xy] = float4(clamp(max(totalSpecular, float3(0, 0, 0)),
                                             float3(0, 0, 0), float3(1024, 1024, 1024)),
                                       occluderHitDist);
}
