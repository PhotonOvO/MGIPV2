// intro_material_simplified.slang - secondary-hit material evaluation (T009).
//
// Contract: specs/002-rtxpt-hybrid-pipeline/contracts/intro-hit-lighting.md
// Entity: data-model.md SecondaryHitMaterial
//
// Mirrors Rtxpt/Shaders/IntroSample/MaterialEvalSimplified.hlsli: primary hits use the full material
// model, secondary hits read base colour + emissive only and classify the surface. Secondary rays are
// incoherent, their shading is low-frequency after reconstruction, and payload size / texture
// bandwidth dominate throughput, so the simplification is a production technique rather than a
// shortcut taken for convenience.
//
// Header-only and binding-free: the caller fetches the instance and material records, this module
// only decides what the surface *is*. That keeps a single definition of the classification rules and
// makes the out-of-range texture fallback impossible to forget at a call site.
#ifndef INTRO_MATERIAL_SIMPLIFIED_SLANG
#define INTRO_MATERIAL_SIMPLIFIED_SLANG

#include "intro_common.slang"

static const uint kIntroMaterialClassStandardGGX = 0u;
static const uint kIntroMaterialClassSmoothSpecular = 1u;
static const uint kIntroMaterialClassEmissive = 2u;

struct IntroHitMaterial
{
    float3 diffuseAlbedo;   // linear base colour (already multiplied by baseColorFactor)
    float3 emissive;        // linear emissive radiance
    float3 f0;              // specular reflectance at normal incidence
    float roughness;        // clamped to [0.045, 1.0]
    float metallic;         // clamped to [0, 1]
    uint materialClass;     // kIntroMaterialClass*
};

// Resolves the base-colour texture index into a usable slot, or reports "none".
// A material whose index is negative, beyond the bound bindless count, or beyond the 512-entry
// capacity MUST fall back to its factor colour rather than sampling slot 0 - sampling slot 0 silently
// paints the surface with an unrelated material, which is a defect class observed in the previous
// pipeline.
bool introResolveBaseColorTexture(int textureIndex, uint bindlessTextureCount, out uint outSlot)
{
    outSlot = 0u;
    if (textureIndex < 0)
    {
        return false;
    }
    const uint slot = uint(textureIndex);
    if (slot >= bindlessTextureCount || slot >= 512u)
    {
        return false;
    }
    outSlot = slot;
    return true;
}

// `sampledAlbedo` is the base-colour texture sample when one exists, otherwise unused.
// `baseColorFactor` and `emissiveFactor` come from the material record.
IntroHitMaterial introUnpackHitMaterial(float3 sampledAlbedo, bool hasAlbedoTexture,
                                        float3 baseColorFactor, float3 emissiveFactor,
                                        float emissiveStrength, float metallic, float perceptualRoughness)
{
    IntroHitMaterial m;
    const float3 base = hasAlbedoTexture ? saturate(sampledAlbedo) * saturate(baseColorFactor)
                                         : saturate(baseColorFactor);
    m.metallic = saturate(metallic);
    m.roughness = clamp(perceptualRoughness, 0.045, 1.0);
    m.diffuseAlbedo = base * (1.0 - m.metallic);
    m.f0 = lerp(float3(0.04, 0.04, 0.04), base, m.metallic);
    m.emissive = max(emissiveFactor, float3(0.0, 0.0, 0.0)) * max(emissiveStrength, 0.0);

    if (max(m.emissive.x, max(m.emissive.y, m.emissive.z)) > 0.0 && m.metallic <= 0.0)
    {
        m.materialClass = kIntroMaterialClassEmissive;
    }
    else if (m.roughness <= 0.06)
    {
        m.materialClass = kIntroMaterialClassSmoothSpecular;
    }
    else
    {
        m.materialClass = kIntroMaterialClassStandardGGX;
    }
    return m;
}

#endif // INTRO_MATERIAL_SIMPLIFIED_SLANG
