// rtgi_spatial.slang — a-trous 5x5 spatial denoise for the RTGI diffuse / RT
// reflection targets (T4.2). Edge-stopping weights on depth, normal and luminance
// keep edges sharp while removing the low-ray-count noise. Each iteration doubles
// the step (1/2/4); the final iteration writes the full-res resolved target.
// Reuses a 3-sampled + 1-storage argument layout and the AO push constants.
#include "shader_io.h"

[[vk::binding(0, 0)]]
Texture2D<float4> spatialInput;
[[vk::binding(1, 0)]]
Texture2D<float> spatialDepth;
[[vk::binding(2, 0)]]
Texture2D<float4> spatialNormal;
[[vk::binding(3, 0)]]
RWTexture2D<float4> spatialOutput;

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
    // historyLen is carried in alpha; short history -> stronger filtering.
    const float centerHistory = spatialInput.Load(int3(coord, 0)).a;

    const float4 center = spatialInput.Load(int3(coord, 0));
    const float centerDepth = spatialDepth.Load(int3(coord, 0));
    const float3 centerNormal = decodeNormalOct(spatialNormal.Load(int3(coord, 0)).rg);
    const float centerLum = luminance(center.rgb);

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
            const float4 s = spatialInput.Load(int3(sampleCoord, 0));
            const float sDepth = spatialDepth.Load(int3(sampleCoord, 0));
            const float3 sNormal = decodeNormalOct(spatialNormal.Load(int3(sampleCoord, 0)).rg);

            const float depthWeight = exp(-abs(sDepth - centerDepth) * depthScale);
            const float normalWeight = pow(max(dot(sNormal, centerNormal), 0.0), normalPower);
            const float lumWeight = exp(-abs(luminance(s.rgb) - centerLum) * spatialPush.params1.z);
            const float kernelWeight = k[x + 2] * k[y + 2];
            const float w = kernelWeight * depthWeight * normalWeight * lumWeight;
            sum += s.rgb * w;
            weightSum += w;
        }
    }
    const float3 filtered = weightSum > 0.0 ? sum / weightSum : center.rgb;
    // Preserve the history-length alpha for the next stage / debug.
    spatialOutput[dispatchThreadId.xy] = float4(filtered, centerHistory);
}