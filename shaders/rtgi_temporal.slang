// rtgi_temporal.slang — unified temporal accumulation for Hybrid RT signals
// (Diffuse RTGI, Pure RT Reflection, Stochastic Direct Diffuse/Specular, RTAO).
//
// Features:
//  - Surface motion-vector reprojection (`temporalVelocity`) with per-tap
//    joint depth + normal disocclusion rejection (`PrevDepth` + `PrevNormal`).
//  - Parallax-Aware Reflection Reprojection (`params0.w > 0.5`): computes the
//    virtual reflected world point using `raw.a` (hit distance) and blends
//    between virtual-point reprojection (smooth) and surface reprojection (rough).
//  - Optional 3x3 neighborhood variance clamping (`params1.x > 0.0`) to suppress
//    fireflies and fast-shadow ghosting while preserving exact white-furnace
//    averages when sigma == 0.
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

[[vk::push_constant]]
ConstantBuffer<GPUDrivenAOPushConstants> temporalPush;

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

// Reverse-Z linearization matching shader.light.slang linearizeViewZ.
float temporalLinearize(float ndcDepth)
{
    const float a = camera.projection[2][2];
    const float b = camera.projection[2][3];
    if(abs(camera.projection[3][3] - 1.0) < 1.0e-5)
    {
        return abs(a) > 1.0e-5 ? abs((b - ndcDepth) / a) : 0.0;
    }
    const float near = abs(a + 1.0) > 1.0e-5 ? abs(b / (a + 1.0)) : 0.1;
    return near / max(ndcDepth, 1.0e-7);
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
    const float maxFrames = max(temporalPush.params0.z, 1.0);
    const bool isParallaxReflection = temporalPush.params0.w > 0.5;
    const float varianceClampSigma = temporalPush.params1.x;

    uint fullW = size.x;
    uint fullH = size.y;
    temporalDepth.GetDimensions(fullW, fullH);
    const int2 fullSize = int2(max(fullW, 1u), max(fullH, 1u));
    const int2 fullCoord = clamp(int2(uv * float2(fullSize)), int2(0, 0), fullSize - int2(1, 1));

    const float4 raw = temporalRaw.Load(int3(coord, 0));
    const float depth = temporalDepth.Load(int3(fullCoord, 0));
    if(depth <= 0.0001)
    {
        temporalOutput[dispatchThreadId.xy] = float4(raw.rgb, isParallaxReflection ? -1.0 : 0.0);
        return;
    }
    // Preserve untraced reflection sentinel (a < 0) for rough pixels so lighting
    // smoothly falls back to prefiltered IBL without darkening rough surfaces.
    if(isParallaxReflection && raw.a < 0.0)
    {
        temporalOutput[dispatchThreadId.xy] = float4(0.0, 0.0, 0.0, -1.0);
        return;
    }

    const float3 currNormal = temporalDecodeNormalOct(temporalNormal.Load(int3(fullCoord, 0)).rg);
    const float roughness = saturate(temporalGBuffer0.Load(int3(fullCoord, 0)).a);
    const float2 velocity = temporalVelocity.Load(int3(fullCoord, 0));
    const float2 surfacePrevUv = uv - velocity;

    const float3 worldPos = temporalReconstructWorld(uv, depth);
    const float4 prevClip = mul(camera.prevUnjitteredViewProjection, float4(worldPos, 1.0));
    const float expectedPrevViewZ = prevClip.w > 1.0e-4 ? prevClip.w : temporalLinearize(depth);

    // For specular reflections, compute parallax-aware virtual-hit reprojection UV
    // using the reflected ray hit distance stored in raw.a (dominant on smooth surfaces).
    float2 prevUv = surfacePrevUv;
    float parallaxFactor = 0.0;
    if(isParallaxReflection && raw.a > 0.01)
    {
        const float3 viewVec = worldPos - camera.cameraPosition;
        const float viewDist = length(viewVec);
        if(viewDist > 1.0e-4)
        {
            const float3 virtualPos = worldPos + (viewVec / viewDist) * min(raw.a, 50.0);
            const float4 prevVirtualClip = mul(camera.prevUnjitteredViewProjection, float4(virtualPos, 1.0));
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
    if(prevClip.w > 0.0 && all(prevUv >= float2(0, 0)) && all(prevUv <= float2(1, 1)))
    {
        // Bilinear 4-tap history fetch with per-tap depth + normal disocclusion rejection.
        const float2 prevPixel = prevUv * float2(size) - 0.5;
        const int2 base = int2(floor(prevPixel));
        const float2 frac = prevPixel - float2(base);
        float3 acc = float3(0, 0, 0);
        float wsum = 0.0;
        float lenAcc = 0.0;
        // Relax depth/normal tolerance slightly for parallax-shifted reflection taps.
        const float depthTol = lerp(0.05, 0.12, parallaxFactor);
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
                const float prevViewZ = temporalLinearize(prevDepth);
                const float relErr = abs(prevViewZ - expectedPrevViewZ) / max(expectedPrevViewZ, 1.0e-4);
                const float3 prevN = temporalDecodeNormalOct(temporalPrevNormal.Load(int3(tapFull, 0)));
                const float nDot = dot(currNormal, prevN);
                if(prevDepth > 0.0001 && relErr < depthTol && nDot > normalTol)
                {
                    const float4 h = temporalHistory.Load(int3(tap, 0));
                    if(h.a > 0.0)
                    {
                        acc += h.rgb * bw;
                        lenAcc += h.a * bw;
                        wsum += bw;
                    }
                }
            }
        }
        if(wsum > 1.0e-4)
        {
            historyColor = acc / wsum;
            historyLen = lenAcc / wsum;
        }
    }

    // Optional 3x3 neighborhood variance clamp (suppresses fireflies & stale shadow trails).
    if(historyLen > 0.0 && varianceClampSigma > 0.0)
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
                const float3 c = temporalRaw.Load(int3(sc, 0)).rgb;
                m1 += c;
                m2 += c * c;
            }
        }
        const float3 mean = m1 * (1.0 / 9.0);
        const float3 stddev = sqrt(max(m2 * (1.0 / 9.0) - mean * mean, float3(0, 0, 0)));
        const float3 boxMin = max(mean - stddev * varianceClampSigma, float3(0, 0, 0));
        const float3 boxMax = mean + stddev * varianceClampSigma;
        historyColor = clamp(historyColor, boxMin, boxMax);
    }

    // Standard exponential / running average: alpha = 1 / min(historyLen + 1, maxFrames).
    const float newLen = min(historyLen + 1.0, maxFrames);
    const float alpha = 1.0 / newLen;
    const float3 blended = historyLen > 0.0 ? lerp(historyColor, raw.rgb, alpha) : raw.rgb;
    temporalOutput[dispatchThreadId.xy] = float4(max(blended, float3(0, 0, 0)), newLen);
}
