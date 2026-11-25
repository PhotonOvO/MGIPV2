// rt_kernel_compile.c — Metal Shader Converter inline-RayQuery COMPUTE kernel
// compiler (Slang -> HLSL -> DXC/DXIL -> metallib).
//
// Mirrors tools/rt_demo/ddgi_compile.c but takes the descriptor-table sizes from
// the command line so multiple GI kernels can share one root signature shape:
//   rt_kernel_compile <dxil> <entry> <out.metallib> [srvCount] [uavCount] [smpCount]
// Defaults match the DDGI trace kernel (SRV 11 / UAV 2 / sampler 5 / CBV 1).

#include <metal_irconverter/metal_irconverter.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t* read_file(const char* path, size_t* outSize)
{
  FILE* file = fopen(path, "rb");
  if(file == NULL)
  {
    fprintf(stderr, "open failed: %s\n", path);
    *outSize = 0;
    return NULL;
  }
  fseek(file, 0, SEEK_END);
  const long size = ftell(file);
  fseek(file, 0, SEEK_SET);
  uint8_t* bytes = (uint8_t*)malloc((size_t)size);
  if(bytes != NULL && fread(bytes, 1, (size_t)size, file) != (size_t)size)
  {
    free(bytes);
    bytes = NULL;
  }
  fclose(file);
  *outSize = bytes != NULL ? (size_t)size : 0;
  return bytes;
}

int main(int argc, char** argv)
{
  if(argc < 4)
  {
    fprintf(stderr,
            "usage: %s <dxil> <entry> <out.metallib> [srvCount] [uavCount] [smpCount]\n",
            argv[0]);
    return 2;
  }
  const char* dxilPath = argv[1];
  const char* entry = argv[2];
  const char* outPath = argv[3];
  const uint32_t srvCount = argc > 4 ? (uint32_t)atoi(argv[4]) : 11u;
  const uint32_t uavCount = argc > 5 ? (uint32_t)atoi(argv[5]) : 2u;
  const uint32_t smpCount = argc > 6 ? (uint32_t)atoi(argv[6]) : 5u;

  size_t dxilSize = 0;
  uint8_t* dxil = read_file(dxilPath, &dxilSize);
  if(dxil == NULL || dxilSize == 0)
    return 1;

  IRDescriptorRange1 srv = {
    .RangeType = IRDescriptorRangeTypeSRV,
    .NumDescriptors = srvCount,
    .BaseShaderRegister = 0,
    .RegisterSpace = 0,
    .Flags = 0,
    .OffsetInDescriptorsFromTableStart = 0};
  IRDescriptorRange1 uav = {
    .RangeType = IRDescriptorRangeTypeUAV,
    .NumDescriptors = uavCount,
    .BaseShaderRegister = 0,
    .RegisterSpace = 0,
    .Flags = 0,
    .OffsetInDescriptorsFromTableStart = 0};
  IRDescriptorRange1 smp = {
    .RangeType = IRDescriptorRangeTypeSampler,
    .NumDescriptors = smpCount,
    .BaseShaderRegister = 0,
    .RegisterSpace = 0,
    .Flags = 0,
    .OffsetInDescriptorsFromTableStart = 0};
  IRRootParameter1 params[4] = {
    {.ParameterType = IRRootParameterTypeDescriptorTable,
     .DescriptorTable = {.NumDescriptorRanges = 1, .pDescriptorRanges = &srv},
     .ShaderVisibility = IRShaderVisibilityAll},
    {.ParameterType = IRRootParameterTypeDescriptorTable,
     .DescriptorTable = {.NumDescriptorRanges = 1, .pDescriptorRanges = &uav},
     .ShaderVisibility = IRShaderVisibilityAll},
    {.ParameterType = IRRootParameterTypeDescriptorTable,
     .DescriptorTable = {.NumDescriptorRanges = 1, .pDescriptorRanges = &smp},
     .ShaderVisibility = IRShaderVisibilityAll},
    {.ParameterType = IRRootParameterTypeCBV,
     .Descriptor = {.ShaderRegister = 0, .RegisterSpace = 0, .Flags = IRRootDescriptorFlagNone},
     .ShaderVisibility = IRShaderVisibilityAll}};
  IRVersionedRootSignatureDescriptor rs;
  memset(&rs, 0, sizeof(rs));
  rs.version = IRRootSignatureVersion_1_1;
  rs.desc_1_1.NumParameters = 4;
  rs.desc_1_1.pParameters = params;
  rs.desc_1_1.Flags = IRRootSignatureFlagNone;

  IRError* error = NULL;
  IRRootSignature* root = IRRootSignatureCreateFromDescriptor(&rs, &error);
  if(root == NULL)
  {
    fprintf(stderr, "root signature failed: %u\n", error ? IRErrorGetCode(error) : 0u);
    return 1;
  }
  IRObject* object = IRObjectCreateFromDXIL(dxil, dxilSize, IRBytecodeOwnershipCopy);
  IRCompiler* compiler = IRCompilerCreate();
  IRCompilerSetGlobalRootSignature(compiler, root);
  IRCompilerSetMinimumGPUFamily(compiler, IRGPUFamilyApple9);
  IRCompilerSetMinimumDeploymentTarget(compiler, IROperatingSystem_macOS, "26.0.0");
  IRError* compileError = NULL;
  IRObject* ir = IRCompilerAllocCompileAndLink(compiler, entry, object, &compileError);
  if(ir == NULL)
  {
    fprintf(stderr, "compile failed: %u\n", compileError ? IRErrorGetCode(compileError) : 0u);
    return 1;
  }
  IRMetalLibBinary* lib = IRMetalLibBinaryCreate();
  if(!IRObjectGetMetalLibBinary(ir, IRShaderStageCompute, lib))
  {
    fprintf(stderr, "no compute bytecode in %s\n", entry);
    return 1;
  }
  const size_t bytecodeSize = IRMetalLibGetBytecodeSize(lib);
  uint8_t* bytecode = (uint8_t*)malloc(bytecodeSize);
  IRMetalLibGetBytecode(lib, bytecode);
  FILE* out = fopen(outPath, "wb");
  if(out == NULL)
  {
    fprintf(stderr, "open failed: %s\n", outPath);
    free(bytecode);
    return 1;
  }
  fwrite(bytecode, 1, bytecodeSize, out);
  fclose(out);
  printf("wrote %s (%zu bytes)\n", outPath, bytecodeSize);
  free(bytecode);
  return 0;
}
