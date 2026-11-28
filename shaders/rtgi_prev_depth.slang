// rtgi_prev_depth.slang — copy the current scene depth into the RTGI prev-depth
// target (T2.6) so the next frame's multi-bounce feedback can depth-validate its
// reprojection. Full-res -> full-res, so a plain Load suffices (no sampler).
// Reuses the AO argument layout (0,1 sampled / 2 storage) and push constants.
#include "shader_io.h"

[[vk::binding(0, 0)]]
Texture2D<float> prevDepthSrc;
[[vk::binding(1, 0)]]
Texture2D<float> prevDepthUnused;
[[vk::binding(2, 0)]]
RWTexture2D<float> prevDepthDst;

[[vk::push_constant]]
ConstantBuffer<GPUDrivenAOPushConstants> prevDepthPush;

[shader("compute")]
[numthreads(8, 8, 1)]
void kernelRTGIPrevDepth(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    const uint2 size = uint2(prevDepthPush.params0.xy);
    if(dispatchThreadId.x >= size.x || dispatchThreadId.y >= size.y)
    {
        return;
    }
    prevDepthDst[dispatchThreadId.xy] = prevDepthSrc.Load(int3(dispatchThreadId.xy, 0));
}