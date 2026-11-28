// rtgi_temporal.slang — temporal accumulation for the RTGI diffuse / RT reflection
// targets (T4.1). Reprojects the current pixel into the previous frame, bilinearly
// samples the history with per-tap depth validation (disocclusion rejection), then
// blends raw/history by 1/historyLen and clamps to the 3x3 raw neighborhood to kill
// ghosting. Writes history[write] with alpha = history length.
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

    const float4 raw = temporalRaw.Load(int3(coord, 0));
    const float depth = temporalDepth.Load(int3(coord, 0));
    if(depth <= 0.0001)
    {
        temporalOutput[dispatchThreadId.xy] = float4(raw.rgb, 0.0);
        return;
    }

    const float3 worldPos = temporalReconstructWorld(uv, depth);
    const float4 prevClip = mul(camera.prevViewProjection, float4(worldPos, 1.0));

    float3 historyColor = float3(0, 0, 0);
    float historyLen = 0.0;
    if(prevClip.w > 0.0)
    {
        const float2 prevUv = temporalNdcToFbUv(prevClip.xy / prevClip.w);
        if(all(prevUv >= float2(0, 0)) && all(prevUv <= float2(1, 1)))
        {
            // Bilinear 4-tap history fetch with per-tap depth validation.
            const float2 prevPixel = prevUv * float2(size) - 0.5;
            const int2 base = int2(floor(prevPixel));
            const float2 frac = prevPixel - float2(base);
            const float currentViewZ = temporalLinearize(depth);
            float3 acc = float3(0, 0, 0);
            float wsum = 0.0;
            float lenAcc = 0.0;
            [unroll]
            for(int j = 0; j <= 1; ++j)
            {
                [unroll]
                for(int i = 0; i <= 1; ++i)
                {
                    const int2 tap = clamp(base + int2(i, j), int2(0, 0), int2(size) - int2(1, 1));
                    const float bw = (i == 0 ? (1.0 - frac.x) : frac.x) * (j == 0 ? (1.0 - frac.y) : frac.y);
                    const float2 tapUv = (float2(tap) + 0.5) / float2(size);
                    const float prevDepth = temporalPrevDepth.Load(int3(tap, 0));
                    const float prevViewZ = temporalLinearize(prevDepth);
                    // Reprojected current depth vs the stored prev surface depth.
                    const float relErr = abs(prevViewZ - currentViewZ) / max(currentViewZ, 1.0e-4);
                    if(prevDepth > 0.0001 && relErr < 0.02)
                    {
                        const float4 h = temporalHistory.Load(int3(tap, 0));
                        acc += h.rgb * bw;
                        lenAcc += h.a * bw;
                        wsum += bw;
                    }
                }
            }
            if(wsum > 0.0)
            {
                historyColor = acc / wsum;
                historyLen = lenAcc / wsum;
            }
        }
    }

    historyLen = min(historyLen + 1.0, maxFrames);
    const float alpha = 1.0 / historyLen;
    float3 result = lerp(historyColor, raw.rgb, alpha);

    // 3x3 neighborhood min/max clamp of the raw signal to suppress ghosting.
    float3 mn = raw.rgb;
    float3 mx = raw.rgb;
    [unroll]
    for(int y = -1; y <= 1; ++y)
    {
        [unroll]
        for(int x = -1; x <= 1; ++x)
        {
            const int2 c = clamp(coord + int2(x, y), int2(0, 0), int2(size) - int2(1, 1));
            const float3 s = temporalRaw.Load(int3(c, 0)).rgb;
            mn = min(mn, s);
            mx = max(mx, s);
        }
    }
    result = clamp(result, mn, mx);

    temporalOutput[dispatchThreadId.xy] = float4(result, historyLen);
}