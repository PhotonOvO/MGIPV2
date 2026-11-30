// intro_reference.slang - reference-mode accumulation and path policy (T016).
//
// Contract: specs/002-rtxpt-hybrid-pipeline/contracts/intro-frame-schedule.md (C-FS-2)
// Mirrors the accumulation half of Rtxpt/Shaders/IntroSample/IntroPathTracer.hlsl.
//
// Header-only and binding-free: the entry point owns traversal and the grouped light list, this module
// owns the two decisions that must not vary between reference and real-time modes - how a sample is
// accumulated, and when a path is allowed to be clamped or terminated.
#ifndef INTRO_REFERENCE_SLANG
#define INTRO_REFERENCE_SLANG

#include "intro_common.slang"

struct IntroReferenceParams
{
    uint accumulatedSamples;    // samples already in the accumulator
    uint maxBounces;
    uint maxDiffuseBounces;
    float fireflyClampThreshold; // 0 = disabled (furnace / unbiased checks)
    uint restartedThisFrame;
};

// Running mean. `restartedThisFrame` overwrites instead of blending, so a camera move can never leave
// a ghost of the previous view behind.
float3 introAccumulateSample(float3 previousMean, float3 sample, IntroReferenceParams p)
{
    const float3 s = all(isfinite(sample)) ? max(sample, float3(0.0, 0.0, 0.0))
                                          : float3(0.0, 0.0, 0.0);
    if (p.restartedThisFrame != 0u || p.accumulatedSamples == 0u)
    {
        return s;
    }
    const float w = 1.0f / (float(p.accumulatedSamples) + 1.0f);
    return lerp(previousMean, s, w);
}

// Firefly clamp. Only ever applied in real-time and training passes: clamping a reference sample
// trades bias for variance, which is fine for an image and fatal for an analytic identity check.
float3 introClampFirefly(float3 radiance, float threshold)
{
    if (threshold <= 0.0f)
    {
        return radiance;
    }
    const float peak = max(radiance.x, max(radiance.y, radiance.z));
    if (!isfinite(peak) || peak <= threshold)
    {
        return radiance;
    }
    return radiance * (threshold / peak);
}

// Path budget: a path finishes when it has consumed its surface bounces, or its diffuse budget.
// Written once so the reference tracer and the real-time steps cannot disagree on what a bounce is.
bool introPathFinished(uint vertexIndex, uint diffuseBounces, IntroReferenceParams p)
{
    return vertexIndex >= p.maxBounces || diffuseBounces > p.maxDiffuseBounces;
}

#endif // INTRO_REFERENCE_SLANG
