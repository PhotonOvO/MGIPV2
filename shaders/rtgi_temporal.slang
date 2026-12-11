// rtgi_temporal.slang — NRD-inspired (ReBLUR + SIGMA) temporal accumulation for
// Hybrid RT signals (Diffuse RTGI, Pure RT Reflection, Stochastic Direct, RTAO).
//
// Core upgrades over basic single-history temporal blending:
//  1. Fast / Slow Dual-History Anti-Lag (ReBLUR): tracks fast-response luminance
//     (max ~3 frames) alongside slow history in `temporalAuxOutput.r`; when fast
//     and slow diverge (moving shadow, toggling light, sweeping reflection), clamps
//     effective history length downward so ghosting clears in 2-3 frames while static
//     surfaces retain full slow-history smoothness.
//  2. Temporal Second-Moment Tracking (`temporalAuxOutput.g`): accumulates E[L^2]
//     for true SVGF / ReBLUR variance-guided A-Trous spatial filtering.
//  3. Temporally Stabilized Hit / Penumbra Distance (`temporalAuxOutput.b`): feeds
//     hit-distance-adaptive contact sharpening (ReBLUR) and physical penumbra kernel
//     scaling (SIGMA) in the spatial pass.
//  4. Parallax-Aware Reflection Reprojection (`signalKind == 1`): blends virtual
//     reflected hit point reprojection (smooth) with surface motion vector (rough).
#include "shader_io.h"

[[vk::binding(0, 0)]]
Texture2D<float4> temporalRaw;
[[vk::binding(1, 0)]]
Texture2D<float4> temporalHistory;
[[vk::binding(2, 0)]]
Texture2D<float> temporalDepth;
[[vk::binding(3, 0)]]
Texture2D<float4> temporalNormal;
[[vk::binding(4, 0)]]
Texture2D<float> temporalPrevDepth;
[[vk::binding(5, 0)]]
ConstantBuffer<CameraUniforms> camera;
[[vk::binding(6, 0)]]
RWTexture2D<float4> temporalOutput;
[[vk::binding(7, 0)]]
Texture2D<float2> temporalVelocity;
[[vk::binding(8, 0)]]
Texture2D<float2> temporalPrevNormal;
[[vk::binding(9, 0)]]
Texture2D<float4> temporalGBuffer0;
[[vk::binding(10, 0)]]
Texture2D<float4> temporalAuxHistory;
[[vk::binding(11, 0)]]
RWTexture2D<float4> temporalAuxOutput;

[[vk::push_constant]]
ConstantBuffer<SignalReconPushConstants> temporalPush;

static const uint kSignalDiffuseGI          = 0u;
static const uint kSignalSpecularReflection = 1u;
static const uint kSignalDirectDiffuse      = 2u;
static const uint kSignalDirectSpecular     = 3u;
static const uint kSignalAmbientOcclusion   = 4u;

float2 temporalFbUvToNdc(float2 uv)
{
    float2 ndc = uv * 2.0 - 1.0;
#if DEMO_FRAMEBUFFER_Y_FLIP
    ndc.y = -ndc.y;
#endif
    return ndc;
}

float2 temporalNdcToFbUv(float2 ndc)
{
    float2 uv = ndc * 0.5 + 0.5;
#if DEMO_FRAMEBUFFER_Y_FLIP
    uv.y = 1.0 - uv.y;
#endif
    return uv;
}

float3 temporalDecodeNormalOct(float2 encoded)
{
    float2 f = encoded * 2.0 - 1.0;
    float3 n = float3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
    if(n.z < 0.0)
    {
        float2 s = float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
        n.xy = (1.0 - abs(n.yx)) * s;
    }
    return normalize(n);
}

float3 temporalReconstructWorld(float2 uv, float depth)
{
    float4 clip = float4(temporalFbUvToNdc(uv), depth, 1.0);
    float4 w = mul(camera.inverseViewProjection, clip);
    return w.xyz / w.w;
}

float temporalLuminance(float3 c)
{
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

[shader("compute")]
[numthreads(8, 8, 1)]
void kernelRTGITemporal(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    const uint2 size = uint2(temporalPush.params0.xy);
    if(dispatchThreadId.x >= size.x || dispatchThreadId.y >= size.y)
    {
        return;
    }
    const int2 coord = int2(dispatchThreadId.xy);
    const float2 uv = (float2(coord) + 0.5) / float2(size);
    const float maxSlowFrames = max(temporalPush.params0.z, 1.0);
    const uint signalKind = uint(temporalPush.params0.w + 0.5);
    const bool isParallaxReflection = (signalKind == kSignalSpecularReflection);
    const float varianceClampSigma = temporalPush.params1.x;
    const float antiLagStrength = saturate(temporalPush.params1.y);
    const float maxFastFrames = max(temporalPush.params1.z, 1.0);
    const bool rawHasHitDist = temporalPush.params1.w > 0.5;

    uint fullW = size.x;
    uint fullH = size.y;
    temporalDepth.GetDimensions(fullW, fullH);
    const int2 fullSize = int2(max(fullW, 1u), max(fullH, 1u));
    const int2 fullCoord = clamp(int2(uv * float2(fullSize)), int2(0, 0), fullSize - int2(1, 1));

    // Only rgba16 targets written by our own kernels are sampled here, but a single
    // uninitialised (NaN) history texel would otherwise poison this pixel forever, so
    // every value that reaches the accumulation is sanitised first.
    float4 raw = temporalRaw.Load(int3(coord, 0));
    if(!all(isfinite(raw.rgb)))
    {
        raw.rgb = float3(0.0, 0.0, 0.0);
    }
    if(!isfinite(raw.a))
    {
        raw.a = 0.0;
    }
    const float depth = temporalDepth.Load(int3(fullCoord, 0));
    if(depth <= 0.0001)
    {
        temporalOutput[dispatchThreadId.xy] = float4(raw.rgb, isParallaxReflection ? -1.0 : 0.0);
        temporalAuxOutput[dispatchThreadId.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }
    // Preserve untraced reflection sentinel (a < 0) for matte rough pixels.
    if(isParallaxReflection && raw.a < 0.0)
    {
        temporalOutput[dispatchThreadId.xy] = float4(0.0, 0.0, 0.0, -1.0);
        temporalAuxOutput[dispatchThreadId.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    const float3 currNormal = temporalDecodeNormalOct(temporalNormal.Load(int3(fullCoord, 0)).rg);
    const float roughness = saturate(temporalGBuffer0.Load(int3(fullCoord, 0)).a);
    const float2 velocity = temporalVelocity.Load(int3(fullCoord, 0));

    const float3 worldPos = temporalReconstructWorld((float2(fullCoord) + 0.5) / float2(fullSize), depth);
    // Project into the previous frame's *rendered* (jittered) clip space when TAA/MetalFX jitter
    // is active so the bilinear tap lands on the exact texel that rendered `worldPos`, rather than
    // being shifted by the Halton jitter delta between frames.
    const float4 prevClip = mul(camera.prevJitteredViewProjection, float4(worldPos, 1.0));
    const float2 surfacePrevUv = (prevClip.w > 1.0e-4)
        ? temporalNdcToFbUv(prevClip.xy / prevClip.w)
        : (uv - velocity);

    const float rawHitDist = rawHasHitDist ? max(raw.a, 0.0) : 0.0;

    // Parallax-aware reflection virtual-hit reprojection on glossy surfaces.
    float2 prevUv = surfacePrevUv;
    float parallaxFactor = 0.0;
    if(isParallaxReflection && rawHitDist > 0.01)
    {
        const float3 viewVec = worldPos - camera.cameraPosition;
        const float viewDist = length(viewVec);
        if(viewDist > 1.0e-4)
        {
            const float3 virtualPos = worldPos + (viewVec / viewDist) * min(rawHitDist, 50.0);
            const float4 prevVirtualClip = mul(camera.prevJitteredViewProjection, float4(virtualPos, 1.0));
            if(prevVirtualClip.w > 1.0e-4)
            {
                const float2 parallaxUv = temporalNdcToFbUv(prevVirtualClip.xy / prevVirtualClip.w);
                if(all(parallaxUv >= float2(0.0, 0.0)) && all(parallaxUv <= float2(1.0, 1.0)))
                {
                    parallaxFactor = saturate(1.0 - roughness * 2.0);
                    prevUv = lerp(surfacePrevUv, parallaxUv, parallaxFactor);
                }
            }
        }
    }

    float3 historyColor = float3(0, 0, 0);
    float historyLen = 0.0;
    float prevFastLuma = 0.0;
    float prevTemporalStd = 0.0;
    float prevHitDist = rawHitDist;

    // `params2.w` = resetHistory: the light set (position/intensity/count) changed this frame, so the
    // accumulated history describes a different lighting state. Skipping the tap block leaves
    // historyLen = 0 and the composite falls back to the raw sample, exactly like a disocclusion.
    const bool historyCleared = temporalPush.params2.w > 0.5;
    if(!historyCleared && prevClip.w > 0.0 && all(prevUv >= float2(0, 0)) && all(prevUv <= float2(1, 1)))
    {
        const float2 prevPixel = prevUv * float2(size) - 0.5;
        const int2 base = int2(floor(prevPixel));
        const float2 frac = prevPixel - float2(base);
        float3 acc = float3(0, 0, 0);
        float wsum = 0.0;
        float lenAcc = 0.0;
        float4 auxAcc = float4(0, 0, 0, 0);
        // Single linear depth space (feature 002, T034): the tap's previous-frame depth texel is
        // turned back into a world position with the previous inverse view-projection and compared
        // with THIS surface's world position, normalised by the expected view distance. Both sides
        // are therefore the same physical quantity; the old code compared `prevClip.w` against
        // `near/ndcDepth`, two different parameterisations whose systematic scale factor forced a
        // 0.30..0.45 tolerance (and silently turned the pass into a no-op at 0.05).
        const float expectedViewDist = max(prevClip.w, 1.0e-4);
        const float depthTol = clamp(temporalPush.params2.z, 0.01, 0.15);
        const float normalTol = lerp(0.85, 0.70, parallaxFactor);
        [unroll]
        for(int j = 0; j <= 1; ++j)
        {
            [unroll]
            for(int i = 0; i <= 1; ++i)
            {
                const int2 tap = clamp(base + int2(i, j), int2(0, 0), int2(size) - int2(1, 1));
                const float bw = (i == 0 ? (1.0 - frac.x) : frac.x) * (j == 0 ? (1.0 - frac.y) : frac.y);
                const float2 tapUv = (float2(tap) + 0.5) / float2(size);
                const int2 tapFull = clamp(int2(tapUv * float2(fullSize)), int2(0, 0), fullSize - int2(1, 1));
                const float prevDepth = temporalPrevDepth.Load(int3(tapFull, 0));
                const float3 prevN = temporalDecodeNormalOct(temporalPrevNormal.Load(int3(tapFull, 0)));
                const float nDot = dot(currNormal, prevN);
                const float2 tapUvNdc = temporalFbUvToNdc((float2(tapFull) + 0.5) / float2(fullSize));
                const float4 prevWorldClip =
                    mul(camera.prevUnjitteredInverseViewProjection, float4(tapUvNdc, prevDepth, 1.0));
                const float3 prevWorld =
                    prevWorldClip.xyz / max(abs(prevWorldClip.w), 1.0e-6);
                // Compare depth along the surface normal (plane distance) AND radial distance,
                // because bilinear neighbours on a grazing wall/floor have large tangential
                // separation `length(prevWorld - worldPos)` even on a static camera, which
                // falsely rejected valid taps under tight depthTol.
                const float planeErr = abs(dot(prevWorld - worldPos, currNormal)) / expectedViewDist;
                const float worldErr = length(prevWorld - worldPos) / expectedViewDist;
                const bool geomMatch = isfinite(planeErr) && isfinite(worldErr)
                    && planeErr < depthTol && worldErr < max(depthTol * 3.0, 0.25);
                if(prevDepth > 0.0001 && geomMatch && nDot > normalTol)
                {
                    float4 h = temporalHistory.Load(int3(tap, 0));
                    if(h.a > 0.0 && isfinite(h.a) && h.a <= 65504.0 && all(isfinite(h.rgb)))
                    {
                        float4 aux = temporalAuxHistory.Load(int3(tap, 0));
                        if(!all(isfinite(aux)))
                        {
                            aux = float4(0.0, 0.0, 0.0, 0.0);
                        }
                        acc += h.rgb * bw;
                        lenAcc += h.a * bw;
                        auxAcc += aux * bw;
                        wsum += bw;
                    }
                }
            }
        }
        if(wsum > 1.0e-4)
        {
            historyColor = acc / wsum;
            historyLen = lenAcc / wsum;
            const float4 prevAux = auxAcc / wsum;
            prevFastLuma = clamp(prevAux.r, 0.0, 1024.0);
            prevTemporalStd = clamp(prevAux.g, 0.0, 1024.0);
            prevHitDist = max(prevAux.b, 0.0);
            historyLen = clamp(historyLen, 0.0, maxSlowFrames);
        }
    }

    // 3x3 raw neighborhood stats (used for optional variance clamping and initial variance estimate).
    float3 neighMean = raw.rgb;
    float3 neighStd = float3(0, 0, 0);
    if(varianceClampSigma > 0.0 || antiLagStrength > 0.0)
    {
        float3 m1 = float3(0, 0, 0);
        float3 m2 = float3(0, 0, 0);
        [unroll]
        for(int ny = -1; ny <= 1; ++ny)
        {
            [unroll]
            for(int nx = -1; nx <= 1; ++nx)
            {
                const int2 sc = clamp(coord + int2(nx, ny), int2(0, 0), int2(size) - int2(1, 1));
                float3 c = temporalRaw.Load(int3(sc, 0)).rgb;
                if(!all(isfinite(c)))
                {
                    c = float3(0, 0, 0);
                }
                c = clamp(max(c, float3(0, 0, 0)), float3(0, 0, 0), float3(1024, 1024, 1024));
                m1 += c;
                m2 += c * c;
            }
        }
        neighMean = m1 * (1.0 / 9.0);
        neighStd = sqrt(max(m2 * (1.0 / 9.0) - neighMean * neighMean, float3(0, 0, 0)));
    }

    const float rawLuma = min(temporalLuminance(max(raw.rgb, float3(0, 0, 0))), 1024.0);
    const float neighLuma = min(temporalLuminance(max(neighMean, float3(0, 0, 0))), 1024.0);

    // --- NRD ReBLUR Fast / Slow Dual-History Anti-Lag ---
    const float fastLen = min(historyLen + 1.0, maxFastFrames);
    const float fastAlpha = 1.0 / fastLen;
    // Feed neighborhood-smoothed luminance into fast history to resist single-sample Monte Carlo noise
    // while preventing a single adjacent specular firefly from poisoning a dark pixel's fast history.
    const float safeNeighLuma = (historyLen > 0.0)
        ? min(neighLuma, max(rawLuma, prevFastLuma) * 2.0 + 0.5)
        : neighLuma;
    const float fastInputLuma = (antiLagStrength > 0.0) ? lerp(rawLuma, safeNeighLuma, 0.5) : rawLuma;
    const float newFastLuma = (historyLen > 0.0) ? lerp(prevFastLuma, fastInputLuma, fastAlpha) : fastInputLuma;

    float effectiveHistoryLen = historyLen;
    if(historyLen > 0.0 && antiLagStrength > 0.0)
    {
        const float slowLuma = temporalLuminance(max(historyColor, float3(0, 0, 0)));
        // Absolute Monte Carlo noise estimate from the 3x3 raw neighbourhood. Using the
        // *absolute* difference against this floor (instead of a purely relative ratio)
        // matters in dim, GI-only regions: there slowLuma is ~0.05, so a 0.01 noise
        // wobble produced a 0.2-0.4 relative ratio, the anti-lag latched on every frame
        // and `historyLen` never grew past ~8 -- which is exactly the permanent GI
        // flicker. The 0.25 luminance floor keeps the ratio small at low radiance.
        const float noiseEstimate = max(max(temporalLuminance(neighStd), prevTemporalStd) * 2.5, 0.01);
        const float absDiff = abs(newFastLuma - slowLuma);
        const float relDiff = absDiff / max(newFastLuma + slowLuma + noiseEstimate, 0.25);
        const float antiLag = smoothstep(0.35, 0.90, relDiff) * antiLagStrength
                            * saturate((historyLen - maxFastFrames) / 4.0);
        effectiveHistoryLen = lerp(historyLen, min(historyLen, maxFastFrames), antiLag);
    }

    // Optional neighbourhood variance clamping (disabled when sigma == 0 for exact white furnace).
    // Combine temporal standard deviation with per-channel spatial std:
    // - In smooth GI fields (neighStd ~ 0.002), temporalStd dominates so history converges smoothly.
    // - Next to a single specular highlight/firefly (neighStd >> neighMean), spatial std widens
    //   the box so `boxMin = neighMean - softSigma` drops to 0 instead of pulling dark neighbors
    //   UP into bright 3x3 blocks, and `boxMax` does not clip legitimate 1-pixel highlights down.
    if(effectiveHistoryLen > 0.0 && varianceClampSigma > 0.0)
    {
        const float relativeFloor =
            max(temporalLuminance(neighMean), 0.02) * 0.35 / sqrt(max(effectiveHistoryLen, 1.0));
        const float3 softSigma =
            max(max(float3(prevTemporalStd, prevTemporalStd, prevTemporalStd), neighStd) * varianceClampSigma,
                float3(relativeFloor, relativeFloor, relativeFloor));
        const float3 boxMin = max(min(neighMean - softSigma, raw.rgb), float3(0, 0, 0));
        const float3 boxMax = max(neighMean + softSigma, raw.rgb);
        historyColor = clamp(historyColor, boxMin, boxMax);
    }

    const float newLen = min(effectiveHistoryLen + 1.0, maxSlowFrames);
    const float alpha = 1.0 / newLen;
    float3 blended = (effectiveHistoryLen > 0.0) ? lerp(historyColor, raw.rgb, alpha) : raw.rgb;
    if(!all(isfinite(blended)))
    {
        blended = raw.rgb;
    }
    const float3 clampedOut = clamp(max(blended, float3(0, 0, 0)), float3(0, 0, 0), float3(1024, 1024, 1024));

    // Running temporal standard deviation (stored directly in FP16 aux.g instead of E[L^2]).
    // Storing rawLuma^2 in RGBA16F overflowed to +INF whenever rawLuma > 255 (sunlit highlights),
    // which poisoned spatial edge-stopping and reset anti-lag on every bright specular pixel.
    const float slowOutLuma = min(temporalLuminance(clampedOut), 1024.0);
    const float devLuma = abs(rawLuma - slowOutLuma);
    const float initStd = min(temporalLuminance(neighStd), 1024.0);
    const float newVar = (effectiveHistoryLen > 0.0)
        ? lerp(prevTemporalStd * prevTemporalStd, devLuma * devLuma, alpha)
        : (initStd * initStd);
    const float newTemporalStd = min(sqrt(max(newVar, 0.0)), 1024.0);

    // Temporally stabilized hit / occluder distance (fast 6-frame window so penumbra/contact updates quickly).
    float newHitDist = rawHitDist;
    if(rawHasHitDist && effectiveHistoryLen > 0.0)
    {
        const float hitAlpha = 1.0 / min(effectiveHistoryLen + 1.0, 6.0);
        // For Direct light (SIGMA), blend occluder distance smoothly only when shadowed or nearby.
        if(signalKind == kSignalDirectDiffuse || signalKind == kSignalDirectSpecular)
        {
            newHitDist = (rawHitDist > 0.0 && prevHitDist > 0.0)
                ? lerp(prevHitDist, rawHitDist, hitAlpha)
                : max(rawHitDist, prevHitDist * (1.0 - hitAlpha));
        }
        else
        {
            newHitDist = lerp(prevHitDist, rawHitDist, hitAlpha);
        }
    }

    temporalOutput[dispatchThreadId.xy] = float4(clampedOut, newLen);
    temporalAuxOutput[dispatchThreadId.xy] = float4(min(newFastLuma, 1024.0), newTemporalStd, newHitDist, slowOutLuma);
}
