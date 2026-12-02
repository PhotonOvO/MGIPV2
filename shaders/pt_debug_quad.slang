// pt_debug_quad.slang - 2x2 diagnostic quad atlas for the PT Debug View window.
//
// Each quadrant renders one selectable G-Buffer or RT signal into a 1280x720 rgba8Unorm atlas
// sampled by ImGui, while the center inset displays the live Path Trace / Final Color output.
#include "shader_io.h"
#include "intro/intro_sharc_common.slang"

[[vk::binding(0, 0)]]  RWTexture2D<float4>                  outAtlas         DEMO_REGISTER(u0);
[[vk::binding(1, 0)]]  Texture2D<float>                     sceneDepth       DEMO_REGISTER(t0);
[[vk::binding(2, 0)]]  Texture2D<float4>                    gbuffer0         DEMO_REGISTER(t1);
[[vk::binding(3, 0)]]  Texture2D<float4>                    gbuffer1         DEMO_REGISTER(t2);
[[vk::binding(4, 0)]]  Texture2D<float4>                    rtgiResolved     DEMO_REGISTER(t3);
[[vk::binding(5, 0)]]  Texture2D<float4>                    rtReflResolved   DEMO_REGISTER(t4);
[[vk::binding(6, 0)]]  Texture2D<float4>                    rtDirectDiff     DEMO_REGISTER(t5);
[[vk::binding(7, 0)]]  Texture2D<float2>                    velocityTex      DEMO_REGISTER(t6);
[[vk::binding(8, 0)]]  Texture2D<float4>                    rtDirectSpec     DEMO_REGISTER(t7);
[[vk::binding(9, 0)]]  Texture2D<float4>                    sceneHdrColor    DEMO_REGISTER(t8);
[[vk::binding(10, 0)]] StructuredBuffer<uint>               sharcHashEntries DEMO_REGISTER(t9);
[[vk::binding(11, 0)]] StructuredBuffer<SharcResolvedEntry> sharcResolved    DEMO_REGISTER(t10);
[[vk::binding(12, 0)]] ConstantBuffer<CameraUniforms>       debugCamera      DEMO_REGISTER(b0);

struct PTDebugQuadPush
{
    float4 params0; // xy = atlasSize, z = nearPlane, w = exposure
    float4 params1; // x = TL mode, y = TR mode, z = BL mode, w = BR mode
    float4 params2; // xy = framebuffer UV shift of current TAA jitter, z = activeSignalMask (b0=RTGI, b1=Refl, b2=Direct, b3=SHaRC), w = SHaRC sceneScale
};

[[vk::push_constant]] ConstantBuffer<PTDebugQuadPush> debugPush;

float3 ptDebugDecodeNormalOct(float2 encoded)
{
    float2 f = encoded * 2.0 - 1.0;
    float3 n = float3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
    if (n.z < 0.0)
    {
        float2 s = float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
        n.xy = (1.0 - abs(n.yx)) * s;
    }
    return normalize(n);
}

float3 ptDebugLinearToSrgb(float3 c)
{
    c = saturate(c);
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(max(c, float3(1e-6, 1e-6, 1e-6)), float3(1.0 / 2.4, 1.0 / 2.4, 1.0 / 2.4)) - 0.055;
    return float3(c.x <= 0.0031308 ? lo.x : hi.x,
                  c.y <= 0.0031308 ? lo.y : hi.y,
                  c.z <= 0.0031308 ? lo.z : hi.z);
}

float3 ptDebugToneMap(float3 hdr, float exposure)
{
    float3 v = max(hdr * max(exposure, 0.01), float3(0.0, 0.0, 0.0));
    return ptDebugLinearToSrgb(v / (1.0 + v));
}

int2 ptDebugLoadCoord(Texture2D<float4> tex, float2 uv)
{
    uint w = 1u, h = 1u;
    tex.GetDimensions(w, h);
    return clamp(int2(uv * float2(w, h)), int2(0, 0), int2(max(w, 1u) - 1u, max(h, 1u) - 1u));
}

int2 ptDebugLoadCoordF1(Texture2D<float> tex, float2 uv)
{
    uint w = 1u, h = 1u;
    tex.GetDimensions(w, h);
    return clamp(int2(uv * float2(w, h)), int2(0, 0), int2(max(w, 1u) - 1u, max(h, 1u) - 1u));
}

int2 ptDebugLoadCoordF2(Texture2D<float2> tex, float2 uv)
{
    uint w = 1u, h = 1u;
    tex.GetDimensions(w, h);
    return clamp(int2(uv * float2(w, h)), int2(0, 0), int2(max(w, 1u) - 1u, max(h, 1u) - 1u));
}

float4 ptDebugSampleBilinear(Texture2D<float4> tex, float2 uv)
{
    uint w = 1u, h = 1u;
    tex.GetDimensions(w, h);
    const float2 f = uv * float2(w, h) - 0.5;
    const int2 maxC = int2(max(w, 1u) - 1u, max(h, 1u) - 1u);
    const int2 c0 = clamp(int2(floor(f)), int2(0, 0), maxC);
    const int2 c1 = clamp(c0 + int2(1, 1), int2(0, 0), maxC);
    const float2 wFrac = saturate(f - floor(f));
    const float4 s00 = tex.Load(int3(c0.x, c0.y, 0));
    const float4 s10 = tex.Load(int3(c1.x, c0.y, 0));
    const float4 s01 = tex.Load(int3(c0.x, c1.y, 0));
    const float4 s11 = tex.Load(int3(c1.x, c1.y, 0));
    return lerp(lerp(s00, s10, wFrac.x), lerp(s01, s11, wFrac.x), wFrac.y);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void CS_PTDebugQuad(uint3 tid : SV_DispatchThreadID)
{
    const uint2 atlasSize = uint2(max(debugPush.params0.xy, float2(2.0, 2.0)) + 0.5);
    if (tid.x >= atlasSize.x || tid.y >= atlasSize.y)
    {
        return;
    }

    const uint2 halfSize = atlasSize / 2u;
    const uint qx = tid.x >= halfSize.x ? 1u : 0u;
    const uint qy = tid.y >= halfSize.y ? 1u : 0u;
    const uint2 localCoord = tid.xy - uint2(qx * halfSize.x, qy * halfSize.y);
    const float2 uv = saturate((float2(localCoord) + 0.5) / float2(max(halfSize, uint2(1u, 1u)))
                               + debugPush.params2.xy);

    uint mode = 0u;
    if (qy == 0u && qx == 0u) mode = uint(debugPush.params1.x + 0.5);
    else if (qy == 0u && qx == 1u) mode = uint(debugPush.params1.y + 0.5);
    else if (qy == 1u && qx == 0u) mode = uint(debugPush.params1.z + 0.5);
    else mode = uint(debugPush.params1.w + 0.5);

    const float depth = sceneDepth.Load(int3(ptDebugLoadCoordF1(sceneDepth, uv), 0));
    const bool isSky = depth <= 1e-5;
    const float exposure = max(debugPush.params0.w, 0.05);
    const uint activeSignals = uint(max(debugPush.params2.z, 0.0) + 0.5);
    const uint stripe = ((localCoord.x + localCoord.y) >> 4u) & 1u;
    const float3 inactiveColor = stripe == 0u ? float3(0.05, 0.055, 0.07) : float3(0.075, 0.08, 0.10);

    float3 color = float3(0.0, 0.0, 0.0);
    if (mode == 0u) // Linear Depth (near bright, far dark)
    {
        if (!isSky)
        {
            const float nearPlane = max(debugPush.params0.z, 0.01);
            const float viewZ = nearPlane / max(depth, 1e-6);
            const float d = 1.0 / (1.0 + viewZ * 0.10);
            color = float3(d, d, d);
        }
    }
    else if (mode == 1u) // World Normal
    {
        if (!isSky)
        {
            const float4 gb1 = gbuffer1.Load(int3(ptDebugLoadCoord(gbuffer1, uv), 0));
            const float3 n = ptDebugDecodeNormalOct(gb1.rg);
            color = saturate(n * 0.5 + 0.5);
        }
    }
    else if (mode == 2u) // Albedo (BaseColor)
    {
        if (!isSky)
        {
            const float4 gb0 = ptDebugSampleBilinear(gbuffer0, uv);
            color = ptDebugLinearToSrgb(gb0.rgb);
        }
    }
    else if (mode == 3u) // Roughness / Metallic
    {
        if (!isSky)
        {
            const float4 gb0 = ptDebugSampleBilinear(gbuffer0, uv);
            const float4 gb1 = ptDebugSampleBilinear(gbuffer1, uv);
            const float rough = saturate(gb0.a);
            const float metal = saturate(gb1.b);
            // Smoothness/roughness grayscale with warm gold highlight on metallic surfaces.
            color = lerp(float3(rough, rough, rough), float3(1.0, 0.92, 0.72), metal);
        }
    }
    else if (mode == 4u) // RTGI Irradiance
    {
        if ((activeSignals & 1u) != 0u)
        {
            const float4 gi = ptDebugSampleBilinear(rtgiResolved, uv);
            color = ptDebugToneMap(gi.rgb, exposure);
        }
        else
        {
            color = inactiveColor;
        }
    }
    else if (mode == 5u) // RT Reflections
    {
        if ((activeSignals & 2u) != 0u)
        {
            const float4 refl = rtReflResolved.Load(int3(ptDebugLoadCoord(rtReflResolved, uv), 0));
            color = refl.a < 0.0 ? float3(0.04, 0.04, 0.05) : ptDebugToneMap(refl.rgb, exposure);
        }
        else
        {
            color = inactiveColor;
        }
    }
    else if (mode == 6u) // RT Direct Diffuse
    {
        if ((activeSignals & 4u) != 0u)
        {
            const float4 dir = ptDebugSampleBilinear(rtDirectDiff, uv);
            color = ptDebugToneMap(dir.rgb, exposure);
        }
        else
        {
            color = inactiveColor;
        }
    }
    else if (mode == 7u) // Motion Vectors
    {
        const float2 vel = velocityTex.Load(int3(ptDebugLoadCoordF2(velocityTex, uv), 0));
        color = float3(saturate(abs(vel.x) * 40.0), saturate(abs(vel.y) * 40.0), 0.12);
    }
    else if (mode == 8u) // Material AO
    {
        if (!isSky)
        {
            const float4 gb1 = ptDebugSampleBilinear(gbuffer1, uv);
            const float ao = saturate(gb1.a);
            color = float3(ao, ao, ao);
        }
    }
    else if (mode == 9u) // RTGI history length (stored in resolved alpha, 0..32 frames)
    {
        if ((activeSignals & 1u) != 0u)
        {
            const float4 gi = ptDebugSampleBilinear(rtgiResolved, uv);
            const float len = saturate(gi.a / 32.0);
            color = lerp(float3(0.05, 0.10, 0.35), float3(1.0, 0.95, 0.55), len);
        }
        else
        {
            color = inactiveColor;
        }
    }
    else if (mode == 10u) // RT Direct Specular
    {
        if ((activeSignals & 4u) != 0u)
        {
            const float4 spec = ptDebugSampleBilinear(rtDirectSpec, uv);
            color = ptDebugToneMap(spec.rgb, exposure);
        }
        else
        {
            color = inactiveColor;
        }
    }
    else if (mode == 11u) // Scene HDR (linear, post-lighting / post-reference-composite)
    {
        const float4 hdr = ptDebugSampleBilinear(sceneHdrColor, uv);
        color = ptDebugToneMap(hdr.rgb, exposure);
    }
    else // mode == 12: SHaRC Cache world-space hash visualization
    {
        if ((activeSignals & 8u) != 0u)
        {
            if (!isSky)
            {
                // sceneScale must match the value the SHaRC update pass trained with, otherwise
                // the viz hashes a different voxel grid and reports false misses.
                const float sceneScale = max(debugPush.params2.w, 0.05);
                const float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
                const float4 wp = mul(debugCamera.inverseViewProjection, float4(ndc, depth, 1.0));
                const float3 worldPos = wp.xyz / wp.w;
                const float4 gb1 = gbuffer1.Load(int3(ptDebugLoadCoord(gbuffer1, uv), 0));
                const float3 n = ptDebugDecodeNormalOct(gb1.rg);
                float3 cachedRad;
                if (sharcQueryCache(worldPos, n, debugCamera.cameraPosition, sceneScale,
                                    sharcHashEntries, sharcResolved, cachedRad))
                {
                    color = ptDebugToneMap(cachedRad, exposure);
                }
                else
                {
                    color = float3(0.08, 0.02, 0.06); // cache miss tint
                }
            }
        }
        else
        {
            color = inactiveColor;
        }
    }

    outAtlas[tid.xy] = float4(saturate(color), 1.0);
}
