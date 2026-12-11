// intro_hit_lighting.slang - the ONE secondary-hit direct-lighting evaluator (T010).
//
// Contract: specs/002-rtxpt-hybrid-pipeline/contracts/intro-hit-lighting.md
//
// Rtxpt/Shaders/IntroSample/IntroHitLighting.hlsli is shared by RTGI, RT reflections, the SHaRC
// training pass and the unified indirect tracer, and this module is the same idea: one function, so
// the four callers cannot drift apart. In the previous pipeline the direct term was implemented
// separately in four shaders and had already diverged (one copy occluder-blind, one with a visibility
// ray), which is what produced the hard, parameter-invariant boundary in enclosed geometry.
//
// Traversal is intentionally NOT here: the caller owns the RayQuery, because MSC requires RayQuery
// objects to stay local to the function that traces with them.
#ifndef INTRO_HIT_LIGHTING_SLANG
#define INTRO_HIT_LIGHTING_SLANG

#include "../shader_io.h"
#include "intro_common.slang"
#include "intro_material_simplified.slang"

// Lambertian contribution of a single lighting sample that has ALREADY been visibility-tested by the
// caller.
//   radiance       = light colour * intensity (linear)
//   direction      = unit vector from the surface toward the light
//   pickPdf        = probability with which this light was selected (uniform pick over its group)
// The 1/pi Lambert factor and the 1/pickPdf estimator weight are applied here so every caller
// produces the same estimator, and a missed 1/pi cannot show up in only one technique.
float3 introEvaluateHitLighting(IntroHitMaterial m, float3 n, float3 direction, float3 radiance,
                                float pickPdf)
{
    const float ndotl = saturate(dot(n, direction));
    if (ndotl <= 0.0 || pickPdf <= 0.0)
    {
        return float3(0.0, 0.0, 0.0);
    }
    const float3 brdf = m.diffuseAlbedo * (1.0 / kIntroPi);
    return brdf * radiance * (ndotl / pickPdf);
}

// Total radiance leaving a secondary hit: shaded direct plus the surface's own emission.
// The environment / cache continuation is the CALLER's business, because RTGI, reflections, SHaRC
// training and the unified tracer all terminate differently - but they must all agree on this part.
float3 introShadeHit(float3 directLit, IntroHitMaterial m)
{
    return directLit + m.emissive;
}

// ---------------------------------------------------------------------------------------------
// Local analytic lights (point + spot) for every *reference-grade* consumer (T008/FR-003).
//
// The real-time trace kernels shade local lights with an 8-candidate streaming reservoir because they
// can only afford one shadow ray per pixel. The reference tracer and the SHaRC training pass must be
// the ground truth that reservoir is validated against, so they run the *complete* reservoir over the
// whole list: one pass computes every light's unshadowed contribution, a target-proportional reservoir
// selects one, and exactly one visibility ray is traced for the winner.
//
// That estimator is unbiased for any light count (weight = sumW / selectedW / pdf) but, unlike a
// uniform pick, its variance no longer explodes when a scene has many lights: selecting by target
// value means the close, bright light is usually the one that gets the shadow ray. A uniform pick with
// 128 lights weights each hit by 128x, which produced reference images dominated by salt-and-pepper
// fireflies that hundreds of samples could not average away.
//
// Traversal stays in the caller (MSC requires RayQuery to be function-local), so this module returns
// the pick plus the estimator weight and the caller multiplies by its own visibility result.
struct IntroLocalLightSample
{
    bool valid;
    float3 direction;   // unit vector from the surface toward the light
    float distance;     // metric distance to the light centre
    float3 radiance;    // selected light colour * intensity * inverse-square * range/spot attenuation
    float ndotl;        // NdotL for the selected light, evaluated on the shading normal
    float weight;       // sumW / selectedTarget, the RIS estimator weight
};

// Distance attenuation shared with shader.light.slang / rt_hit_shading.slang so the reference and the
// real-time path cannot drift: inverse-square plus the smooth window that reaches exactly zero at
// `range` (a hard cutoff makes lights pop at their boundary).
float introLocalLightRangeAttenuation(float distance, float range)
{
    const float invDistSq = 1.0f / max(distance * distance, 0.01f);
    const float dr = distance / max(range, 0.0001f);
    const float rangeAtt = pow(saturate(1.0f - pow(dr, 4.0f)), 2.0f);
    return invDistSq * rangeAtt;
}

// Unshadowed Lambertian contribution of one analytic light. Returns the direction toward the light and
// its metric distance so the caller can aim the visibility ray without re-evaluating the light.
float3 introEvaluateLocalLight(LightData light, float3 hitPos, float3 shadingNormal, float3 geoNormal,
                               float3 diffuseAlbedo, out float3 outDir, out float outDist)
{
    outDir = float3(0.0f, 1.0f, 0.0f);
    outDist = 0.0f;

    const float3 toLight = light.positionOrDirection - hitPos;
    const float distance = length(toLight);
    if (!(distance > 0.0001f) || distance >= light.range)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }
    const float3 L = toLight / distance;
    // Shading normal for NdotL, geometric normal for the hemisphere test: a tilted normal-mapped
    // bevel must not receive light from behind its own surface.
    if (dot(geoNormal, L) <= 0.0f)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }
    const float ndotl = saturate(dot(shadingNormal, L));
    if (ndotl <= 0.0f)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    float spotAtt = 1.0f;
    if (light.lightType == LLightTypeSpot)
    {
        const float3 sd = normalize(light.spotDirection);
        const float spotCos = dot(sd, -L);
        spotAtt = smoothstep(cos(light.spotOuterAngle), cos(light.spotInnerAngle), spotCos);
        if (spotAtt <= 0.0f)
        {
            return float3(0.0f, 0.0f, 0.0f);
        }
    }

    const float3 radiance = max(light.color, float3(0.0f, 0.0f, 0.0f)) * light.intensity
        * introLocalLightRangeAttenuation(distance, light.range) * spotAtt;
    outDir = L;
    outDist = distance;
    return diffuseAlbedo * (1.0f / kIntroPi) * radiance * ndotl;
}

// Full-list RIS: one weighted pass over (point ++ spot), target-proportional reservoir, no rays.
IntroLocalLightSample introPickLocalLight(
    StructuredBuffer<LightData> pointLights,
    StructuredBuffer<LightData> spotLights,
    uint pointCount,
    uint spotCount,
    inout IntroRng rng,
    float3 hitPos,
    float3 shadingNormal,
    float3 geoNormal,
    float3 diffuseAlbedo)
{
    IntroLocalLightSample s;
    s.valid = false;
    s.direction = float3(0.0f, 1.0f, 0.0f);
    s.distance = 0.0f;
    s.radiance = float3(0.0f, 0.0f, 0.0f);
    s.ndotl = 0.0f;
    s.weight = 0.0f;

    const uint totalCount = pointCount + spotCount;
    if (totalCount == 0u)
    {
        return s;
    }

    float wSum = 0.0f;
    float selectedTarget = 0.0f;
    float3 selectedDir = float3(0.0f, 1.0f, 0.0f);
    float selectedDist = 0.0f;
    float selectedNdotL = 0.0f;
    float3 selectedRadiance = float3(0.0f, 0.0f, 0.0f);

    for (uint i = 0u; i < totalCount; ++i)
    {
        const LightData light = (i < pointCount) ? pointLights[i] : spotLights[i - pointCount];
        float3 L;
        float dist;
        const float3 contrib =
            introEvaluateLocalLight(light, hitPos, shadingNormal, geoNormal, diffuseAlbedo, L, dist);
        const float target = dot(contrib, float3(0.2126f, 0.7152f, 0.0722f));
        if (target <= 0.0f)
        {
            continue;
        }
        wSum += target;
        if (introRngNext(rng) * wSum < target)
        {
            selectedTarget = target;
            selectedDir = L;
            selectedDist = dist;
            selectedNdotL = saturate(dot(shadingNormal, L));
            selectedRadiance = max(light.color, float3(0.0f, 0.0f, 0.0f)) * light.intensity
                * introLocalLightRangeAttenuation(dist, light.range);
            if (light.lightType == LLightTypeSpot)
            {
                const float3 sd = normalize(light.spotDirection);
                selectedRadiance *= smoothstep(cos(light.spotOuterAngle),
                                               cos(light.spotInnerAngle), dot(sd, -L));
            }
        }
    }

    if (selectedTarget <= 0.0f || wSum <= 0.0f)
    {
        return s;
    }

    s.valid = true;
    s.direction = selectedDir;
    s.distance = selectedDist;
    s.ndotl = selectedNdotL;
    s.radiance = selectedRadiance;
    s.weight = wSum / selectedTarget;
    return s;
}

// Applies the 1/pi Lambertian BRDF and the RIS estimator weight. Does not add an environment term: a
// point/spot light has no geometry, so nothing downstream can double count it.
float3 introLocalLightContribution(IntroLocalLightSample s, float3 diffuseAlbedo, float visibility)
{
    if (!s.valid || visibility <= 0.0f || s.weight <= 0.0f)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }
    const float3 brdf = diffuseAlbedo * (1.0f / kIntroPi);
    return brdf * s.radiance * (s.ndotl * s.weight) * visibility;
}

// Height-biased origin for a ray toward a point/spot light. The bias form matches the real-time
// kernels so a reference shadow and a real-time shadow agree on where the surface ends.
float3 introLocalLightShadowOrigin(float3 hitPos, float3 geoNormal, float3 direction, float bias)
{
    return introOffsetRay(hitPos, geoNormal) + direction * max(bias, 1e-4f);
}

#endif // INTRO_HIT_LIGHTING_SLANG
