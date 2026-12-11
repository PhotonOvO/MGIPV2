// rtgi_spatial.slang — NRD-inspired (ReBLUR + SIGMA) variance-guided, tangent-plane,
// hit-distance & roughness-adaptive 5x5 A-Trous spatial filter for all Hybrid RT signals.
//
// Core upgrades:
//  1. Tangent-Plane Distance Depth Weight (`|dot(P_s - P_c, N_c)|`): eliminates
//     grazing-angle over-rejection on receding floors/walls while preserving sharp
//     silhouette and pillar discontinuities.
//  2. True Temporal Variance-Guided Luminance Weight (SVGF / ReBLUR): uses 3x3
//     filtered temporal variance `sigma = sqrt(max(E[L^2] - E[L]^2, 0))` from
//     `spatialAux` so converged edges stay crisp while noisy regions smooth cleanly.
//  3. Hit-Distance & Roughness / SIGMA Penumbra-Adaptive Filter Step:
//     - Direct Shadows (SIGMA): scales kernel radius by physical penumbra width
//       `occluderDist * tan(sunAngularRadius) / viewZ` -> razor-sharp contact shadows,
//       silky-smooth distant penumbras.
//     - Reflections (ReBLUR): scales kernel by `roughness^2 * hitDist / viewZ` ->
//       crisp contact reflections & sharp mirror reflections, smooth rough lobes.
//     - Diffuse GI: tightens footprint in close crevices (`hitDist < 0.35m`).
#include "shader_io.h"

[[vk::binding(0, 0)]]
Texture2D<float4> spatialInput;
[[vk::binding(1, 0)]]
Texture2D<float> spatialDepth;
[[vk::binding(2, 0)]]
Texture2D<float4> spatialNormal;
[[vk::binding(3, 0)]]
RWTexture2D<float4> spatialOutput;
[[vk::binding(4, 0)]]
Texture2D<float4> spatialGBuffer0;
[[vk::binding(5, 0)]]
Texture2D<float4> spatialAux;
[[vk::binding(6, 0)]]
ConstantBuffer<CameraUniforms> camera;

[[vk::push_constant]]
ConstantBuffer<SignalReconPushConstants> spatialPush;

static const uint kSignalDiffuseGI          = 0u;
static const uint kSignalSpecularReflection = 1u;
static const uint kSignalDirectDiffuse      = 2u;
static const uint kSignalDirectSpecular     = 3u;
static const uint kSignalAmbientOcclusion   = 4u;

float2 spatialFbUvToNdc(float2 uv)
{
    float2 ndc = uv * 2.0 - 1.0;
#if DEMO_FRAMEBUFFER_Y_FLIP
    ndc.y = -ndc.y;
#endif
    return ndc;
}

float3 spatialDecodeNormalOct(float2 encoded)
{
    float2 f = encoded * 2.0 - 1.0;
    float3 n = float3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
    if(n.z < 0.0)
    {
        float2 signNotZero = float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
        n.xy = (1.0 - abs(n.yx)) * signNotZero;
    }
    return normalize(n);
}

float3 spatialReconstructWorld(float2 uv, float depth)
{
    float4 clip = float4(spatialFbUvToNdc(uv), depth, 1.0);
    float4 w = mul(camera.inverseViewProjection, clip);
    return w.xyz / w.w;
}

float spatialLuminance(float3 c)
{
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

// Estimate the primary surface reflectance for filtering traced, already BRDF-weighted radiance.
// Using a ratio keeps a center sample identical and preserves texture across a flat metallic wall.
float3 spatialSpecularReflectance(float4 base, float metallic, float3 n, float3 world)
{
    const float3 f0 = lerp(float3(0.04), saturate(base.rgb), saturate(metallic));
    const float nDotV = saturate(dot(n, normalize(camera.cameraPosition - world)));
    const float grazing = pow(1.0f - nDotV, 5.0f);
    return max(lerp(f0, max(f0, 1.0f - saturate(base.a)), grazing), float3(0.02));
}

[shader("compute")]
[numthreads(8, 8, 1)]
void kernelRTGISpatial(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    const uint2 size = uint2(spatialPush.params0.xy);
    if(dispatchThreadId.x >= size.x || dispatchThreadId.y >= size.y)
    {
        return;
    }
    const int2 coord = int2(dispatchThreadId.xy);
    const float baseStep = max(spatialPush.params0.z, 1.0);
    const uint signalKind = uint(spatialPush.params0.w + 0.5);
    const float planeDistScale = spatialPush.params1.x;
    const float normalPower = spatialPush.params1.y;
    const float variancePhiL = spatialPush.params1.z;
    const float roughnessWeight = spatialPush.params1.w;
    const float hitDistAdaptive = saturate(spatialPush.params2.x);
    const float sunTanRadius = max(spatialPush.params2.y, 0.0);

    uint fullW = size.x;
    uint fullH = size.y;
    spatialDepth.GetDimensions(fullW, fullH);
    const int2 fullSize = int2(max(fullW, 1u), max(fullH, 1u));
    const float2 invSize = 1.0 / float2(size);
    const float2 centerUv = (float2(coord) + 0.5) * invSize;
    const int2 centerFull = clamp(int2(centerUv * float2(fullSize)), int2(0, 0), fullSize - int2(1, 1));

    float4 center = spatialInput.Load(int3(coord, 0));
    if(!all(isfinite(center)))
    {
        center = float4(0.0, 0.0, 0.0, 0.0);
    }
    const float centerHistory = center.a;
    const float centerDepth = spatialDepth.Load(int3(centerFull, 0));
    if(centerDepth <= 0.0001 || centerHistory < 0.0)
    {
        spatialOutput[dispatchThreadId.xy] = center;
        return;
    }

    const float4 centerPacked = spatialNormal.Load(int3(centerFull, 0));
    const float3 centerNormal = spatialDecodeNormalOct(centerPacked.rg);
    const float4 centerBase = spatialGBuffer0.Load(int3(centerFull, 0));
    const float centerRoughness = saturate(centerBase.a);
    const float centerLum = spatialLuminance(center.rgb);
    const float3 centerWorld = spatialReconstructWorld(centerUv, centerDepth);
    const float3 centerReflectance = signalKind == kSignalSpecularReflection
        ? spatialSpecularReflectance(centerBase, centerPacked.b, centerNormal, centerWorld)
        : float3(1.0);
    const float viewDist = max(length(camera.cameraPosition - centerWorld), 0.05);

    // 3x3 bilateral-weighted Gaussian temporal std estimate (SVGF / NRD ReBLUR) + filtered hit distance.
    // aux.g now stores temporal std directly (clamped <= 1024) rather than E[L^2] to prevent FP16 overflow.
    // Weight variance taps by normal and luminance proximity so a bright specular highlight on an adjacent
    // pixel cannot inflate lumDenom and smear white blobs into dark neighbours.
    float varSum = 0.0;
    float varWeight = 0.0;
    const float4 centerAux = spatialAux.Load(int3(coord, 0));
    const float hitDist = (all(isfinite(centerAux))) ? max(centerAux.b, 0.0) : 0.0;
    const float gk[3] = { 0.25, 0.5, 0.25 };
    [unroll]
    for(int vy = -1; vy <= 1; ++vy)
    {
        [unroll]
        for(int vx = -1; vx <= 1; ++vx)
        {
            const int2 vc = clamp(coord + int2(vx, vy), int2(0, 0), int2(size) - int2(1, 1));
            const float4 aux = spatialAux.Load(int3(vc, 0));
            if(!all(isfinite(aux)))
            {
                continue;
            }
            const float s = clamp(aux.g, 0.0, 1024.0);
            float gw = gk[vx + 1] * gk[vy + 1];
            if(vx != 0 || vy != 0)
            {
                const float2 vUv = (float2(vc) + 0.5) * invSize;
                const int2 vFull = clamp(int2(vUv * float2(fullSize)), int2(0, 0), fullSize - int2(1, 1));
                const float3 vNormal = spatialDecodeNormalOct(spatialNormal.Load(int3(vFull, 0)).rg);
                if(dot(vNormal, centerNormal) < 0.85)
                {
                    continue;
                }
                const float vLuma = max(aux.a, 0.0);
                gw *= exp(-abs(vLuma - centerLum) / max(centerLum + 0.5, 0.5));
            }
            varSum += (s * s) * gw;
            varWeight += gw;
        }
    }
    const float temporalStd = sqrt(max(varSum / max(varWeight, 1e-4), 0.0));

    // --- NRD Hit-Distance / Roughness / SIGMA Penumbra-Adaptive Filter Footprint ---
    float stepScale = 1.0;
    if(hitDistAdaptive > 0.0)
    {
        if(signalKind == kSignalSpecularReflection)
        {
            // Smooth mirrors and close contact reflections shrink footprint sharply.
            const float lobeFootprint = saturate(centerRoughness * centerRoughness * 4.0)
                                      * saturate(hitDist / max(viewDist * 0.12, 0.15));
            stepScale = lerp(1.0, lerp(0.25, 1.0, lobeFootprint), hitDistAdaptive);
        }
        else if(signalKind == kSignalDirectDiffuse || signalKind == kSignalDirectSpecular)
        {
            // SIGMA penumbra scaling: contact shadows (small occluderDist) stay razor sharp;
            // distant roof/arch occluders open the filter radius to smooth soft penumbra.
            if(hitDist > 1e-4 && sunTanRadius > 1e-5)
            {
                const float penumbraWorld = hitDist * sunTanRadius;
                const float penumbraPixels = (penumbraWorld / viewDist) * float(size.y) * 0.75;
                const float penumbraNorm = saturate(penumbraPixels / 6.0);
                stepScale = lerp(1.0, lerp(0.25, 1.0, penumbraNorm), hitDistAdaptive);
            }
        }
        else if(signalKind == kSignalDiffuseGI)
        {
            // Preserve crisp contact crevices when bounce hit distance is very short (< 0.4m).
            const float contactScale = saturate(hitDist / 0.45);
            stepScale = lerp(1.0, lerp(0.5, 1.0, contactScale), hitDistAdaptive);
        }
    }
    const float effectiveStep = max(baseStep * stepScale, 0.5);

    // Variance-guided luminance denominator (boosted slightly on fresh disoccluded pixels).
    const float historyBoost = lerp(2.0, 1.0, saturate(centerHistory / 4.0));
    const float lumDenom = max(variancePhiL * (temporalStd + 0.015) * historyBoost, 0.02);

    // Distance-normalized tangent-plane tolerance (~1.5% of view distance).
    const float invPlaneTol = planeDistScale / max(viewDist * 0.025, 0.01);

    // B3-spline 5x5 a-trous kernel.
    const float k[5] = { 0.0625, 0.25, 0.375, 0.25, 0.0625 };
    float3 sum = float3(0, 0, 0);
    float weightSum = 0.0;
    [unroll]
    for(int y = -2; y <= 2; ++y)
    {
        [unroll]
        for(int x = -2; x <= 2; ++x)
        {
            const int2 offset = int2(round(float2(x, y) * effectiveStep));
            const int2 sampleCoord = clamp(coord + offset, int2(0, 0), int2(size) - int2(1, 1));
            float4 s = spatialInput.Load(int3(sampleCoord, 0));
            if(s.a < 0.0 || !all(isfinite(s)))
            {
                continue;
            }
            const float2 sampleUv = (float2(sampleCoord) + 0.5) * invSize;
            const int2 sampleFull = clamp(int2(sampleUv * float2(fullSize)), int2(0, 0), fullSize - int2(1, 1));
            const float sDepth = spatialDepth.Load(int3(sampleFull, 0));
            if(sDepth <= 0.0001)
            {
                continue;
            }
            const float4 sPacked = spatialNormal.Load(int3(sampleFull, 0));
            const float3 sNormal = spatialDecodeNormalOct(sPacked.rg);
            const float3 sWorld = spatialReconstructWorld(sampleUv, sDepth);

            const float4 sBase = spatialGBuffer0.Load(int3(sampleFull, 0));
            if(signalKind == kSignalSpecularReflection)
            {
                s.rgb *= centerReflectance / spatialSpecularReflectance(sBase, sPacked.b, sNormal, sWorld);
            }

            // Tangent-plane distance: ~0 across flat grazing floors/walls, large across steps.
            const float planeDist = abs(dot(sWorld - centerWorld, centerNormal));
            const float depthWeight = exp(-planeDist * invPlaneTol);
            const float normalWeight = pow(max(dot(sNormal, centerNormal), 0.0), normalPower);
            const float lumWeight = (variancePhiL > 0.0)
                ? exp(-abs(spatialLuminance(s.rgb) - centerLum) / lumDenom)
                : 1.0;

            float roughWeight = 1.0;
            if(roughnessWeight > 0.0)
            {
                const float sRoughness = saturate(sBase.a);
                roughWeight = exp(-abs(sRoughness - centerRoughness) * roughnessWeight);
            }
            const float kernelWeight = k[x + 2] * k[y + 2];
            const float w = kernelWeight * depthWeight * normalWeight * lumWeight * roughWeight;
            sum += s.rgb * w;
            weightSum += w;
        }
    }
    float3 filtered = weightSum > 0.0 ? sum / weightSum : center.rgb;
    if(!all(isfinite(filtered)))
    {
        filtered = center.rgb;
    }
    spatialOutput[dispatchThreadId.xy] = float4(clamp(filtered, float3(0, 0, 0), float3(1024, 1024, 1024)),
                                                centerHistory);
}
