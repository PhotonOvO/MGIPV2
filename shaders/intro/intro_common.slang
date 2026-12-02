// intro_common.slang - shared helpers for the IntroSample-style hybrid pipeline.
//
// Feature 002-rtxpt-hybrid-pipeline, task T007. Contract:
// specs/002-rtxpt-hybrid-pipeline/contracts/intro-hit-lighting.md
//
// Header-only module (excluded from standalone compilation, like rt_common.slang and
// rt_transport.slang). Pure functions with explicit inputs - no global bindings - so the same code
// compiles into every intro_* entry point and cannot silently pick up a kernel's parameters.
//
// The four pieces here are the ones the previous pipeline got wrong and paid for:
//   1. Ray offsets: a metric bias constant either self-shadows at distance or leaks through thin
//      walls. RT Gems 1 offsets the floating-point coordinates by a few ULPs instead, which is
//      scale invariant by construction.
//   2. Low-discrepancy sampling: per-pixel/per-frame hash-based Owen scrambling decorrelates the
//      sample sequence across pixels and bounces (Burley 2020), which structured sequences corrupt.
//   3. VNDF GGX sampling: samples the distribution of *visible* normals (Heitz 2018), so grazing
//      angles do not produce the energy loss a naive NDF sampling has.
//   4. Fresnel/split-sum factors shared by demodulation and remodulation, so a denoiser cannot
//      change the material response.
#ifndef INTRO_COMMON_SLANG
#define INTRO_COMMON_SLANG

#include "../shader_io.h"

static const float kIntroPi = 3.14159265359;

// ---------------------------------------------------------------------------------------------
// Low-discrepancy RNG (hash-based Owen scrambling, Burley 2020).
// ---------------------------------------------------------------------------------------------
uint introHash(uint x)
{
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

uint introHashCombine(uint a, uint b)
{
    return introHash(a ^ (b * 0x9E3779B9u));
}

struct IntroRng
{
    uint state;
};

// Free functions taking `inout` rather than struct methods: Slang rejects assigning to a member from
// a method body in this compilation mode, and an explicit inout makes the mutation obvious at call sites.
void introRngInit(inout IntroRng rng, uint2 pixel, uint frameIndex, uint dimension)
{
    rng.state = introHashCombine(introHashCombine(pixel.x, pixel.y * 1973u),
                                 introHashCombine(frameIndex, dimension));
}

float introRngNext(inout IntroRng rng)
{
    rng.state = introHashCombine(rng.state, 0x68bc21ebu);
    // 24 high bits -> float in [0, 1); enough mantissa for sampling, no bias worth caring about.
    return float(rng.state >> 8) * (1.0 / 16777216.0);
}

float2 introRngNext2(inout IntroRng rng)
{
    const float a = introRngNext(rng);
    return float2(a, introRngNext(rng));
}

// ---------------------------------------------------------------------------------------------
// Scale-invariant ray offset (RT Gems 1, Waechter & Binder).
// Offsets the coordinate components by a few ULPs along the geometric normal, so the guard band is
// proportional to the coordinate magnitude instead of being an arbitrary metric constant.
// MUST be applied with the *geometric* normal, never the normal-mapped shading normal.
// ---------------------------------------------------------------------------------------------
float3 introOffsetRay(float3 p, float3 geoNormal)
{
    const float origin = 1.0 / 32.0;
    const float floatScale = 1.0 / 65536.0;
    const float intScale = 256.0;

    const int3 of_i = int3(intScale * geoNormal.x, intScale * geoNormal.y, intScale * geoNormal.z);
    const float3 p_i = float3(
        asfloat(asint(p.x) + ((p.x < 0.0) ? -of_i.x : of_i.x)),
        asfloat(asint(p.y) + ((p.y < 0.0) ? -of_i.y : of_i.y)),
        asfloat(asint(p.z) + ((p.z < 0.0) ? -of_i.z : of_i.z)));

    return float3(
        abs(p.x) < origin ? p.x + floatScale * geoNormal.x : p_i.x,
        abs(p.y) < origin ? p.y + floatScale * geoNormal.y : p_i.y,
        abs(p.z) < origin ? p.z + floatScale * geoNormal.z : p_i.z);
}

// ---------------------------------------------------------------------------------------------
// Frame construction
// ---------------------------------------------------------------------------------------------
void introBranchlessONB(float3 n, out float3 b1, out float3 b2)
{
    const float sign = n.z >= 0.0 ? 1.0 : -1.0;
    const float a = -1.0 / (sign + n.z);
    const float b = n.x * n.y * a;
    b1 = float3(1.0 + sign * n.x * n.x * a, sign * b, -sign * n.x);
    b2 = float3(b, sign + n.y * n.y * a, -n.y);
}

float3 introCosineHemisphere(float2 u, float3 n)
{
    const float r = sqrt(u.x);
    const float phi = 2.0 * kIntroPi * u.y;
    float3 b1, b2;
    introBranchlessONB(n, b1, b2);
    return normalize(b1 * (r * cos(phi)) + b2 * (r * sin(phi)) + n * sqrt(max(1.0 - u.x, 0.0)));
}

// ---------------------------------------------------------------------------------------------
// VNDF GGX (Heitz 2018) and the G2/G1 visibility weight the IntroSample path tracer uses.
// ---------------------------------------------------------------------------------------------
// VNDF GGX (Heitz 2018): expects `viewDir` in local tangent space (macroscopic normal = +Z)
// and returns the sampled microfacet half-vector in the same local space.
float3 introSampleVNDF(float2 u, float3 viewDir, float3 n, float alpha)
{
    const float3 vh = normalize(float3(alpha * viewDir.x, alpha * viewDir.y, viewDir.z));
    // T1 MUST lie in the XY plane orthogonal to vh so that the elevation shear on t2 projects
    // onto the visible hemisphere (Heitz 2018, Listing 1).
    const float lensq = vh.x * vh.x + vh.y * vh.y;
    const float3 T1 = lensq > 0.0f ? float3(-vh.y, vh.x, 0.0f) * rsqrt(lensq) : float3(1.0f, 0.0f, 0.0f);
    const float3 T2 = cross(vh, T1);
    const float r = sqrt(u.x);
    const float phi = 2.0f * kIntroPi * u.y;
    const float t1 = r * cos(phi);
    float t2 = r * sin(phi);
    const float s = 0.5f * (1.0f + vh.z);
    t2 = (1.0f - s) * sqrt(max(0.0f, 1.0f - t1 * t1)) + s * t2;
    const float3 nh = t1 * T1 + t2 * T2 + sqrt(max(0.0f, 1.0f - t1 * t1 - t2 * t2)) * vh;
    return normalize(float3(alpha * nh.x, alpha * nh.y, max(1e-6f, nh.z)));
}

float introSmithGGXG1(float NdotX, float alpha)
{
    const float a2 = alpha * alpha;
    return 2.0 * NdotX / max(NdotX + sqrt(a2 + (1.0 - a2) * NdotX * NdotX), 1e-6);
}

// Height-correlated Smith G2(V, L) and G2 / G1(V) (Heitz 2014/2018).
// G2 / G1(V) is the exact weight that turns a VNDF half-vector sample into the specular throughput.
float introSmithGGXG2(float alpha, float NdotV, float NdotL)
{
    const float nv = max(NdotV, 1e-4);
    const float nl = max(NdotL, 1e-4);
    const float a2 = alpha * alpha;
    const float lambdaV = nl * sqrt(a2 + (1.0 - a2) * nv * nv);
    const float lambdaL = nv * sqrt(a2 + (1.0 - a2) * nl * nl);
    return 2.0 * nv * nl / max(lambdaV + lambdaL, 1e-6);
}

float introSmithGGXG2OverG1v(float alpha, float NdotV, float NdotL)
{
    const float g1v = introSmithGGXG1(max(NdotV, 1e-4), alpha);
    const float g2 = introSmithGGXG2(alpha, NdotV, NdotL);
    return g2 / max(g1v, 1e-6);
}

float3 introSchlickFresnel(float3 f0, float cosTheta)
{
    const float f = pow(saturate(1.0 - cosTheta), 5.0);
    return f0 + (float3(1.0, 1.0, 1.0) - f0) * f;
}

// Split-sum second term (Karis 2013). Used for BOTH the specular demodulation factor in the main
// pass and the remodulation factor in the combine pass, so they cannot drift apart.
float2 introEnvBRDFApproxTerm(float roughness, float NdotV)
{
    const float4 c0 = float4(-1.0, -0.0275, -0.572, 0.022);
    const float4 c1 = float4(1.0, 0.0425, 1.04, -0.04);
    const float4 r = roughness * c0 + c1;
    const float a004 = min(r.x * r.x, exp2(-9.28 * NdotV)) * r.x + r.y;
    return float2(-1.04, 1.04) * a004 + r.zw;
}

float3 introSpecularReflectance(float3 f0, float roughness, float NdotV)
{
    const float2 ab = introEnvBRDFApproxTerm(roughness, NdotV);
    return max(f0 * ab.x + ab.y, float3(1e-3, 1e-3, 1e-3));
}

float3 introDiffuseReflectance(float3 diffuseAlbedo, float3 f0, float NdotV)
{
    const float3 f = introSchlickFresnel(f0, NdotV);
    return max(diffuseAlbedo * (float3(1.0, 1.0, 1.0) - f), float3(1e-3, 1e-3, 1e-3));
}

#endif // INTRO_COMMON_SLANG
