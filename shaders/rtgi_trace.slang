// rtgi_trace.slang — pure ray-traced global illumination (inline RayQuery).
//
// Unlike the DDGI/Flax probe pipeline this GI term is not probe based: for every
// shaded pixel it traces cosine-weighted hemisphere rays against the scene TLAS
// and accumulates one-bounce radiance (hit albedo * environment + sun). The result
// is a screen-space irradiance texture that shader.light.slang consumes instead of
// the probe irradiance when RTGI is enabled.
//
// Compiled Slang -> HLSL (cs_6_5) -> DXC -> MSC inline RayQuery kernel, matching
// the root signature used by tools/rt_kernel_compile.c:
//   SRV t0..t10, UAV u0..u1, sampler s0..s4, CBV b0.

#include "shader_io.h"

[[vk::binding(0, 0)]] Texture2D<float4> environmentTex   DEMO_REGISTER(t0); // equirect environment
[[vk::binding(1, 0)]] Texture2D<float4> gbufferPacked    DEMO_REGISTER(t1); // oct normal, metallic, ao
[[vk::binding(2, 0)]] Texture2D<float>  sceneDepth       DEMO_REGISTER(t2); // reverse-Z depth
[[vk::binding(4, 0)]] RaytracingAccelerationStructure sceneAS DEMO_REGISTER(t10);
// Hit-surface re-projection: sampling the GBuffer at the hit's screen position gives
// the real per-material albedo/normal so the bounce is not a flat ambient term.
[[vk::binding(7, 0)]] Texture2D<float4> gbufferBaseColor DEMO_REGISTER(t5);

[[vk::binding(5, 0)]] SamplerState linearSampler         DEMO_REGISTER(s0);
[[vk::binding(6, 0)]] RWTexture2D<float4> rtgiOut        DEMO_REGISTER(u0);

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
};
[[vk::push_constant]] ConstantBuffer<RTGIParams> rtgiParams;

static const float kRTGITwoPi = 6.28318530718f;
static const float kRTGIPi = 3.14159265359f;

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
    return float2(u, 1.0f - v);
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

// Robust orthonormal basis (Duff et al. 2017).
void rtgiBranchlessONB(float3 n, out float3 b1, out float3 b2)
{
    float sign = n.z >= 0.0 ? 1.0 : -1.0;
    float a = -1.0 / (sign + n.z);
    float b = n.x * n.y * a;
    b1 = float3(1.0 + sign * n.x * n.x * a, sign * b, -sign * n.x);
    b2 = float3(b, sign + n.y * n.y * a, -n.y);
}

// PCG-ish integer hash so each pixel/frame gets a decorrelated hemisphere offset.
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

    for (uint rayIndex = 0; rayIndex < raysPerPixel; ++rayIndex)
    {
        const float u0 = frac(jitter + float(rayIndex) / float(raysPerPixel));
        const float u1 = rtgiRadicalInverse(rayIndex * 2654435761u + pixelHash);
        const float3 rayDir = rtgiCosineHemisphere(float2(u0, u1), normal);

        RayDesc ray;
        ray.Origin = radianceOffset;
        ray.Direction = rayDir;
        ray.TMin = 0.0f;
        ray.TMax = maxDistance;
        RayQuery<RAY_FLAG_NONE> query;
        query.TraceRayInline(sceneAS, RAY_FLAG_NONE, 0xFF, ray);
        query.Proceed();

        if (query.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
        {
            const float3 hitPosition = radianceOffset + rayDir * query.CommittedRayT();

            // Re-project the hit into the GBuffer to recover its material albedo and
            // world normal. The per-instance draw-data buffer is intentionally NOT used
            // here: the TLAS instance id can drift from the draw-record slot and a bad
            // read poisons the accumulator with NaN (which tone-maps to black).
            float3 hitAlbedo = float3(0.6f, 0.6f, 0.6f);
            float3 hitNormal = -rayDir;
            const float4 hitClip = mul(rtgiParams.viewProjection, float4(hitPosition, 1.0));
            if (hitClip.w > 1.0e-4f)
            {
                const float2 hitUv = rtgiNdcToFramebufferUv(hitClip.xy / hitClip.w);
                if (all(hitUv >= 0.0f) && all(hitUv <= 1.0f))
                {
                    const float4 baseSample = gbufferBaseColor.SampleLevel(linearSampler, hitUv, 0.0f);
                    const float4 packedSample = gbufferPacked.SampleLevel(linearSampler, hitUv, 0.0f);
                    if (max(baseSample.r, max(baseSample.g, baseSample.b)) > 0.01f)
                        hitAlbedo = baseSample.rgb;
                    const float3 sampledNormal = rtgiDecodeNormalOct(packedSample.rg);
                    if (dot(sampledNormal, sampledNormal) > 0.1f)
                        hitNormal = sampledNormal;
                }
            }
            if (max(hitAlbedo.r, max(hitAlbedo.g, hitAlbedo.b)) < 0.01f)
                hitAlbedo = float3(0.6f, 0.6f, 0.6f);

            // One bounce: sky irradiance arrives along the hit normal, direct sun is
            // cosine weighted. The light pass applies the diffuse /PI and the view
            // material's base colour.
            const float3 skyIrradiance = rtgiSampleEnvironment(hitNormal);
            const float sunNdotL = saturate(dot(hitNormal, normalize(rtgiParams.sunDirection.xyz)));
            const float3 sunRadiance = rtgiParams.sunColor.rgb * (rtgiParams.sunDirection.w * sunNdotL);
            accumulated += max(hitAlbedo, float3(0, 0, 0)) * (skyIrradiance + sunRadiance);
        }
        else
        {
            accumulated += rtgiSampleEnvironment(rayDir);
        }
    }

    float3 irradiance = accumulated * (1.0f / float(raysPerPixel));
    // Guard against NaN/inf from degenerate directions; the tone mapper would turn
    // those into pure black and hide the whole indirect term.
    if (!all(isfinite(irradiance)))
        irradiance = float3(0.0f, 0.0f, 0.0f);
    irradiance = clamp(irradiance, float3(0.0f, 0.0f, 0.0f), float3(64.0f, 64.0f, 64.0f));
    rtgiOut[dispatchThreadId.xy] =
        float4(irradiance * max(rtgiParams.params0.z, 0.0f), 1.0f);
}
