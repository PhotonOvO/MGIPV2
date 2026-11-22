#include <metal_stdlib>
#include <metal_raytracing>
using namespace metal;
using namespace metal::raytracing;
kernel void rt_cs(uint2 tid [[thread_position_in_grid]],
                  acceleration_structure<instancing> sceneAS [[buffer(0)]],
                  constant uint2& dims [[buffer(1)]],
                  texture2d<float, access::write> outTex [[texture(0)]]) {
    if (any(tid >= dims)) return;
    float2 uv = (float2(tid) + 0.5f) / float2(dims) * 2.0f - 1.0f;
    ray r;
    r.origin = float3(0, 0, -5);
    r.direction = normalize(float3(uv.x, uv.y, 1));
    r.min_distance = 0.001f;
    r.max_distance = 100.0f;
    intersector<triangle_data, instancing> ix;
    auto res = ix.intersect(r, sceneAS);
    float4 c = (res.type == intersection_type::triangle) ? float4(1,0,0,1) : float4(0,0,1,1);
    outTex.write(c, tid);
}
