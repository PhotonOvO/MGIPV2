#pragma once

// DDGI (Dynamic Diffuse Global Illumination) tunable configuration.
// Wave D0-1: plain POD config skeleton; consumed by later DDGI waves
// (probe volume, SDF ray trace, probe update, lighting sample).
// All defaults follow ddgi-implementation-plan.md section 4 (LuxGI-verified
// values with mobile-budget adjustments).

#include <glm/glm.hpp>

#include <cstdint>

namespace demo
{
	struct DDGIConfig
	{
		// --- Shared probe settings ---
		// Legacy grid dims field kept zeroed when Flax cascades own probe counts.
		glm::uvec3 gridDims{0u, 0u, 0u};
		// World-space distance between neighboring probes.
		float probeSpacing{1.5f};
		// Octahedral irradiance texel resolution per probe (excluding 2px border).
		uint32_t irradianceTexelSize{8u};
		// Octahedral depth texel resolution per probe (excluding 2px border).
		uint32_t depthTexelSize{16u};
		// Conservative default; callers can raise this toward desktop budgets.
		uint32_t raysPerProbe{64u};
		// Temporal blend factor: mix(newResult, history, hysteresis).
		float hysteresis{0.98f};
		// Irradiance storage gamma encode/decode exponent.
		float ddgiGamma{5.0f};
		// Depth update weight exponent: pow(dot(rayDir, texelDir), depthSharpness).
		float depthSharpness{50.0f};
		// Surface offset along normal when sampling probes (leak reduction).
		float normalBias{0.15f};
		// Max ray-hit distance. Must cover full cascade extent so empty-area probes
		// can trace across the compact Sponza bounds without pulling in distant misses.
		float maxDistance{48.0f};
		// Blend weight between IBL and DDGI irradiance in the lighting pass.
		float ddgiWeight{1.0f};

		// --- Flax-style settings (FGI-040, gated by runtimeMode == flaxStyle) ---
		// Maximum world-space distance from camera to extend GI coverage.
		float giDistance{50.0f};
		// Number of cascaded probe volumes (1-4). Outer cascades cover larger
		// regions at lower resolution.
		uint32_t maxCascades{2u};
		// Temporal response weight for irradiance/distance history blend.
		// Lower = faster response, higher = more stable. Flax default ~0.98.
		float probeHistoryWeight{0.95f};
		// Surface-to-camera bias used with normalBias during FlaxGI sampling.
		// A separate view term reduces visibility discontinuities at silhouettes.
		float viewBias{0.05f};
		// Indirect lighting multiplier applied when sampling DDGI in the light pass.
		float indirectLightingIntensity{1.5f};
		// Fallback irradiance color when no valid probe data is available.
		glm::vec4 fallbackIrradiance{0.0f, 0.0f, 0.0f, 1.0f};
		// Maximum probes updated per frame (budget cap). 0 = unlimited.
		uint32_t maxUpdatedProbesPerFrame{256u};
		// Inner-cascade update period. Each coarser cascade doubles this period,
		// while newly exposed probe slabs always update immediately.
		uint32_t cascadeUpdateFrequency{1u};
		// Rebuild active/dirty probe lists every N scheduled updates. The lists
		// remain valid between rebuilds because the scene SDF is static; scrolling
		// and resets bypass this period and classify immediately.
		uint32_t probeClassificationFrequency{8u};
		// Debug override: force a specific cascade for visualization (-1 = off).
		int32_t debugCascadeOverride{-1};

		// --- Surface Atlas (FGI-030) ---
		uint32_t surfaceAtlasResolution{2048u};
		uint32_t surfaceAtlasTileResolution{128u};
		float surfaceAtlasCoverageDistance{50.0f};

		// --- Feature gates ---
		// FlaxGI is the sole DDGI software fallback backend.
		bool enableGlobalSurfaceAtlas{true};
		bool enabled{true};

		// --- Flax GI runtime controls (R10: freeze/reset/single-step) ---
		bool flaxGIFreeze{false};
		bool flaxGISingleStep{false};
		bool flaxGIDisableIBL{false};

		// --- Pure ray-traced GI (RTGI) ---
		// Independent of the probe pipeline: a screen-space compute pass traces
		// hemisphere rays against the scene TLAS and feeds the lighting pass.
		bool rtgiEnabled{false};
		uint32_t rtgiRaysPerPixel{8u};
		float rtgiIntensity{1.0f};
		float rtgiMaxDistance{30.0f};
		float rtgiNormalBias{0.02f};
		float rtgiEnvironmentIntensity{1.0f};
		// Trace resolution scale (T1.2): 1.0 = full res, 0.5 = half res. Raw/history
		// targets are sized by this; resolved outputs stay full resolution.
		// 1.0, not the former 0.5. Tracing/denoising RTGI + reflections at half resolution caps the
		// high-frequency content of *reflections*: on a mirror it held 47% of the converged PT reference's
		// detail (HF 0.074 vs 0.157) with -26% peaks and +41% lifted darks, invariant to the reflection ray
		// count (4 vs 16 rays differed by 0.1 pp) and to every denoise knob, because all of them sit
		// downstream of this bottleneck. At 1.0 the mirror reads +3.3% (was -8.7%), the peaks land on the
		// reference (p99 0.1060 vs 0.1014) and detail returns to 89% of it.
		// COST, measured on the cloister automation (600 frames, Release, hidden window): 87.6 s -> 230.4 s,
		// i.e. ~2.6x frame time, because the RTGI trace + denoise are ~4x the pixel work. That is a
		// performance decision, deferred by the user (SC-009); correctness of the reflected signal wins here.
		float rtgiResolutionScale{1.0f};
		// RT reflections (T3.1): replace SSR/IBL specular with traced GGX reflections.
		bool rtgiReflectionsEnabled{true};
		uint32_t rtgiReflectionRaysPerPixel{4u};
		// 0.6 keeps every surface in this scene classified as rough, so no pure-HWRT reflection tile is
		// dispatched at all (see the RayScheduler log). Raising it to 0.85 makes 100% of the tiles
		// active but the reflection signal stays empty and the frame only gets darker, so the
		// reflection path needs its own fix before this is raised.
		// 0.6 classifies every surface in this scene as matte, so no reflection tile is dispatched at all.
		// Raising it to 0.85 makes 8160/8160 tiles trace (reflection raw goes from all-zero to 35.5% of
		// pixels non-zero) but the frame darkens sharply - p50 0.0877 -> 0.0588, near-black 1.6% -> 8.8%
		// - so the reflection *shading* is mis-scaled even though the tracing now works. Left at 0.6
		// until that is fixed, to keep the image usable.
		float rtgiReflectionRoughnessCutoff{0.6f};
		// Multi-bounce (T2.6): reuse the previous-frame screen HDR as incident radiance
		// at reprojected hit points instead of analytic single-bounce shading.
		// Default OFF: the raw screen-space reprojection ghosts under camera motion and
		// feeds back into the temporal upscaler. It needs the batch-6 temporal denoise
		// (disocclusion rejection + clamped history) before it is safe to enable.
		bool rtgiMultiBounce{false};
		// Number of path vertices per primary ray (1 = single bounce, which is the classic
		// screen-space-ish approximation; 2+ = real path tracing). More bounces fill enclosed
		// interiors and smooth out the "sunlit patch" blotchiness that a single bounce leaves,
		// at a proportional ray cost. Trace cost at 1080p / 0.5x, 8 rays/px:
		//   1 -> ~1.5 ms, 2 -> ~3.2 ms, 3 -> ~4.8 ms, 4 -> ~6.4 ms
		// 4 vertices, not 2 (feature 002, 2026-12-04): with the terminal compensation fixed and the
		// path continuations corrected, a 2-vertex path truncated the multi-bounce energy that fills
		// enclosed interiors. Measured on Step 3 (SHaRC off, so every bounce is traced), 1080p
		// Release, vs the 256 spp reference: 2 -> p50 -12.6% / near-black +2.54 pp / chroma -9.9%;
		// 4 -> p50 -9.3% / +0.14 pp / -6.2%. Steps 5+ terminate on the SHaRC cache, so the extra
		// vertices cost little there (they mostly extend the paths that miss the cache).
		// 8, not 4: since 2026-12-08 the Sponza asset carries a perfect mirror (sponza:sponza_68,
		// metallic 1 / roughness 0 / baseColorFactor 1) and the canonical reference traces 8 vertices.
		// Mirror surfaces bounce the corridor back and forth, so at a 4-vertex budget the mirror ROI read
		// -20% against the reference; at 8 it reads -9% and the whole region budget passes. The cost is
		// deferred work (SC-009), not a correctness question. MGIP_RTGI_BOUNCES still overrides it.
		uint32_t rtgiBounceCount{8u};
		// World-space radiance cache: lets a secondary vertex terminate with the previous
		// frame's fully reconstructed irradiance instead of tracing more rays, which is what
		// actually fills an enclosed interior.
		bool radianceCacheEnabled{true};
		// Sponza spans ~40 m, so 2 m cells give ~8k occupied cells against a 64k entry table
		// and keep hash aliasing low enough for the cell-match test to pass.
		float radianceCacheCellSize{2.0f};
		// Multi-scatter energy compensation, applied through rt_transport.slang's terminal term and
		// (feature 002) to the SHaRC terminal substitute in rtgi_trace / rt_reflection_trace.
		// History: 1.0 -> p50 -30.5% vs the reference, near-black 0.20%; 1.5 closed most of the
		// dark-region gap. Measured again after the path-continuation fix (2026-12-04, 256 spp
		// reference, linear): 1.5 -> Step 5 nb +1.37 pp / p50 -10.3%; 1.8 -> nb +0.29 pp / p50 -8.5%,
		// so 1.8 is the value that puts the truncated terminal at parity. The cache *hit* path in
		// intro_indirect_pt does NOT apply it (a voxel already stores a fully traced L_out).
		float rtgiMultiBounceIntensity{1.8f};
		// Denoise (T4.1/T4.2/T4.3): temporal accumulation + a-trous spatial filter write
		// the full-res *Resolved targets the lighting pass samples. Without this the raw
		// low-ray GI is noisy and ghosts under the temporal upscaler.
		bool rtgiTemporalEnabled{true};
		uint32_t rtgiHistoryMaxFrames{32u};
		bool rtgiSpatialEnabled{true};
		uint32_t rtgiSpatialIterations{3u};
		// Hit-shading terms (T2.2/T2.3/T2.4), each gated by a flag bit in the trace CBV.
		bool rtgiSunShadow{true};
		bool rtgiLocalLights{true};
		uint32_t rtgiMaxLocalLights{4u};
		bool rtgiEmissive{true};
		// Debug view (T6.3): 0=off, 1=diffuse raw, 2=diffuse resolved, 3=reflection raw,
		// 4=reflection resolved, 5=history length, 6=hit distance.
		int32_t rtgiDebugView{0};

		// Phase 3C: PC Hybrid RT Direct Lighting (2.B) + RTAO.
		bool hybridRTDirectLightingEnabled{false};
		float rtSunAngularRadius{0.012f};
		uint32_t rtDirectShadowRaysPerPixel{1u};
		// RIS streaming candidates for the direct pass (feature 002 T030). 1 = Step 4's plain
		// single-sample MC NEE, 8 = Step 7's streaming RIS. Both are the same kernel; only the
		// candidate count changes, which is what makes the step progression measurable.
		uint32_t rtDirectRisCandidates{8u};
		// Step 8: ReSTIR DI temporal reuse of the direct-lighting reservoir (T031).
		bool rtDirectRestirEnabled{false};
		uint32_t rtDirectRestirMaxTemporalM{20u};
		uint32_t rtDirectRestirSpatialNeighbors{4u};
		float rtDirectRestirSpatialRadiusPx{16.0f};
		bool rtaoEnabled{false};
		float rtaoRadius{2.5f};
		uint32_t rtaoRaysPerPixel{2u};

		// --- Hardware ray tracing (inline RayQuery vs scene TLAS) ---
		// When true, the Flax probe primary trace uses the MSC-compiled inline
		// RayQuery kernel against the scene TLAS instead of Global-SDF marching.
		bool flaxGIHardwareRayTracing{false};
		// Validation mode: RT kernel still marches the SDF for hitTime so the
		// irradiance is bit-identical to the SDF path, isolating the RT binding /
		// dispatch / residency plumbing for an exact A/B comparison.
		bool flaxGIHardwareRTMatchSDF{false};
	};

	struct FlaxGIDebugStatus
	{
		bool ddgiEnabled{false};
		bool flaxRequested{false};
		bool meshSDFLoaded{false};
		bool globalSDFPassReady{false};
		bool globalSDFVolumeReady{false};
		uint32_t globalSDFMeshCount{0};

		bool flaxResourcesReady{false};
		uint32_t flaxCascadeCount{0};
		bool flaxOutputReady{false};
		uint32_t flaxOutputParity{0};
		glm::uvec3 flaxProbesPerCascade{0u, 0u, 0u};

		bool surfaceAtlasRequested{false};
		bool surfaceAtlasReady{false};
		bool surfaceAtlasRasterReady{false};
		uint32_t surfaceAtlasObjects{0};
		uint32_t surfaceAtlasDirtyObjects{0};
		uint32_t surfaceAtlasTiles{0};

		uint64_t temporalFrameCounter{0};
		glm::vec3 globalSDFBoundsMin{0.0f};
		glm::vec3 globalSDFBoundsMax{0.0f};
		uint32_t globalSDFResolution{0};
	};
} // namespace demo
