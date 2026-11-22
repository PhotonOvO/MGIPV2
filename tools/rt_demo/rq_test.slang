[[vk::binding(0,0)]] RaytracingAccelerationStructure sceneAS;
[[vk::binding(1,0)]] RWTexture2D<float4> outTex;
[shader("compute")]
[numthreads(8,8,1)]
void rq_cs(uint3 tid : SV_DispatchThreadID) {
    uint2 dims; outTex.GetDimensions(dims.x, dims.y);
    if (any(tid.xy >= dims)) return;
    float2 uv = (float2(tid.xy)+0.5)/float2(dims)*2.0-1.0;
    RayDesc ray;
    ray.Origin = float3(0,0,-5);
    ray.Direction = normalize(float3(uv,1));
    ray.TMin = 0.001; ray.TMax = 100.0;
    RayQuery<RAY_FLAG_NONE> q;
    q.TraceRayInline(sceneAS, RAY_FLAG_NONE, 0xFF, ray);
    q.Proceed();
    float4 c = q.CommittedStatus()==COMMITTED_TRIANGLE_HIT ? float4(1,0,0,1) : float4(0,0,1,1);
    outTex[tid.xy] = c;
}
