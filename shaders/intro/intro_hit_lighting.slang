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

#endif // INTRO_HIT_LIGHTING_SLANG
