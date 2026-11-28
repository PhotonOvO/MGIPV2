// rtgi_spatial.slang — unified 5x5 A-Trous spatial denoiser for Hybrid RT signals
// (Diffuse RTGI, Pure RT Reflection, Stochastic Direct Diffuse/Specular, RTAO).
// Edge-stopping weights on depth, normal, luminance, and roughness keep material
// and geometry boundaries sharp across arbitrary resolution scales.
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

[[vk::push_constant]]
ConstantBuffer<GPUDrivenAOPushConstants> spatialPush;

float3 decodeNormalOct(float2 encoded)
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

float luminance(float3 c)
{
    return dot(c, float3(0.2126, 0.7152, 0.0722));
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
    const int step = int(spatialPush.params0.z);
    const float depthScale = spatialPush.params1.x;
    const float normalPower = spatialPush.params1.y;
    const float lumScaleBase = spatialPush.params1.z;
    const float roughnessWeight = spatialPush.params1.w;

    uint fullW = size.x;
    uint fullH = size.y;
    spatialDepth.GetDimensions(fullW, fullH);
    const int2 fullSize = int2(max(fullW, 1u), max(fullH, 1u));
    const float2 invSize = 1.0 / float2(size);
    const int2 centerFull = clamp(int2((float2(coord) + 0.5) * invSize * float2(fullSize)),
                                  int2(0, 0), fullSize - int2(1, 1));

    const float4 center = spatialInput.Load(int3(coord, 0));
    const float centerHistory = center.a;
    const float centerDepth = spatialDepth.Load(int3(centerFull, 0));
    if(centerDepth <= 0.0001 || centerHistory < 0.0)
    {
        spatialOutput[dispatchThreadId.xy] = center;
        return;
    }

    const float3 centerNormal = decodeNormalOct(spatialNormal.Load(int3(centerFull, 0)).rg);
    const float centerRoughness = saturate(spatialGBuffer0.Load(int3(centerFull, 0)).a);
    const float centerLum = luminance(center.rgb);

    // History-adaptive luminance edge-stopping: relax on fresh disoccluded pixels
    // (history <= 2) to hide single-frame noise, tighten once converged.
    const float historyConfidence = saturate(centerHistory / 4.0);
    const float lumScale = lumScaleBase * lerp(0.4, 1.0, historyConfidence);

    // B3-spline a-trous kernel (outer product of [1/16,1/4,3/8,1/4,1/16]).
    const float k[5] = { 0.0625, 0.25, 0.375, 0.25, 0.0625 };
    float3 sum = float3(0, 0, 0);
    float weightSum = 0.0;
    [unroll]
    for(int y = -2; y <= 2; ++y)
    {
        [unroll]
        for(int x = -2; x <= 2; ++x)
        {
            const int2 sampleCoord = clamp(coord + int2(x, y) * step, int2(0, 0), int2(size) - int2(1, 1));
            const int2 sampleFull = clamp(int2((float2(sampleCoord) + 0.5) * invSize * float2(fullSize)),
                                          int2(0, 0), fullSize - int2(1, 1));
            const float4 s = spatialInput.Load(int3(sampleCoord, 0));
            if(s.a < 0.0)
            {
                continue;
            }
            const float sDepth = spatialDepth.Load(int3(sampleFull, 0));
            const float3 sNormal = decodeNormalOct(spatialNormal.Load(int3(sampleFull, 0)).rg);

            const float depthWeight = exp(-abs(sDepth - centerDepth) * depthScale);
            const float normalWeight = pow(max(dot(sNormal, centerNormal), 0.0), normalPower);
            const float lumWeight = exp(-abs(luminance(s.rgb) - centerLum) * lumScale);
            float roughWeight = 1.0;
            if(roughnessWeight > 0.0)
            {
                const float sRoughness = saturate(spatialGBuffer0.Load(int3(sampleFull, 0)).a);
                roughWeight = exp(-abs(sRoughness - centerRoughness) * roughnessWeight);
            }
            const float kernelWeight = k[x + 2] * k[y + 2];
            const float w = kernelWeight * depthWeight * normalWeight * lumWeight * roughWeight;
            sum += s.rgb * w;
            weightSum += w;
        }
    }
    const float3 filtered = weightSum > 0.0 ? sum / weightSum : center.rgb;
    spatialOutput[dispatchThreadId.xy] = float4(filtered, centerHistory);
}
