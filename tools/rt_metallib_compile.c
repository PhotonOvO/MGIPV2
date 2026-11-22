// RT metallib compiler for the MGIP Metal 4 backend.
//
// Slang cannot target Metal ray tracing (neither inline RayQuery nor dedicated
// RT stages). RT shaders therefore go Slang -> HLSL -> DXC -> DXIL, and this tool
// converts the DXIL to Metal RT metallibs via the Metal Shader Converter library
// API (libmetalirconverter). The MSC 4.0 beta CLI crashes on root-signature JSON,
// so we use the library API with a version 1_1 root signature descriptor.
//
// Usage:
//   rt_metallib_compile <input.dxil> <output_dir> \
//       --raygen RayGen [--closesthit ClosestHit] [--miss Miss] \
//       [--anyhit AnyHit] [--intersection Intersection] [--callable Callable] \
//       --rs "srv:t0:1,uav:u0:1[,cbv:b0:1]" \
//       [--gpu-family apple9] [--os macos26]
//
// Requires GPUFamilyApple9 + macOS 16/iOS 19+ for the intersection-function-buffer
// mode (the default). Links -lmetalirconverter.

#include <metal_irconverter/metal_irconverter.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_PARAMS 16
#define MAX_STAGES 8

typedef struct { const char* entry; IRShaderStage stage; const char* suffix; const char* dxilPath; } StageSpec;

static uint8_t* read_file(const char* path, size_t* size) {
    FILE* f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "error: cannot open %s\n", path); exit(1); }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t* buf = (uint8_t*)malloc((size_t)n);
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) { fprintf(stderr, "error: short read %s\n", path); exit(1); }
    fclose(f); *size = (size_t)n; return buf;
}

static void write_metallib(IRObject* ir, IRShaderStage stage, const char* path) {
    IRMetalLibBinary* lib = IRMetalLibBinaryCreate();
    if (!IRObjectGetMetalLibBinary(ir, stage, lib)) {
        fprintf(stderr, "error: no metallib bytecode for %s\n", path);
        IRMetalLibBinaryDestroy(lib); exit(1);
    }
    size_t n = IRMetalLibGetBytecodeSize(lib);
    uint8_t* bytes = (uint8_t*)malloc(n);
    IRMetalLibGetBytecode(lib, bytes);
    FILE* f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "error: cannot write %s\n", path); exit(1); }
    fwrite(bytes, 1, n, f); fclose(f);
    printf("  wrote %s (%zu bytes)\n", path, n);
    free(bytes); IRMetalLibBinaryDestroy(lib);
}

// Parse a root-signature spec like "srv:t0:1,uav:u0:1,cbv:b0:2" into v1_1
// descriptor-table parameters. Each item becomes one descriptor table.
static int parse_rs(const char* spec, IRRootParameter1* params,
                    IRDescriptorRange1* ranges, int maxParams) {
    int n = 0;
    const char* p = spec;
    while (*p && n < maxParams) {
        char type[16]; int reg = 0, count = 1, space = 0;
        char regStr[32];
        if (sscanf(p, "%15[^:]:%31[^:]:%d", type, regStr, &count) < 2) {
            fprintf(stderr, "error: bad root-signature item near '%s'\n", p); exit(1);
        }
        // register may carry a space suffix like t0:1 or t0(space1)
        if (regStr[0] == 't' || regStr[0] == 'u' || regStr[0] == 'b' || regStr[0] == 's')
            reg = atoi(regStr + 1);
        IRDescriptorRangeType rt;
        if (!strcmp(type, "srv")) rt = IRDescriptorRangeTypeSRV;
        else if (!strcmp(type, "uav")) rt = IRDescriptorRangeTypeUAV;
        else if (!strcmp(type, "cbv")) rt = IRDescriptorRangeTypeCBV;
        else { fprintf(stderr, "error: unknown range type '%s'\n", type); exit(1); }
        ranges[n] = (IRDescriptorRange1){ .RangeType = rt, .NumDescriptors = (uint32_t)count,
            .BaseShaderRegister = (uint32_t)reg, .RegisterSpace = (uint32_t)space,
            .Flags = 0, .OffsetInDescriptorsFromTableStart = 0 };
        params[n] = (IRRootParameter1){ .ParameterType = IRRootParameterTypeDescriptorTable,
            .DescriptorTable = { .NumDescriptorRanges = 1, .pDescriptorRanges = &ranges[n] },
            .ShaderVisibility = IRShaderVisibilityAll };
        n++;
        const char* comma = strchr(p, ',');
        if (!comma) break;
        p = comma + 1;
    }
    return n;
}

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: rt_metallib_compile <input.dxil> <output_dir> "
                "--raygen NAME [--closesthit NAME] [--miss NAME] [--anyhit NAME] "
                "[--intersection NAME] [--callable NAME] --rs SPEC "
                "[--gpu-family apple9|apple8|metal3] [--os macos26|macos15]\n");
        return 1;
    }
    const char* dxilPath = argv[1];
    const char* outDir = argv[2];
    const char* rsSpec = NULL;
    const char* gpuFamily = "apple9";
    const char* osVer = "26.0.0";
    int raygenVisible = 0;
    StageSpec stages[MAX_STAGES]; int nStages = 0;
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--rs") && i + 1 < argc) rsSpec = argv[++i];
        else if (!strcmp(argv[i], "--raygen-visible")) raygenVisible = 1;
        else if (!strcmp(argv[i], "--gpu-family") && i + 1 < argc) gpuFamily = argv[++i];
        else if (!strcmp(argv[i], "--os") && i + 1 < argc) osVer = argv[++i];
        else if (!strcmp(argv[i], "--raygen") && i + 1 < argc) {
            stages[nStages++] = (StageSpec){ argv[++i], IRShaderStageRayGeneration, "raygen", NULL }; }
        else if (!strcmp(argv[i], "--closesthit") && i + 1 < argc) {
            stages[nStages++] = (StageSpec){ argv[++i], IRShaderStageClosestHit, "closesthit", NULL }; }
        else if (!strcmp(argv[i], "--miss") && i + 1 < argc) {
            stages[nStages++] = (StageSpec){ argv[++i], IRShaderStageMiss, "miss", NULL }; }
        else if (!strcmp(argv[i], "--anyhit") && i + 1 < argc) {
            stages[nStages++] = (StageSpec){ argv[++i], IRShaderStageAnyHit, "anyhit", NULL }; }
        else if (!strcmp(argv[i], "--intersection") && i + 1 < argc) {
            stages[nStages++] = (StageSpec){ argv[++i], IRShaderStageIntersection, "intersection", NULL }; }
        else if (!strcmp(argv[i], "--callable") && i + 1 < argc) {
            stages[nStages++] = (StageSpec){ argv[++i], IRShaderStageCallable, "callable", NULL }; }
        else if (!strcmp(argv[i], "--stage-dxil") && i + 2 < argc) {
            // --stage-dxil <entry> <dxil>: per-stage DXIL (Slang emits one entry per HLSL).
            const char* e = argv[++i]; const char* p = argv[++i];
            int found = 0;
            for (int s = 0; s < nStages; s++) if (!strcmp(stages[s].entry, e)) { stages[s].dxilPath = p; found = 1; }
            if (!found) { fprintf(stderr, "error: --stage-dxil for unknown entry '%s'\n", e); return 1; }
        }
        else { fprintf(stderr, "error: unknown arg '%s'\n", argv[i]); return 1; }
    }
    if (!rsSpec || nStages == 0) { fprintf(stderr, "error: need --rs and at least one stage\n"); return 1; }

    size_t dxilSize = 0; uint8_t* dxil = NULL;
    if (strcmp(dxilPath, "-") != 0) dxil = read_file(dxilPath, &dxilSize);
    // Load per-stage DXIL objects (fall back to the shared input DXIL).
    IRObject* stageObjs[MAX_STAGES]; uint8_t* stageBufs[MAX_STAGES];
    for (int i = 0; i < nStages; i++) {
        if (stages[i].dxilPath) {
            size_t sz; stageBufs[i] = read_file(stages[i].dxilPath, &sz);
            stageObjs[i] = IRObjectCreateFromDXIL(stageBufs[i], sz, IRBytecodeOwnershipCopy);
        } else {
            if (!dxil) { fprintf(stderr, "error: stage %s has no DXIL\n", stages[i].entry); return 1; }
            stageBufs[i] = NULL;
            stageObjs[i] = IRObjectCreateFromDXIL(dxil, dxilSize, IRBytecodeOwnershipCopy);
        }
    }

    IRRootParameter1 params[MAX_PARAMS]; IRDescriptorRange1 ranges[MAX_PARAMS];
    int nParams = parse_rs(rsSpec, params, ranges, MAX_PARAMS);
    IRVersionedRootSignatureDescriptor rsDesc;
    memset(&rsDesc, 0, sizeof(rsDesc));
    rsDesc.version = IRRootSignatureVersion_1_1; // MSC 4.0 rejects 1_0
    rsDesc.desc_1_1.NumParameters = (uint32_t)nParams;
    rsDesc.desc_1_1.pParameters = params;
    rsDesc.desc_1_1.NumStaticSamplers = 0;
    rsDesc.desc_1_1.pStaticSamplers = NULL;
    rsDesc.desc_1_1.Flags = IRRootSignatureFlagNone;
    IRError* rsErr = NULL;
    IRRootSignature* rootSig = IRRootSignatureCreateFromDescriptor(&rsDesc, &rsErr);
    if (!rootSig) { fprintf(stderr, "error: root signature code=%u\n", rsErr ? IRErrorGetCode(rsErr) : 0); return 1; }

    IRCompiler* compiler = IRCompilerCreate();
    IRCompilerSetGlobalRootSignature(compiler, rootSig);
    IRGPUFamily fam = IRGPUFamilyApple9;
    if (!strcmp(gpuFamily, "apple8")) fam = IRGPUFamilyApple8;
    else if (!strcmp(gpuFamily, "metal3")) fam = IRGPUFamilyMetal3;
    IRCompilerSetMinimumGPUFamily(compiler, fam);
    IRCompilerSetMinimumDeploymentTarget(compiler, IROperatingSystem_macOS, osVer);

    // Gather intrinsic masks from hit/miss/callable stages for an optimal interface.
    uint64_t chsMask = IRIntrinsicMaskClosestHitAll, missMask = IRIntrinsicMaskMissShaderAll;
    uint64_t anyHitMask = IRIntrinsicMaskAnyHitShaderAll, callableMask = IRIntrinsicMaskCallableShaderAll;
    for (int i = 0; i < nStages; i++) {
        uint64_t m = IRObjectGatherRaytracingIntrinsics(stageObjs[i], stages[i].entry);
        if (stages[i].stage == IRShaderStageClosestHit) chsMask = m;
        else if (stages[i].stage == IRShaderStageMiss) missMask = m;
        else if (stages[i].stage == IRShaderStageAnyHit) anyHitMask = m;
        else if (stages[i].stage == IRShaderStageCallable) callableMask = m;
    }
    IRRayTracingPipelineConfiguration* rtcfg = IRRayTracingPipelineConfigurationCreate();
    IRRayTracingPipelineConfigurationSetMaxAttributeSizeInBytes(rtcfg, 32);
    IRRayTracingPipelineConfigurationSetIntrinsicMasks(rtcfg, chsMask, missMask, anyHitMask, callableMask);
    IRRayTracingPipelineConfigurationSetRayGenerationCompilationMode(rtcfg,
        raygenVisible ? IRRayGenerationCompilationVisibleFunction : IRRayGenerationCompilationKernel);
    IRRayTracingPipelineConfigurationSetIntersectionFunctionCompilationMode(rtcfg,
        IRIntersectionFunctionCompilationIntersectionFunctionBufferFunction);
    IRRayTracingPipelineConfigurationSetMaxRecursiveDepth(rtcfg, 1);
    IRCompilerSetRayTracingPipelineConfiguration(compiler, rtcfg);
    IRCompilerSetHitgroupType(compiler, IRHitGroupTypeTriangles);

    int failures = 0;
    for (int i = 0; i < nStages; i++) {
        IRError* err = NULL;
        IRObject* ir = IRCompilerAllocCompileAndLink(compiler, stages[i].entry, stageObjs[i], &err);
        if (!ir) {
            fprintf(stderr, "error: compile %s code=%u\n", stages[i].entry, err ? IRErrorGetCode(err) : 0);
            if (err) IRErrorDestroy(err);
            failures++; continue;
        }
        char path[1024];
        snprintf(path, sizeof(path), "%s/%s.metallib", outDir, stages[i].suffix);
        write_metallib(ir, stages[i].stage, path);
        IRObjectDestroy(ir);
    }

    // Synthesize the indirect ray dispatch function (used to launch raygen).
    IRMetalLibBinary* dispatchLib = IRMetalLibBinaryCreate();
    if (IRMetalLibSynthesizeIndirectRayDispatchFunction(compiler, dispatchLib)) {
        size_t n = IRMetalLibGetBytecodeSize(dispatchLib);
        uint8_t* b = (uint8_t*)malloc(n); IRMetalLibGetBytecode(dispatchLib, b);
        char path[1024]; snprintf(path, sizeof(path), "%s/raydispatch.metallib", outDir);
        FILE* f = fopen(path, "wb"); fwrite(b, 1, n, f); fclose(f);
        printf("  wrote %s (%zu bytes)\n", path, n); free(b);
    }
    IRMetalLibBinaryDestroy(dispatchLib);

    // Synthesize the indirect triangle intersection function (wraps Metal built-in
    // triangle intersection for the SBT / intersection function table).
    IRMetalLibBinary* intersectLib = IRMetalLibBinaryCreate();
    if (IRMetalLibSynthesizeIndirectIntersectionFunction(compiler, intersectLib)) {
        size_t n = IRMetalLibGetBytecodeSize(intersectLib);
        uint8_t* b = (uint8_t*)malloc(n); IRMetalLibGetBytecode(intersectLib, b);
        char path[1024]; snprintf(path, sizeof(path), "%s/intersection.metallib", outDir);
        FILE* f = fopen(path, "wb"); fwrite(b, 1, n, f); fclose(f);
        printf("  wrote %s (%zu bytes)\n", path, n); free(b);
    }
    IRMetalLibBinaryDestroy(intersectLib);

    IRRayTracingPipelineConfigurationDestroy(rtcfg);
    IRCompilerDestroy(compiler);
    IRRootSignatureDestroy(rootSig);
    for (int i = 0; i < nStages; i++) { IRObjectDestroy(stageObjs[i]); free(stageBufs[i]); }
    free(dxil);
    if (failures) { fprintf(stderr, "FAILED: %d stage(s)\n", failures); return 1; }
    printf("OK: RT pipeline compiled (%d stages)\n", nStages);
    return 0;
}