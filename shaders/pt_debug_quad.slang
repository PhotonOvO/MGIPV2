// pt_debug_quad.slang - Unified in-viewport DebugView compositor (RTXPT + Timberdoodle).
//
// Renders 1, 2, or 4 selectable diagnostic views into a single viewport-matched rgba8Unorm atlas
// directly displayed inside the main render viewport (no floating popup windows).
//
// Layouts (params4.x):
//   1 = Single full-res (pane 0 across entire atlas)
//   2 = Split 2-Up (pane 0 left half, pane 1 right half)
//   3 = Quad 2x2 / 4 = FiveWayInset (panes 0..3 in 2x2 quadrants)
//   5 = Wipe Compare (pane 0 left of wipePosition, pane 1 right of wipePosition, full-res UV)
//
// Modes (0..24):
//   0  Depth (Linear ViewZ)          11 Scene HDR (Composite)
//   1  World Normal                  12 SHaRC Cache Radiance
//   2  Albedo (BaseColor)            13 SHaRC Voxel Grid & LOD Level
//   3  Roughness / Metallic          14 RTGI Raw (Pre-Denoise)
//   4  RTGI Irradiance (Denoised)    15 RT Reflections Raw (Pre-Denoise)
//   5  RT Reflections (Denoised)     16 RTAO (Ambient Occlusion)
//   6  RT Direct Diffuse             17 Reference PT (Cached)
//   7  Motion Vectors                18 Reference Diff Heatmap (|RT - Ref|)
//   8  Material AO                   19 CSM Cascades & World Grid
//   9  RTGI History Length (0..32)   20 Entity / Draw Occurrence ID
//   10 RT Direct Specular
//
// Local analytic light diagnostics (T008/FR-003). These read the same point/spot light buffers the
// reference tracer and the SHaRC training pass sample, so "the reference is brighter than Step 8 here"
// can be attributed to the light list, to the range window, or to which lights actually reach the pixel.
//   21 Local Lights (Unshadowed Irradiance)  23 Local Light Nearest Distance (Range Bands)
//   22 Local Light Coverage (Lights per Pixel)  24 Indirect Lo Split (post-material, traced pixels)
#include "shader_io.h"
#include "sharc_pair_layout.h"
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
[[vk::binding(13, 0)]] Texture2D<float4>                    rtgiRaw          DEMO_REGISTER(t11);
[[vk::binding(14, 0)]] Texture2D<float4>                    rtReflRaw        DEMO_REGISTER(t12);
[[vk::binding(15, 0)]] Texture2D<float4>                    rtaoResolved     DEMO_REGISTER(t13);
[[vk::binding(16, 0)]] Texture2D<float4>                    referenceAccum   DEMO_REGISTER(t14);
[[vk::binding(17, 0)]] Texture2D<uint>                      occurrenceIds    DEMO_REGISTER(t15);
// Local light lists are read as raw words, NOT as `StructuredBuffer<LightData>`: a `float3` member is
// 16-byte aligned in MSL but packed as 12 bytes in HLSL. Slang's MSL backend emits the Metal layout, so
// a LightData element in a Slang->MSL kernel has a 128-byte stride while the CPU buffer is 64 bytes per
// light. `intensity` would then read `color.x`, `color` would read `spotDirection`, and every light
// would evaluate to zero irradiance - which is exactly what DebugView mode 21 showed before this decode
// (a uniform fill, while the reach-count view still lit up because it only uses position/range).
// Decoding the words explicitly is layout-independent and identical on Metal, SPIR-V and DXIL.
[[vk::binding(18, 0)]] StructuredBuffer<uint4>              debugPointLights DEMO_REGISTER(t16);
[[vk::binding(19, 0)]] StructuredBuffer<uint4>              debugSpotLights  DEMO_REGISTER(t17);

[[vk::binding(20, 0)]] StructuredBuffer<uint> sharcPairWords DEMO_REGISTER(t18);

// Signal units before this display-only compositor: rtgiRaw/Resolved.rgb = irradiance E;
// rtDirectDiff.rgb = demodulated direct E/PI; rtDirectSpec and rtRefl*.rgb = outgoing radiance
// (the traced reflection already includes its primary BRDF weight). Modes 4/6/14 display those
// different quantities as-is through Reinhard+sRGB, not the FinalColor ACES transform. Only mode 24
// converts diffuse E through the primary material before comparing its outgoing-radiance share.
// Raw reflection alpha is hit distance / negative-untraced; reconstructed alpha is history length
// when temporal reconstruction ran. PNG debug exports are not numeric HDR/alpha readbacks.

// Packed mirror of shader_io.h `LightData` (64 B: 4 x uint4). Field order/offsets match the C++
// struct exactly, so this cannot drift with the target's struct-layout convention.
struct PTDebugLight
{
    float3 positionOrDirection;
    float intensity;
    float3 color;
    float range;
    float3 spotDirection;
    float spotInnerAngle;
    uint lightType;
    float spotOuterAngle;
};

PTDebugLight ptDebugLoadLight(StructuredBuffer<uint4> buffer, uint index)
{
    const uint4 w0 = buffer[index * 4u + 0u];
    const uint4 w1 = buffer[index * 4u + 1u];
    const uint4 w2 = buffer[index * 4u + 2u];
    const uint4 w3 = buffer[index * 4u + 3u];
    PTDebugLight light;
    light.positionOrDirection = float3(asfloat(w0.x), asfloat(w0.y), asfloat(w0.z));
    light.intensity = asfloat(w0.w);
    light.color = float3(asfloat(w1.x), asfloat(w1.y), asfloat(w1.z));
    light.range = asfloat(w1.w);
    light.spotDirection = float3(asfloat(w2.x), asfloat(w2.y), asfloat(w2.z));
    light.spotInnerAngle = asfloat(w2.w);
    light.lightType = w3.x;
    light.spotOuterAngle = asfloat(w3.y);
    return light;
}

struct PTDebugQuadPush
{
    float4 params0; // xy = atlasSize, z = nearPlane, w = exposure
    float4 params1; // x = pane0 mode, y = pane1 mode, z = pane2 mode, w = pane3 mode
    // xy = TAA unjitter UV, z = activeSignalMask (b0=RTGI, b1=Refl, b2=Direct, b3=SHaRC,
    // b4=RTAO, b5=RefReady, b6=OccurrenceID), w = SHaRC sceneScale
    float4 params2;
    float4 params3; // xyzw = CSM cascade split depths (view meters)
    float4 params4; // x = layout (1=Single, 2=Split2Up, 3/4=Quad, 5=Wipe), y = wipePos, z = diffGain, w = unused
    // Local analytic light diagnostics (modes 21..23). x = point light count, y = spot light count.
    // Mode 23 normalises distance logarithmically over 0..64 m instead of a scene range, so z/w are
    // reserved rather than used.
    float4 params5;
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

// Perceptual Turbo-like colormap for error heatmaps (0 = dark indigo, 0.5 = green/yellow, 1 = red).
float3 ptDebugTurboHeatmap(float t)
{
    t = saturate(t);
    const float3 c0 = float3(0.08, 0.07, 0.24);
    const float3 c1 = float3(0.11, 0.56, 0.85);
    const float3 c2 = float3(0.28, 0.87, 0.42);
    const float3 c3 = float3(0.98, 0.82, 0.16);
    const float3 c4 = float3(0.88, 0.14, 0.09);
    if (t < 0.25) return lerp(c0, c1, t * 4.0);
    if (t < 0.50) return lerp(c1, c2, (t - 0.25) * 4.0);
    if (t < 0.75) return lerp(c2, c3, (t - 0.50) * 4.0);
    return lerp(c3, c4, (t - 0.75) * 4.0);
}

float3 ptDebugHashColor(uint id)
{
    if (id == 0u) return float3(0.06, 0.06, 0.08);
    uint h = id * 0x9E3779B9u;
    h ^= h >> 16u;
    h *= 0x85EBCA6Bu;
    h ^= h >> 13u;
    const float hue = frac(float(h & 0xFFFFu) / 65536.0);
    const float sat = 0.55 + 0.30 * frac(float((h >> 16u) & 0xFFu) / 256.0);
    const float val = 0.78 + 0.18 * frac(float((h >> 24u) & 0xFFu) / 256.0);
    const float3 k = frac(float3(hue, hue + 2.0 / 3.0, hue + 1.0 / 3.0)) * 6.0 - 3.0;
    const float3 rgb = saturate(abs(k) - 1.0);
    return val * lerp(float3(1.0, 1.0, 1.0), rgb, sat);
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

int2 ptDebugLoadCoordU1(Texture2D<uint> tex, float2 uv)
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

float3 ptDebugReconstructWorld(float2 uv, float depth)
{
    const float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    const float4 wp = mul(debugCamera.inverseViewProjection, float4(ndc, depth, 1.0));
    return wp.xyz / max(abs(wp.w), 1e-6);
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

    const uint layout = uint(debugPush.params4.x + 0.5);
    const float wipePos = saturate(debugPush.params4.y);
    uint2 localCoord = tid.xy;
    float2 uv = float2(0.0, 0.0);
    uint mode = uint(debugPush.params1.x + 0.5);

    if (layout == 1u) // Single Full-Res
    {
        uv = saturate((float2(tid.xy) + 0.5) / float2(atlasSize) + debugPush.params2.xy);
        mode = uint(debugPush.params1.x + 0.5);
    }
    else if (layout == 2u) // Split 2-Up (Left | Right)
    {
        const uint halfW = max(atlasSize.x / 2u, 1u);
        const uint side = tid.x >= halfW ? 1u : 0u;
        localCoord = uint2(tid.x - side * halfW, tid.y);
        uv = saturate((float2(localCoord) + 0.5) / float2(float(halfW), float(atlasSize.y))
                      + debugPush.params2.xy);
        mode = (side == 0u) ? uint(debugPush.params1.x + 0.5) : uint(debugPush.params1.y + 0.5);
    }
    else if (layout == 5u) // Wipe Compare (Full-res UV split vertically at wipePos)
    {
        const float screenU = (float(tid.x) + 0.5) / float(atlasSize.x);
        uv = saturate((float2(tid.xy) + 0.5) / float2(atlasSize) + debugPush.params2.xy);
        mode = (screenU < wipePos) ? uint(debugPush.params1.x + 0.5) : uint(debugPush.params1.y + 0.5);
    }
    else // 3 = Quad2x2, 4 = FiveWayInset (default 2x2 quadrants)
    {
        const uint2 halfSize = max(atlasSize / 2u, uint2(1u, 1u));
        const uint qx = tid.x >= halfSize.x ? 1u : 0u;
        const uint qy = tid.y >= halfSize.y ? 1u : 0u;
        localCoord = tid.xy - uint2(qx * halfSize.x, qy * halfSize.y);
        uv = saturate((float2(localCoord) + 0.5) / float2(halfSize) + debugPush.params2.xy);
        if (qy == 0u && qx == 0u) mode = uint(debugPush.params1.x + 0.5);
        else if (qy == 0u && qx == 1u) mode = uint(debugPush.params1.y + 0.5);
        else if (qy == 1u && qx == 0u) mode = uint(debugPush.params1.z + 0.5);
        else mode = uint(debugPush.params1.w + 0.5);
    }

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
            color = lerp(float3(rough, rough, rough), float3(1.0, 0.92, 0.72), metal);
        }
    }
    else if (mode == 4u) // RTGI Irradiance (Denoised)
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
    else if (mode == 5u) // RT Reflections (Denoised)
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
    else if (mode == 9u) // RTGI History Length (0..32 frames)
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
    else if (mode == 11u) // Scene HDR (Composite)
    {
        const float4 hdr = ptDebugSampleBilinear(sceneHdrColor, uv);
        color = ptDebugToneMap(hdr.rgb, exposure);
    }
    else if (mode == 12u) // SHaRC Cache Radiance
    {
        if ((activeSignals & 8u) != 0u)
        {
            if (!isSky)
            {
                const float sceneScale = max(debugPush.params2.w, 0.05);
                const float3 worldPos = ptDebugReconstructWorld(uv, depth);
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
                    color = float3(0.18, 0.02, 0.14); // cache miss tint
                }
            }
        }
        else
        {
            color = inactiveColor;
        }
    }
    else if (mode == 13u) // SHaRC Voxel Grid & LOD Level
    {
        if ((activeSignals & 8u) != 0u)
        {
            if (!isSky)
            {
                const float sceneScale = max(debugPush.params2.w, 0.05);
                const float3 worldPos = ptDebugReconstructWorld(uv, depth);
                const float4 gb1 = gbuffer1.Load(int3(ptDebugLoadCoord(gbuffer1, uv), 0));
                const float3 n = ptDebugDecodeNormalOct(gb1.rg);
                const uint level = sharcComputeVoxelLevel(worldPos, debugCamera.cameraPosition, sceneScale);
                const float voxSize = max(sharcVoxelSize(level, sceneScale), 1e-4);
                const float3 cellFrac = frac(worldPos / voxSize);
                const float3 edgeDist = min(cellFrac, 1.0 - cellFrac);
                const float border = 1.0 - smoothstep(0.03, 0.07, min(edgeDist.x, min(edgeDist.y, edgeDist.z)));
                float3 lodColor = ptDebugHashColor(level + 3u);
                float3 cachedRad;
                const bool hit = sharcQueryCache(worldPos, n, debugCamera.cameraPosition, sceneScale,
                                                 sharcHashEntries, sharcResolved, cachedRad);
                const float3 baseTint = hit ? (lodColor * 0.55 + ptDebugToneMap(cachedRad, exposure) * 0.45)
                                            : float3(0.75, 0.10, 0.45);
                color = lerp(baseTint, float3(0.95, 0.98, 1.0), border * 0.55);
            }
        }
        else
        {
            color = inactiveColor;
        }
    }
    else if (mode == 14u) // RTGI Raw (Pre-Denoise)
    {
        if ((activeSignals & 1u) != 0u)
        {
            const float4 gi = rtgiRaw.Load(int3(ptDebugLoadCoord(rtgiRaw, uv), 0));
            color = ptDebugToneMap(gi.rgb, exposure);
        }
        else
        {
            color = inactiveColor;
        }
    }
    else if (mode == 15u) // RT Reflections Raw (Pre-Denoise)
    {
        if ((activeSignals & 2u) != 0u)
        {
            const float4 refl = rtReflRaw.Load(int3(ptDebugLoadCoord(rtReflRaw, uv), 0));
            color = refl.a < 0.0 ? float3(0.04, 0.04, 0.05) : ptDebugToneMap(refl.rgb, exposure);
        }
        else
        {
            color = inactiveColor;
        }
    }
    else if (mode == 16u) // RTAO (Ambient Occlusion)
    {
        if ((activeSignals & 16u) != 0u)
        {
            if (!isSky)
            {
                const float ao = saturate(ptDebugSampleBilinear(rtaoResolved, uv).r);
                color = float3(ao, ao, ao);
            }
        }
        else
        {
            color = inactiveColor;
        }
    }
    else if (mode == 17u) // Reference PT (Cached Accumulator)
    {
        if ((activeSignals & 32u) != 0u)
        {
            const float4 refHdr = ptDebugSampleBilinear(referenceAccum, uv);
            color = ptDebugToneMap(refHdr.rgb, exposure);
        }
        else
        {
            color = inactiveColor;
        }
    }
    else if (mode == 18u) // Reference Diff Heatmap (|SceneHDR - Reference|)
    {
        if ((activeSignals & 32u) != 0u)
        {
            const float3 curDisp = ptDebugToneMap(ptDebugSampleBilinear(sceneHdrColor, uv).rgb, exposure);
            const float3 refDisp = ptDebugToneMap(ptDebugSampleBilinear(referenceAccum, uv).rgb, exposure);
            const float err = length(curDisp - refDisp) * (1.0 / 1.7320508);
            const float diffGain = max(debugPush.params4.z, 0.5);
            color = ptDebugTurboHeatmap(err * diffGain);
        }
        else
        {
            color = inactiveColor;
        }
    }
    else if (mode == 19u) // CSM Cascades & 1m World Grid (Timberdoodle shadow inspection)
    {
        if (!isSky)
        {
            const float nearPlane = max(debugPush.params0.z, 0.01);
            const float viewZ = nearPlane / max(depth, 1e-6);
            const float4 splits = debugPush.params3;
            uint cascade = 3u;
            float splitDist = abs(viewZ - splits.z);
            if (viewZ < splits.x)      { cascade = 0u; splitDist = abs(viewZ - splits.x); }
            else if (viewZ < splits.y) { cascade = 1u; splitDist = min(abs(viewZ - splits.x), abs(viewZ - splits.y)); }
            else if (viewZ < splits.z) { cascade = 2u; splitDist = min(abs(viewZ - splits.y), abs(viewZ - splits.z)); }
            float3 tint = float3(0.20, 0.78, 0.38);
            if (cascade == 1u) tint = float3(0.95, 0.80, 0.20);
            else if (cascade == 2u) tint = float3(0.96, 0.45, 0.16);
            else if (cascade == 3u) tint = float3(0.86, 0.22, 0.34);

            const float3 worldPos = ptDebugReconstructWorld(uv, depth);
            const float3 gFrac = frac(worldPos);
            const float3 gEdge = min(gFrac, 1.0 - gFrac);
            const float gridLine = 1.0 - smoothstep(0.015, 0.04, min(gEdge.x, min(gEdge.y, gEdge.z)));
            const float splitLine = 1.0 - smoothstep(0.04, 0.12, splitDist);
            const float3 hdr = ptDebugToneMap(ptDebugSampleBilinear(sceneHdrColor, uv).rgb, exposure);
            const float luma = dot(hdr, float3(0.2126, 0.7152, 0.0722));
            color = tint * (0.35 + 0.65 * luma);
            color = lerp(color, float3(0.10, 0.12, 0.15), gridLine * 0.35);
            color = lerp(color, float3(1.0, 1.0, 1.0), splitLine * 0.85);
        }
    }
    else if (mode >= 21u && mode <= 23u) // Local analytic light diagnostics (T008/FR-003)
    {
        const uint pointCount = uint(max(debugPush.params5.x, 0.0f) + 0.5);
        const uint spotCount = uint(max(debugPush.params5.y, 0.0f) + 0.5);
        if ((pointCount + spotCount) == 0u)
        {
            color = inactiveColor;
        }
        else if (isSky)
        {
            color = float3(0.0, 0.0, 0.0);
        }
        else
        {
            const int2 c = ptDebugLoadCoordF1(sceneDepth, uv);
            const float worldDepth = sceneDepth.Load(int3(c, 0));
            // Reverse-Z: reconstruct in the same space intro_reference_pt.slang traces in.
            const float3 worldPos = ptDebugReconstructWorld(uv, worldDepth);
            const float4 gb0 = gbuffer0.Load(int3(ptDebugLoadCoord(gbuffer0, uv), 0));
            const float4 gb1 = gbuffer1.Load(int3(ptDebugLoadCoord(gbuffer1, uv), 0));
            const float3 n = ptDebugDecodeNormalOct(gb1.rg);
            const float3 albedo = saturate(gb0.rgb) * (1.0 - saturate(gb1.b));

            const uint total = pointCount + spotCount;
            float3 irradiancePoint = float3(0.0, 0.0, 0.0);
            float3 irradianceSpot = float3(0.0, 0.0, 0.0);
            uint reachCount = 0u;
            float nearestDist = 3.4e38;
            float nearestAtt = 0.0;
            [loop]
            for (uint i = 0u; i < total; ++i)
            {
                const PTDebugLight light = (i < pointCount)
                    ? ptDebugLoadLight(debugPointLights, i)
                    : ptDebugLoadLight(debugSpotLights, i - pointCount);
                const float3 toLight = light.positionOrDirection - worldPos;
                const float dist = length(toLight);
                if (dist <= 1e-4 || dist >= light.range)
                {
                    continue;
                }
                const float3 L = toLight / dist;
                const float ndotl = saturate(dot(n, L));
                if (ndotl <= 0.0)
                {
                    continue;
                }
                // Same smooth range window as introLocalLightRangeAttenuation, so this view cannot
                // disagree with what the reference tracer or the cache actually integrate.
                const float dr = dist / max(light.range, 1e-4);
                const float rangeAtt = pow(saturate(1.0 - pow(dr, 4.0)), 2.0);
                float spotAtt = 1.0;
                if (light.lightType == LLightTypeSpot)
                {
                    spotAtt = smoothstep(cos(light.spotOuterAngle), cos(light.spotInnerAngle),
                                         dot(normalize(light.spotDirection), -L));
                }
                const float att = rangeAtt * spotAtt;
                if (att <= 0.0)
                {
                    continue;
                }
                ++reachCount;
                if (dist < nearestDist)
                {
                    nearestDist = dist;
                    nearestAtt = att;
                }
                const float3 contrib = max(light.color, float3(0.0, 0.0, 0.0)) * light.intensity
                    * (1.0 / max(dist * dist, 0.01)) * att * ndotl;
                if (light.lightType == LLightTypeSpot)
                {
                    irradianceSpot += contrib;
                }
                else
                {
                    irradiancePoint += contrib;
                }
            }

            if (mode == 21u) // Unshadowed irradiance: what the local list actually contributes here.
            {
                // Albedo-free so materials cannot mask a light-list problem: this is the irradiance
                // the surface receives, tinted by light family (point = cyan, spot = amber).
                const float3 irr = irradiancePoint * float3(0.45, 0.85, 1.0)
                    + irradianceSpot * float3(1.0, 0.68, 0.30);
                const float peak = max(irr.r, max(irr.g, irr.b));
                if (peak <= 1e-6)
                {
                    color = float3(0.02, 0.02, 0.03);
                }
                else
                {
                    // Local analytic irradiance spans several decades (a 100 cd light 1 m away is 4
                    // decades above one 10 m away), so it is normalised by a fixed 1/50 before the
                    // tone map: mid-grey then means "one light at roughly lamp-to-wall distance",
                    // which is the useful reading for spotting a light that does not reach a surface.
                    color = ptDebugToneMap(irr * 0.02, exposure) * 1.4;
                }
            }
            else if (mode == 22u) // Coverage: how many lights compete at this pixel (RIS variance driver)
            {
                const float t = saturate(float(reachCount) / max(float(total), 1.0));
                color = ptDebugTurboHeatmap(t);
                if (reachCount == 0u)
                {
                    color *= 0.25;
                }
            }
            else // mode 23: nearest in-range light distance, in metres, with attenuation encoded in alpha
            {
                if (reachCount == 0u)
                {
                    color = float3(0.02, 0.02, 0.03);
                }
                else
                {
                    // Log distance bands over 0..64 m: a linear "distance / scene range" mapping either
                    // saturates (test lights, 2 m ranges) or hides everything (courtyard scenes).
                    const float norm = saturate(log2(1.0 + nearestDist) / log2(65.0));
                    color = ptDebugTurboHeatmap(norm);
                    // Attenuation darkens the swatch: a light that is far but still "nearest" shows as
                    // a dark band, which is exactly where the range window is doing the work.
                    color *= (0.25 + 0.75 * nearestAtt);
                }
            }
        }
    }
    else if (mode == 24u) // Indirect outgoing-radiance split, after the primary material
    {
        // T003: E and BRDF-weighted specular Lo cannot be added as an energy denominator. Apply
        // the same diffuse material term as shader.light::evaluateEnvironmentIBL before forming
        // the ratio. A metallic=1 surface must have no diffuse share even when incoming E is nonzero.
        if ((activeSignals & 3u) != 3u)
        {
            color = inactiveColor;
        }
        else if (depth > 0.0001) // Same valid-surface threshold as the RT producers.
        {
            const float4 reflection = rtReflResolved.Load(int3(ptDebugLoadCoord(rtReflResolved, uv), 0));
            if (reflection.a < 0.0)
            {
                // This view describes traced lanes only, not the lighting pass's untraced fallback.
                color = float3(0.04, 0.04, 0.05);
            }
            else
            {
                const float4 base = gbuffer0.Load(int3(ptDebugLoadCoord(gbuffer0, uv), 0));
                const float4 packed = gbuffer1.Load(int3(ptDebugLoadCoord(gbuffer1, uv), 0));
                const float3 baseColor = saturate(base.rgb);
                const float metallic = saturate(packed.b);
                const float roughness = clamp(base.a, 0.045, 1.0);
                const float3 n = ptDebugDecodeNormalOct(packed.rg);
                const float3 worldPos = ptDebugReconstructWorld(uv, depth);
                const float3 v = normalize(debugCamera.cameraPosition - worldPos);
                const float nDotV = max(dot(n, v), 0.001);
                const float3 f0 = lerp(float3(0.04), baseColor, metallic);
                const float3 grazing = max(float3(1.0 - roughness), f0);
                const float3 fresnel = f0 + (grazing - f0) * pow(saturate(1.0 - nDotV), 5.0);
                const float3 kD = (1.0 - fresnel) * (1.0 - metallic);
                const float3 irradiance = max(rtgiResolved.Load(int3(ptDebugLoadCoord(rtgiResolved, uv), 0)).rgb,
                                              float3(0.0));
                const float3 diffuseRadiance = kD * irradiance * baseColor * (1.0 / 3.14159265359)
                                               * saturate(packed.a); // Material AO only, never GTAO again.
                const float3 lumaWeights = float3(0.2126, 0.7152, 0.0722);
                const float dLuma = dot(diffuseRadiance, lumaWeights);
                const float sLuma = dot(max(reflection.rgb, float3(0.0)), lumaWeights);
                const float total = dLuma + sLuma;
                color = total <= 1e-6 ? float3(0.02, 0.02, 0.03)
                                     : ptDebugTurboHeatmap(saturate(sLuma / total));
                // Turbo(0) = indigo/diffuse; Turbo(1) = red/specular. No second specular BRDF weight.
            }
        }
    }
    else if (mode >= SHARC_PAIR_MODE_FIRST && mode <= SHARC_PAIR_MODE_LAST)
    {
        color = inactiveColor;
        if ((activeSignals & 256u) != 0u)
        {
            uint w, h;
            rtgiRaw.GetDimensions(w, h);
            const uint2 grid = min(uint2(w, h), uint2(SHARC_PAIR_WIDTH, SHARC_PAIR_HEIGHT));
            const uint2 cell = min(uint2(uv * float2(grid)), grid - 1u);
            const uint base = SHARC_PAIR_OFFSET + (cell.y * SHARC_PAIR_WIDTH + cell.x) * SHARC_PAIR_WORDS;
            const float bounce = asfloat(sharcPairWords[base + 3u]);
            const bool paired = bounce > 0.0f;
            color = float3(0, 0, 0);
            if (mode == 28u)
                color = paired ? float3(0, 0.8, 0.25) : bounce < 0 ? float3(1, 0.6, 0) : color;
            else if (paired)
            {
                const float3 cache = asfloat(uint3(sharcPairWords[base], sharcPairWords[base+1], sharcPairWords[base+2]));
                const float3 trace = asfloat(uint3(sharcPairWords[base+4], sharcPairWords[base+5], sharcPairWords[base+6]));
                const float3 luma = float3(0.2126, 0.7152, 0.0722);
                const float3 deep = asfloat(uint3(sharcPairWords[base+16], sharcPairWords[base+17], sharcPairWords[base+18]));
                const float c = dot(cache, luma), t = dot(mode == 34u ? deep : trace, luma);
                const float local = asfloat(sharcPairWords[base+7]);
                if (mode == 25u || mode == 26u) color = ptDebugToneMap(mode == 25u ? cache : trace, exposure);
                else if (mode >= 35u)
                {
                    const float deposits = asfloat(sharcPairWords[base+20]);
                    const float alpha = asfloat(sharcPairWords[base+23]);
                    if (mode == 35u) color = float3(1.0 - alpha, alpha, 0.0);
                    else if (mode == 36u) color = ptDebugTurboHeatmap(saturate(log2(1.0 + deposits) / 12.0));
                    else color = ptDebugToneMap(float3(asfloat(sharcPairWords[base+21]),
                                                       asfloat(sharcPairWords[base+22]), c), exposure);
                }
                else if (mode == 32u)
                {
                    const uint vis = uint(asfloat(sharcPairWords[base+19]));
                    // Red: emitter self-hit. Orange: other legacy blocker. Cyan: converse. Green: both visible.
                    color = vis == 5u ? float3(1, 0.1, 0) : vis == 3u ? float3(1, 0.6, 0) : vis == 2u ? float3(0, 1, 1)
                          : vis == 4u ? float3(0, 0.7, 0) : vis == 1u ? float3(0.3) : float3(0);
                }
                else if (mode == 33u) color = ptDebugToneMap(deep, exposure);
                else if (mode == 27u || mode == 34u)
                {
                    const float e = (c - t) / max(c + t, 1e-5);
                    color = lerp(float3(0.4, 0.4, 0.4), e < 0 ? float3(0, 0.4, 1) : float3(1, 0.2, 0),
                                 saturate(abs(e) * debugPush.params4.z));
                }
                else if (mode == 31u)
                    color = saturate(asfloat(uint3(sharcPairWords[base+13], sharcPairWords[base+14],
                                                   sharcPairWords[base+12])) / float3(12, 64, 15));
                else color = ptDebugToneMap((mode == 29u ? local : max(t-local, 0.0)).xxx, exposure);
            }
        }
    }
    else // mode == 20: Entity / Draw Occurrence ID (Timberdoodle geometry inspection)
    {
        if ((activeSignals & 64u) != 0u)
        {
            const int2 c = ptDebugLoadCoordU1(occurrenceIds, uv);
            const uint id = occurrenceIds.Load(int3(c, 0));
            color = ptDebugHashColor(id);
            if (id != 0u)
            {
                uint ow = 1u, oh = 1u;
                occurrenceIds.GetDimensions(ow, oh);
                const int2 maxC = int2(max(ow, 1u) - 1u, max(oh, 1u) - 1u);
                const uint idR = occurrenceIds.Load(int3(min(c + int2(1, 0), maxC), 0));
                const uint idD = occurrenceIds.Load(int3(min(c + int2(0, 1), maxC), 0));
                if (idR != id || idD != id)
                {
                    color *= 0.28; // crisp 1px silhouette edge between entities/draws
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
