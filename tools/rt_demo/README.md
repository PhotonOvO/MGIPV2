# Metal 4 Hardware Ray Tracing — validated minimal demo

Proven end-to-end on Apple M3 Ultra (macOS 26, Metal 4): builds a triangle BLAS +
instance TLAS, dispatches inline ray tracing (`intersector`), reads back hit/miss.
Result: 50/4096 rays hit the triangle (matches geometry projection).

## Files
- `rt_inline.metal` — MSL inline-RT kernel (`intersector<triangle_data, instancing>`,
  `acceleration_structure<instancing> [[buffer(0)]]`).
- `rt_runtime_demo.mm` — Metal 4 host: AS build (Metal 3 AS encoder), compute pipeline,
  residency set, argument-table binding, dispatch, readback.
- `rt_metallib_compile.c` — MSC library-API tool for the Slang->HLSL->DXC->DXIL->metallib
  RT-pipeline path (raygen/closesthit/miss). See project `compile_slang_metal_rt`.

## Key binding facts (Metal 4)
- Bind the TLAS with `argumentTable->setResource(tlas->gpuResourceID(), idx)` — NOT
  setAddress/gpuAddress (MTL::AccelerationStructure has no gpuAddress).
- All resources referenced by the argument table must be in a committed residency set
  (`useResidencySet` on the command buffer).
- Inline RT (`intersector`) needs NO SBT / visible function table / AS header.

## Build / run
```
TC=com.apple.dt.toolchain.Metal.32023.921.5
xcrun --toolchain $TC metal -std=metal4.0 -c rt_inline.metal -o rt_inline.air
xcrun --toolchain $TC metallib rt_inline.air -o rt_inline.metallib
clang++ -std=c++20 -fobjc-arc rt_runtime_demo.mm -o rt_runtime_demo \
  -I<metal-cpp> -I/usr/local/include -framework Metal -framework Foundation \
  -framework QuartzCore -L/usr/local/lib -lmetalirconverter -Wl,-rpath,/usr/local/lib
./rt_runtime_demo <dir-with-rt_inline.metallib>
```

## Two RT paths
1. **Native MSL inline RT (this demo)** — PROVEN working, simplest binding. RT shader in MSL.
2. **MSC DXIL RT pipeline (raygen/closesthit/miss + SBT)** — compile chain validated
   (`compile_slang_metal_rt`), but runtime SBT binding hit `functionHandle` returning nil;
   needs the Metal 4 visible-function-handle mechanism resolved (see Apple RTRDemo).

## Scene acceleration structure (project component)
`rhi/metal/MetalSceneAccelerationStructure.{h,cpp}` — reusable BLAS-per-mesh +
instance-TLAS builder, integrated into the Metal backend (DEMO_METAL4_SOURCES).
Validated by `rt_as_test.mm` (2-mesh scene → 95/4096 rays hit, matches geometry).

### Validated facts / gotchas
- **Use the Metal 3 AS-building path** (`accelerationStructureCommandEncoder`,
  `MTL::PrimitiveAccelerationStructureDescriptor` + `MTL::InstanceAccelerationStructureDescriptor`
  with `setInstancedAccelerationStructures`). The Metal 4 `MTL4*` descriptor +
  indirect-instance path produced an empty TLAS in testing.
- **Indices must be LOCAL to each BLAS** (0-based within the mesh's vertex range).
  Global/shared-arena indices must be rebased per mesh, else the BLAS is empty.
- **DisableTriangleCulling** on instances for DDGI (probe rays hit surfaces from
  all directions): `Opaque | DisableTriangleStructureInstanceOptionDisableTriangleCulling`.
- Size the scratch buffer ONCE (max of BLAS+TLAS build scratch) before encoding.
- Bind TLAS to RT shaders: `argumentTable->setResource(tlas->gpuResourceID(), slot)`.
- Make geometry + scratch + AS resident (residency set) for GPU access.

## DDGI hardware-RT integration — remaining phases
Foundation (AS builder) done. Remaining:
1. Wire AS build into renderer from MeshPool + scene instances (rebase indices to
   local per BLAS; rebuild/refit on scene change).
2. Hardware-RT DDGI trace shader: replace `traceGlobalSDF` with `intersector`
   (MSL, or Slang->HLSL->MSC inline RayQuery). Hit still samples Surface Atlas /
   radiance sources; also replace SDF visibility (shadow) rays.
3. FlaxDDGIPass wiring + residency + TLAS binding.

## Inline RayQuery compute path (for DDGI) — VALIDATED
`rq_test.slang` (RayQuery compute) -> Slang->HLSL(cs_6_5)->DXC->DXIL -> MSC library
API (`rq_compile.c`, compile as compute kernel, root sig v1_1, Apple9/macOS26) ->
metallib. Runtime (`rq_runtime_test.mm`): bind TLAS via MSC AS-header model, dispatch,
traces correctly (50/4096 hit on the test triangle).

### MSC inline-RayQuery binding model (differs from native MSL intersector)
- Build AS header: `IRRaytracingSetAccelerationStructure(headerBuf, tlas->gpuResourceID(),
  instanceContributionsPtr, contributionsGPUAddr, contribs, count)`.
- Descriptor table 0 (AS SRV): `IRDescriptorTableSetAccelerationStructure(&dt0, asHeader.gpuAddress())`.
- Descriptor table 1 (UAV): `dt1.textureViewID = outTex->gpuResourceID()._impl`.
- GRS (top-level arg buffer) = [dt0.gpuAddress, dt1.gpuAddress]; bind via
  `argumentTable->setAddress(grs.gpuAddress(), kIRArgumentBufferBindPoint /*=2*/)`.
- All of TLAS/BLAS/AS-header/desc-tables/GRS/output must be in a committed residency set.
- Compile with `IR_RUNTIME_METALCPP` defined when including the runtime header in metal-cpp TUs.

### DDGI shader integration (remaining)
In `ddgi_flax_trace_rays.slang`: add `RaytracingAccelerationStructure` binding, replace
`traceGlobalSDF(...)` with `RayQuery.TraceRayInline` + `Proceed`, map hit.hitTime ->
`q.CommittedRayTInterval`, compute hit normal from triangle vertex normals via
`CommittedTriangleBarycentrics` (needs vertex/index buffer bindings). Compile via the
inline-RayQuery path above; bind TLAS in FlaxDDGIPass via the AS-header model.

## DDGI hardware-RT shader variant — COMPILES to metallib
`shaders/ddgi_flax_trace_rays_rt.slang` = hybrid variant: primary probe trace uses
`RayQuery.TraceRayInline(sceneAS)` (binding 16) -> `CommittedRayT()` mapped to
`GlobalSDFTraceHit.hitTime`; hit normal/albedo/shadow visibility still use Global SDF.
Compiles Slang->HLSL(cs_6_5)->DXC->DXIL->MSC (`ddgi_compile.c`) -> ddgi_rt.metallib.

### DDGI MSC root signature (v1_1) + GRS layout
- Descriptor table SRV t0..t10 (t10 = sceneAS), UAV u0..u1, sampler s0..s4, CBV b0.
- GRS = [srvTablePtr@0, uavTablePtr@8, smpTablePtr@16, cbvPtr@24].
- SRV table slot 10 = AS header GPU address (IRDescriptorTableSetAccelerationStructure).
- Surface-atlas bindings drop out (kUseSurfaceAtlas=false).

### Remaining: FlaxDDGIPass runtime binding
Bind the MSC-compiled DDGI kernel via the GRS + descriptor tables (TLAS AS-header at
SRV slot 10, probe data/trace/history/SDF/albedo/env resources, cascadePush CBV), all
resident. Select SDF vs hardware-RT variant via a DDGI config flag. Verify irradiance
matches the SDF baseline at runtime.

## Runtime integration — DONE & VERIFIED
- RHI hook Device::encodeDDGIRayQueryTrace (GRS+descriptor tables+AS header+CBV,
  TLAS/BLAS residency via trackNativeAllocation, indirect dispatch).
- rhi/metal/MetalDDGIRayTracing.{h,cpp} builds the MSC GRS binding.
- FlaxDDGIPass: --ddgi-rt (RayQuery kernel) and --ddgi-rt-match (SDF-hitTime kernel
  through the same MSC/GRS plumbing) both dispatch via the hook; SDF fallback intact.
- Verified: [SceneRT] TLAS rebuilt=1 tlasID=394 draws=393; GPU smoke 10 frames; no
  GPU faults/validation errors; scene lit (center mean RGB ~[102,96,95]).

## Irradiance A/B (Sponza, viewer, 130s, center-region mean abs diff /255)
- SDF vs SDF (noise floor: animated lights + temporal blend): 1.85
- SDF vs MatchSDF (same SDF hitTime, MSC codegen):            8.03
- => MatchSDF is NOT bit-identical to Slang->Metal SDF.

## Why "完全一致" (bit-exact) is not achievable here
1. Pure RT vs SDF: irradiance is sampled at hitPos=origin+dir*hitTime. SDF returns a
   voxel-approximate hitTime (sdf_common.slang:127); hardware RT returns the exact
   triangle hitTime. Different hitPos -> different albedo/normal/shadow -> different
   radiance. Fundamentally cannot be bit-identical.
2. Even MatchSDF (identical SDF hitTime logic) differs because the MSC path is
   Slang->HLSL->DXC->MSC while the baseline is Slang->Metal: different compiler
   codegen/precision yields different FP results (~4x the run-to-run noise floor).
