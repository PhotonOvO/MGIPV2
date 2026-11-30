// rt_transport.slang - the single light-transport law shared by every hybrid RT kernel.
//
// Feature 001-hybrid-rt-gi, task T020. Contract: specs/001-hybrid-rt-gi/contracts/rt-slang-abi.md
// C-A-8 ("the transport law lives in exactly one module"). Adoption by the kernels is task
// T027/T028/T029/T053; this file only defines the law so that adoption cannot re-introduce a
// divergent copy.
//
// Why this module exists at all: the terminal term of a path used to be a direction-only lookup into
// the environment image, duplicated per kernel and already divergent (one copy with a visibility
// ray, one without). That image has a horizon, so every normal pointing below it terminated at
// exactly zero and the locus where the normal crossed the horizon was a hard, noise-free curve that
// no transport control could move. Measured consequence on the reference view: 10.30% of the frame
// near-black with the environment removed, against 0.86% for an offline path tracer.
//
// Everything here is a pure function taking explicit inputs. No global bindings are referenced, so
// the module compiles standalone and cannot silently pick up a kernel's parameters.
#ifndef RT_TRANSPORT_SLANG
#define RT_TRANSPORT_SLANG

#include "shader_io.h"

static const float kRTTransportPi = 3.14159265359;

// Slope-scaled guard band for a visibility ray.
//
// A purely normal offset self-occludes at grazing angles, which is exactly where creases, arch
// intrados and alcove corners live: the offset projected perpendicular to the ray shrinks as
// cos(angle to the surface), so the ray starts inside the neighbouring wall and the surface reads as
// fully shadowed. Scaling by 1/max(N.L, 0.15) keeps the guard band perpendicular to the *ray*, and
// advancing TMin by the same amount removes the self-intersection that survives the origin shift.
//
//   origin = hitPos + N * bias + L * slopeBias
//   tMin   = slopeBias
float3 rtTransportVisibilityOrigin(float3 hitPos, float3 n, float3 l, float normalBias,
                                   out float outTMin)
{
    const float cosTheta = max(dot(n, l), 0.15);
    const float slopeBias = max(normalBias, 0.0) / cosTheta;
    outTMin = slopeBias;
    return hitPos + n * max(normalBias, 0.0) + l * slopeBias;
}

// Cosine-weighted hemisphere sample around n (unbiased estimator of albedo * E[L] for diffuse
// transport, i.e. albedo/PI * integral(L * cos)).
float3 rtTransportCosineHemisphere(float2 u, float3 n)
{
    const float r = sqrt(u.x);
    const float phi = 2.0 * kRTTransportPi * u.y;
    const float3 t = normalize(abs(n.y) < 0.999 ? cross(float3(0, 1, 0), n) : cross(float3(1, 0, 0), n));
    const float3 b = cross(n, t);
    return normalize(t * (r * cos(phi)) + b * (r * sin(phi)) + n * sqrt(max(1.0 - u.x, 0.0)));
}

// The terminal term of a light path.
//
// It is deliberately NOT `albedo * environment(normal)`. It takes the two fields that can carry
// energy into an enclosed volume and uses whichever actually has energy:
//   - environmentRadiance: radiance along a sampled direction, already multiplied by visibility
//     (0 when the sky is occluded, which is the correct answer and not a failure)
//   - propagationIrradiance: irradiance interpolated from the world-space propagation volume, which
//     is what lets a region that sees no sky still receive energy from nearby lit geometry
// A path terminating with zero is legal; a path terminating with zero *because the lookup is
// directional* is the defect this function exists to prevent.
float3 rtTransportTerminal(float3 albedo, float3 environmentRadiance, float3 propagationIrradiance,
                           float energyCompensation)
{
    const float3 fromEnvironment = max(environmentRadiance, float3(0, 0, 0));
    const float3 fromPropagation = max(propagationIrradiance * (1.0 / kRTTransportPi), float3(0, 0, 0));
    const float3 incident = max(fromEnvironment, fromPropagation);
    return albedo * incident * max(energyCompensation, 1.0);
}

#endif // RT_TRANSPORT_SLANG
