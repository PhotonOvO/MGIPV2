// surface_history_capture.slang — captures full-resolution scene depth and
// octahedral normal (GBuffer1.rg) into persistent previous-frame history targets
// for all spatiotemporal denoisers (Stochastic Direct Light, RTAO, RT Reflection, RTGI).
#include "shader_io.h"

[[vk::binding(0, 0)]]
Texture2D<float> currDepthSrc;
[[vk::binding(1, 0)]]
Texture2D<float4> currGBuffer1Src;
[[vk::binding(2, 0)]]
RWTexture2D<float> prevDepthDst;
[[vk::binding(3, 0)]]
RWTexture2D<float2> prevNormalDst;

[[vk::push_constant]]
ConstantBuffer<GPUDrivenAOPushConstants> historyPush;

[shader("compute")]
[numthreads(8, 8, 1)]
void kernelCaptureSurfaceHistory(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    const uint2 size = uint2(historyPush.params0.xy);
    if(dispatchThreadId.x >= size.x || dispatchThreadId.y >= size.y)
    {
        return;
    }
    const int3 coord = int3(dispatchThreadId.xy, 0);
    prevDepthDst[dispatchThreadId.xy] = currDepthSrc.Load(coord);
    prevNormalDst[dispatchThreadId.xy] = currGBuffer1Src.Load(coord).rg;
}
