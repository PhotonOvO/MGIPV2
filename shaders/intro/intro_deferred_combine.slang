// intro_deferred_combine.slang - the single combine point (T013).
//
// Contract: specs/002-rtxpt-hybrid-pipeline/contracts/intro-frame-schedule.md (C-FS-3 / C-FS-4)
// Mirrors Rtxpt/Shaders/IntroSample/DeferredLightingCombine.hlsl.
//
// This function is the whole reason the frame graph is shaped the way it is: every step replaces the
// *producer* of one buffer, and this is the only place that decides how the components are summed.
// Two defects from the previous pipeline are fixed structurally here:
//
//  1. Double counting. Diffuse irradiance comes from the ray-traced buffer when ray-traced GI or the
//     unified indirect pass is active, from zero when the direct-lighting path already samples the
//     environment, and from the probe/environment fallback only when neither is running.
//  2. Reflection darkening. The specular term is added with the exact reflectance factor that was
//     divided out before reconstruction, so turning reflections on can only add the energy the
//     surface actually reflects.
//
// Header-only and binding-free so all call sites share one definition.
#ifndef INTRO_DEFERRED_COMBINE_SLANG
#define INTRO_DEFERRED_COMBINE_SLANG

#include "intro_common.slang"

// Source of the diffuse indirect term.
enum IntroDiffuseSource
{
    kIntroDiffuseFromRayTraced = 0,     // RTGI / unified indirect buffer
    kIntroDiffuseFromDirectNee = 1,     // direct path already sampled the environment: contribute 0
    kIntroDiffuseFromFallback = 2,      // probe grid / environment irradiance
};

struct IntroCombineInputs
{
    float3 directRadiance;         // u_DirectLighting
    float3 diffuseIrradiance;      // u_RTGIOutput (NO primary albedo applied)
    float3 specularReflectance;    // reflectance factor from the guide buffer
    float3 specularRadiance;       // resolved specular signal (already demodulated)
    float3 emissive;               // surface emission
    float3 diffuseAlbedo;          // primary diffuse albedo
    float3 fallbackIrradiance;     // probe / environment irradiance (only used by the fallback source)
    float materialAO;              // combined material + AO term, clamped to [0, 1]
    uint diffuseSource;            // IntroDiffuseSource
};

// Returns linear HDR. Tone mapping happens once, later, in the final colour pass.
float3 introCombineLinear(const IntroCombineInputs i)
{
    // Diffuse indirect, selected so exactly one source contributes.
    float3 indirectDiffuse = float3(0.0, 0.0, 0.0);
    if (i.diffuseSource == kIntroDiffuseFromRayTraced)
    {
        // Irradiance is already an integral over the hemisphere, so the Lambert response is
        // albedo/pi * E with the 1/pi carried by the producer.
        indirectDiffuse = i.diffuseAlbedo * max(i.diffuseIrradiance, float3(0.0, 0.0, 0.0));
    }
    else if (i.diffuseSource == kIntroDiffuseFromFallback)
    {
        // Multi-scatter AO compensation (Fdez-Agueera / Filament). Applying raw AO to the fallback
        // irradiance removes energy that the surface would recover through further bounces; this
        // re-adds the part that never left the surface, so the AO still darkens crevices without
        // flattening the overall level.
        const float3 albedo = saturate(i.diffuseAlbedo);
        const float ao = saturate(i.materialAO);
        const float3 multiBounceAO = ao > 1e-3
            ? ao / max(float3(1.0, 1.0, 1.0) - albedo + albedo * ao, float3(1e-3, 1e-3, 1e-3))
            : float3(0.0, 0.0, 0.0);
        indirectDiffuse = albedo * max(i.fallbackIrradiance, float3(0.0, 0.0, 0.0))
            * max(ao, multiBounceAO);
    }
    // kIntroDiffuseFromDirectNee contributes nothing: the direct pass already sampled the environment.

    const float3 specular = i.specularReflectance * max(i.specularRadiance, float3(0.0, 0.0, 0.0));

    const float3 result = i.directRadiance + indirectDiffuse + specular + max(i.emissive, float3(0.0, 0.0, 0.0));
    // A non-finite value here would poison the temporal history of every downstream signal.
    return all(isfinite(result)) ? max(result, float3(0.0, 0.0, 0.0)) : float3(0.0, 0.0, 0.0);
}

#endif // INTRO_DEFERRED_COMBINE_SLANG
