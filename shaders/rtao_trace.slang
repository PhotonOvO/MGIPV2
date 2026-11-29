// rtao_trace.slang — Hardware Ray-Traced Ambient Occlusion (short-range cosine
// hemisphere visibility rays with while(Proceed()) Alpha-Test support).
// Active only when RTAO is enabled AND RTGI is disabled (RTGI already resolves
// physically exact full-hemisphere occlusion).
//
// Root signature: SRV t0..t527, UAV u0..u3, SMP s0..s4, CBV b0.

#include "rt_common.slang"

[[vk::binding(1, 0)]]  Texture2D<float4> gbuffer1         DEMO_REGISTER(t1);
[[vk::binding(2, 0)]]  Texture2D<float>  sceneDepth       DEMO_REGISTER(t2);
[[vk::binding(3, 0)]]  StructuredBuffer<RTInstance> instanceShading DEMO_REGISTER(t3);
[[vk::binding(5, 0)]]  ByteAddressBuffer vertexArena      DEMO_REGISTER(t5);
[[vk::binding(6, 0)]]  ByteAddressBuffer indexArena       DEMO_REGISTER(t6);
[[vk::binding(10, 0)]] RaytracingAccelerationStructure sceneAS DEMO_REGISTER(t10);
[[vk::binding(12, 0)]] StructuredBuffer<RTMaterialData> rtMaterials DEMO_REGISTER(t12);
[[vk::binding(16, 0)]] Texture2D<float4> rtBindlessTextures[kRTBindlessMaterialTextureCapacity] DEMO_REGISTER(t16);

[[vk::binding(0, 2)]] SamplerState linearSampler          DEMO_REGISTER(s0);
[[vk::binding(0, 1)]] RWTexture2D<float4> rtaoOut         DEMO_REGISTER(u0);

struct RTAOParams
{
    float4x4 inverseViewProjection;
    float4 cameraPosition;
    float4 extentAndInvExtent; // xy = extent, zw = 1/extent
    float4 params0;            // x = frameIndex, y = radius, z = raysPerPixel, w = normalBias
    float4 params1;            // x = alphaTestEnabled, y = bindlessTexCount, zw = reserved
};
[[vk::push_constant]] ConstantBuffer<RTAOParams> rtaoParams;

static const float kRTAOTwoPi = 6.28318530718f;

float2 rtaoFbUvToNdc(float2 uv)
{
    float2 ndc = uv * 2.0f - 1.0f;
#if DEMO_FRAMEBUFFER_Y_FLIP
    ndc.y = -ndc.y;
#endif
    return ndc;
}

float3 rtaoDecodeNormalOct(float2 encoded)
{
    float2 f = encoded * 2.0f - 1.0f;
    float3 n = float3(f.x, f.y, 1.0f - abs(f.x) - abs(f.y));
    if (n.z < 0.0f)
    {
        float2 s = float2(n.x >= 0.0f ? 1.0f : -1.0f, n.y >= 0.0f ? 1.0f : -1.0f);
        n.xy = (1.0f - abs(n.yx)) * s;
    }
    return normalize(n);
}

float3 rtaoReconstructWorld(float2 uv, float depth)
{
    float4 clip = float4(rtaoFbUvToNdc(uv), depth, 1.0f);
    float4 w = mul(rtaoParams.inverseViewProjection, clip);
    return w.xyz / w.w;
}

void rtaoBranchlessONB(float3 n, out float3 b1, out float3 b2)
{
    float sign = n.z >= 0.0f ? 1.0f : -1.0f;
    float a = -1.0f / (sign + n.z);
    float b = n.x * n.y * a;
    b1 = float3(1.0f + sign * n.x * n.x * a, sign * b, -sign * n.x);
    b2 = float3(b, sign + n.y * n.y * a, -n.y);
}

uint rtaoHash(uint v)
{
    v = v * 747796405u + 2891336453u;
    v = ((v >> ((v >> 28u) + 4u)) ^ v) * 277803737u;
    return (v >> 22u) ^ v;
}

float rtaoRand(inout uint state)
{
    state = rtaoHash(state);
    return float(state & 0x00FFFFFFu) * (1.0f / 16777216.0f);
}

float3 rtaoCosineHemisphere(float2 u, float3 n)
{
    float phi = kRTAOTwoPi * u.x;
    float cosTheta = sqrt(saturate(1.0f - u.y));
    float sinTheta = sqrt(saturate(u.y));
    float3 b1, b2;
    rtaoBranchlessONB(n, b1, b2);
    return normalize(b1 * (cos(phi) * sinTheta) + b2 * (sin(phi) * sinTheta) + n * cosTheta);
}

bool rtaoAcceptAlphaTest(uint instanceId, uint primIndex, float2 bary)
{
    const uint texCount = uint(rtaoParams.params1.y);
    if (rtaoParams.params1.x < 0.5f || texCount == 0u)
        return true;

    uint instCount = 0u, instStride = 0u;
    instanceShading.GetDimensions(instCount, instStride);
    if (instanceId >= instCount)
        return true;

    const RTMaterialData mat = rtMaterials[instanceId];
    const uint alphaMode = uint(mat.alphaAndWorkflow.y + 0.5f);
    if (alphaMode == 0u)
        return true;
    if (alphaMode == 2u)
        return false;

    float alpha = mat.baseColorFactor.a;
    const int baseTex = mat.textureIndices0.x;
    if (baseTex >= 0 && uint(baseTex) < texCount && uint(baseTex) < kRTBindlessMaterialTextureCapacity)
    {
        const RTInstance inst = instanceShading[instanceId];
        const float2 uv = rtInterpolateUV(inst, primIndex, bary, vertexArena, indexArena);
        alpha *= rtBindlessTextures[NonUniformResourceIndex(uint(baseTex))]
                     .SampleLevel(linearSampler, uv, 1.0f).a;
    }
    return alpha >= mat.alphaAndWorkflow.x;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void CS_TraceRTAO(uint3 tid : SV_DispatchThreadID)
{
    const uint2 extent = uint2(rtaoParams.extentAndInvExtent.xy);
    if (tid.x >= extent.x || tid.y >= extent.y)
        return;

    const float2 uv = (float2(tid.xy) + 0.5f) * rtaoParams.extentAndInvExtent.zw;
    uint fullW = extent.x, fullH = extent.y;
    sceneDepth.GetDimensions(fullW, fullH);
    const int2 fullCoord = clamp(int2(uv * float2(fullW, fullH)), int2(0, 0), int2(fullW - 1u, fullH - 1u));

    const float depth = sceneDepth.Load(int3(fullCoord, 0));
    if (depth <= 0.0001f)
    {
        rtaoOut[tid.xy] = float4(1, 1, 1, 1);
        return;
    }

    const float3 N = rtaoDecodeNormalOct(gbuffer1.Load(int3(fullCoord, 0)).rg);
    const float3 worldPos = rtaoReconstructWorld(uv, depth);
    const float camDist = length(rtaoParams.cameraPosition.xyz - worldPos);
    const float bias = max(rtaoParams.params0.w, 0.005f) * (1.0f + camDist * 0.002f);
    const float3 origin = worldPos + N * bias;

    const float radius = max(rtaoParams.params0.y, 0.1f);
    const uint rayCount = clamp(uint(rtaoParams.params0.z), 1u, 4u);
    const uint frameIndex = uint(rtaoParams.params0.x);
    uint rng = rtaoHash(tid.x * 374761393u + tid.y * 668265263u + frameIndex * 1442695041u + 31u);

    float unoccluded = 0.0f;
    for (uint i = 0u; i < rayCount; ++i)
    {
        const float2 u = float2(rtaoRand(rng), rtaoRand(rng));
        const float3 dir = rtaoCosineHemisphere(u, N);

        RayDesc ray;
        // Start the ray past the origin offset: with TMin = 0 a cosine-hemisphere ray immediately
        // re-hits the emitting surface (the triangle the origin sits on), so creases and corners
        // read as ~100% occluded and show up as a dark halo. Bias is scaled by 1/max(dir.N, 0.2)
        // so grazing rays - the ones a corner actually produces - get a proportionally larger
        // guard band, which is where the artefact lives.
        const float aoSlopeBias = bias / max(dot(dir, N), 0.2f);
        ray.Origin = origin + dir * aoSlopeBias;
        ray.Direction = dir;
        ray.TMin = aoSlopeBias;
        ray.TMax = radius;
        RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER> q;
        q.TraceRayInline(sceneAS,
            RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER, 0xFF, ray);
        while (q.Proceed())
        {
            if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
            {
                if (rtaoAcceptAlphaTest(q.CandidateInstanceID(),
                                        q.CandidatePrimitiveIndex(),
                                        q.CandidateTriangleBarycentrics()))
                {
                    q.CommitNonOpaqueTriangleHit();
                }
            }
        }
        if (q.CommittedStatus() == COMMITTED_NOTHING)
            unoccluded += 1.0f;
    }

    const float ao = unoccluded / float(rayCount);
    rtaoOut[tid.xy] = float4(ao, ao, ao, 1.0f);
}
