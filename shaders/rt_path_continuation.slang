// rt_path_continuation.slang - the ONE path-continuation lobe decision for every real-time tracer.
//
// Feature 002-rtxpt-hybrid-pipeline, FR-009 / SC-005. Contract: contracts/intro-sharc-indirect.md.
//
// Why this module exists: `rtgi_trace.slang`, `rt_reflection_trace.slang` and
// `intro_indirect_pt.slang` all continued a path with `throughput *= albedo * (1 - metallic)` and a
// cosine-weighted direction. That is only valid for a Lambertian vertex. At a metal or low-roughness
// vertex the diffuse albedo is ~0, so the throughput collapsed to zero and the path terminated black:
// mirror-in-mirror and glossy floor reflections had no second bounce at all, and a metal surface lit
// only by indirect light read as a black hole next to the reference tracer (which has selected
// specular/diffuse lobes since `intro_reference_pt.slang` gained full PBR).
//
// One function, so the three kernels cannot drift apart again. Traversal stays in the caller.
#ifndef RT_PATH_CONTINUATION_SLANG
#define RT_PATH_CONTINUATION_SLANG

// rt_hit_shading.slang owns the shared RT helpers (rtgiBranchlessONB, rtgiSampleGGXVNDF,
// rtgiCosineHemisphere, kRTGIPi). It is guarded, so including it here is safe even when a kernel
// already includes it first.
#include "rt_hit_shading.slang"

// The pi convention of the diffuse output signal.
//
// `rtgi_trace` accumulates `throughput * Lo` and multiplies the sum by `PI / raysPerPixel`, because a
// cosine-sampled Lambertian vertex has `f * cos / pdf == albedo` and the final PI cancels the 1/PI
// inside the cosine average:  E = PI * albedo * mean_cos(Lo).
//
// A specular vertex has `f * cos / pdf == F * G2/G1` instead, and there is no 1/PI to cancel, so its
// weight must be divided by PI to stay in the same signal space. Keeping this in one named constant
// is what stops the two lobes from silently disagreeing by a factor of PI.
struct RTContinuationSample
{
    float3 direction;   // next path direction (world space, above the geometric normal)
    float3 weight;      // throughput multiplier for THIS lobe (already divided by its own pdf)
    bool specular;      // cached radiance is diffuse-only, so a specular arrival must not read it
    bool valid;         // false when the sampled direction left the hemisphere
};

float3 rtSchlickFresnel(float3 f0, float cosTheta)
{
    const float m = pow(saturate(1.0f - cosTheta), 5.0f);
    return f0 + (float3(1.0f, 1.0f, 1.0f) - f0) * m;
}

// Smith GGX height-correlated masking-shadowing ratio G2/G1 for the visible-normal estimator.
//
// This is the weight `f * cos / pdf` of a GGX *visible-normal* sample, so an error here is a direct
// energy error. The previous form, `2*nv*nl / (nl*sqrt(nv^2+a2) + nv*sqrt(nl^2+a2))`, is not that
// ratio: against the exact height-correlated Smith ratio it reads 0.26x-0.75x at grazing incidence with
// a rough lobe (nv=0.15, nl=0.05, alpha=1: 0.075 instead of 0.288). Enclosed interiors are viewed at
// exactly that geometry, so the specular lane was silently starving there.
//   Lambda(c) = (sqrt(1 + a^2 (1-c^2)/c^2) - 1) / 2
//   G2/G1(V)  = (1 + Lambda(V)) / (1 + Lambda(V) + Lambda(L))
float rtSmithLambda(float alpha, float cosTheta)
{
    const float c = max(cosTheta, 1e-4f);
    const float a2 = max(alpha * alpha, 1e-6f);
    return 0.5f * (sqrt(1.0f + a2 * (1.0f - c * c) / (c * c)) - 1.0f);
}

float rtSmithGGXG2OverG1(float alpha, float nDotV, float nDotL)
{
    const float lambdaV = rtSmithLambda(alpha, nDotV);
    const float lambdaL = rtSmithLambda(alpha, nDotL);
    return (1.0f + lambdaV) / max(1.0f + lambdaV + lambdaL, 1e-6f);
}

// Chooses a specular (VNDF GGX) or diffuse (cosine) continuation at a path vertex.
//
//   V         unit vector toward the previous vertex (view direction at this vertex)
//   n         shading normal
//   geoNormal geometric normal; the sampled direction must stay above it
//   albedo    base colour (already textured)
//   metallic  metallic factor
//   roughness perceptual roughness
//   u         two uniform randoms in [0,1)
//
// The lobe probability is Fresnel/energy weighted (`p_spec`), and the returned weight carries `1/p`
// so the estimator stays unbiased. `p_spec` is clamped away from 0/1 so neither lobe can produce a
// zero-probability (infinite weight) event.
// `irradianceSignal` selects the PI convention of the caller's accumulator: true for the diffuse
// irradiance signals (rtgi_trace / intro_indirect_pt, which multiply the sum by PI at the end), false
// for the reflection kernel, which accumulates plain radiance.
RTContinuationSample rtSamplePathContinuation(float3 V, float3 n, float3 geoNormal, float3 albedo,
                                              float metallic, float roughness, float2 u,
                                              bool irradianceSignal)
{
    RTContinuationSample s;
    s.direction = n;
    s.weight = float3(0.0f, 0.0f, 0.0f);
    s.specular = false;
    s.valid = false;

    metallic = saturate(metallic);
    const float alpha = max(roughness * roughness, 0.002f);
    const float nDotV = max(dot(n, V), 1e-4f);
    const float3 f0 = lerp(float3(0.04f, 0.04f, 0.04f), max(albedo, float3(0.0f, 0.0f, 0.0f)), metallic);

    const float3 Fv = rtSchlickFresnel(f0, nDotV);
    const float3 diffuseReflect = max(albedo, float3(0.0f, 0.0f, 0.0f)) * (1.0f - metallic)
        * (float3(1.0f, 1.0f, 1.0f) - Fv);
    const float specWeight = max(Fv.r, max(Fv.g, Fv.b));
    const float diffuseWeight = max(diffuseReflect.r, max(diffuseReflect.g, diffuseReflect.b));
    const float totalWeight = specWeight + diffuseWeight;
    if (totalWeight <= 1e-6f)
    {
        return s; // perfectly absorbing vertex: terminate rather than divide by ~0
    }
    const float specProb = (diffuseWeight <= 1e-5f)
        ? 1.0f
        : clamp(specWeight / totalWeight, 0.05f, 0.95f);

    // Remap the lobe-selection dimension to a uniform variate within the selected lobe.
    if (specProb == 1.0f || u.x < specProb)
    {
        float3 b1;
        float3 b2;
        rtgiBranchlessONB(n, b1, b2);
        const float3 Ve = float3(dot(V, b1), dot(V, b2), nDotV);
        const float3 hLocal = rtgiSampleGGXVNDF(Ve, alpha, u.x / specProb, u.y);
        const float3 h = normalize(b1 * hLocal.x + b2 * hLocal.y + n * hLocal.z);
        const float3 L = 2.0f * dot(V, h) * h - V;
        const float nDotL = dot(n, L);
        if (nDotL <= 1e-4f || dot(geoNormal, L) <= 1e-4f)
        {
            return s;
        }
        const float3 Fs = rtSchlickFresnel(f0, saturate(dot(V, h)));
        const float g2OverG1 = rtSmithGGXG2OverG1(alpha, nDotV, nDotL);
        s.direction = L;
        // f * cos / pdf for the visible-normal estimator is F * G2/G1; / PI keeps the diffuse
        // output signal's convention (see the comment above RTContinuationSample).
        s.weight = (Fs * g2OverG1) / (specProb * (irradianceSignal ? kRTGIPi : 1.0f));
        s.specular = true;
        s.valid = true;
        return s;
    }

    const float2 diffuseU = float2((u.x - specProb) / (1.0f - specProb), u.y);
    float3 L = rtgiCosineHemisphere(diffuseU, n);
    if (dot(geoNormal, L) <= 0.0f)
    {
        L = rtgiCosineHemisphere(diffuseU, geoNormal);
    }
    const float3 h = normalize(V + L);
    const float3 Fd = rtSchlickFresnel(f0, saturate(dot(V, h)));
    s.direction = L;
    // Lambertian f * cos / pdf == albedo * (1 - metallic) * (1 - F).
    s.weight = max(albedo, float3(0.0f, 0.0f, 0.0f)) * (1.0f - metallic)
        * (float3(1.0f, 1.0f, 1.0f) - Fd) / max(1.0f - specProb, 1e-4f);
    s.specular = false;
    s.valid = true;
    return s;
}

#endif // RT_PATH_CONTINUATION_SLANG
