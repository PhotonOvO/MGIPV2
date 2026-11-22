#include <metal_irconverter/metal_irconverter.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static uint8_t* rd(const char*p,size_t*n){FILE*f=fopen(p,"rb");fseek(f,0,SEEK_END);*n=ftell(f);fseek(f,0,SEEK_SET);uint8_t*b=malloc(*n);fread(b,1,*n,f);fclose(f);return b;}
int main(int argc,char**argv){
  const char*dxilP=argc>1?argv[1]:"ddgi_rt.dxil";const char*entry=argc>2?argv[2]:"CS_TraceRays";const char*out=argc>3?argv[3]:"ddgi_rt.metallib";
  size_t n;uint8_t*dxil=rd(dxilP,&n);
  // SRV t0..t10 (t10 = AS), UAV u0..u1, sampler s0..s4, CBV b0.
  IRDescriptorRange1 srv={.RangeType=IRDescriptorRangeTypeSRV,.NumDescriptors=11,.BaseShaderRegister=0,.RegisterSpace=0,.Flags=0,.OffsetInDescriptorsFromTableStart=0};
  IRDescriptorRange1 uav={.RangeType=IRDescriptorRangeTypeUAV,.NumDescriptors=2,.BaseShaderRegister=0,.RegisterSpace=0,.Flags=0,.OffsetInDescriptorsFromTableStart=0};
  IRDescriptorRange1 smp={.RangeType=IRDescriptorRangeTypeSampler,.NumDescriptors=5,.BaseShaderRegister=0,.RegisterSpace=0,.Flags=0,.OffsetInDescriptorsFromTableStart=0};
  IRRootParameter1 params[4]={
    {.ParameterType=IRRootParameterTypeDescriptorTable,.DescriptorTable={.NumDescriptorRanges=1,.pDescriptorRanges=&srv},.ShaderVisibility=IRShaderVisibilityAll},
    {.ParameterType=IRRootParameterTypeDescriptorTable,.DescriptorTable={.NumDescriptorRanges=1,.pDescriptorRanges=&uav},.ShaderVisibility=IRShaderVisibilityAll},
    {.ParameterType=IRRootParameterTypeDescriptorTable,.DescriptorTable={.NumDescriptorRanges=1,.pDescriptorRanges=&smp},.ShaderVisibility=IRShaderVisibilityAll},
    {.ParameterType=IRRootParameterTypeCBV,.Descriptor={.ShaderRegister=0,.RegisterSpace=0,.Flags=IRRootDescriptorFlagNone},.ShaderVisibility=IRShaderVisibilityAll}};
  IRVersionedRootSignatureDescriptor rs;memset(&rs,0,sizeof(rs));rs.version=IRRootSignatureVersion_1_1;
  rs.desc_1_1.NumParameters=4;rs.desc_1_1.pParameters=params;rs.desc_1_1.Flags=IRRootSignatureFlagNone;
  IRError*re=NULL;IRRootSignature*root=IRRootSignatureCreateFromDescriptor(&rs,&re);
  if(!root){printf("root fail %u\n",re?IRErrorGetCode(re):0);return 1;}
  IRObject*obj=IRObjectCreateFromDXIL(dxil,n,IRBytecodeOwnershipCopy);
  IRCompiler*c=IRCompilerCreate();IRCompilerSetGlobalRootSignature(c,root);
  IRCompilerSetMinimumGPUFamily(c,IRGPUFamilyApple9);IRCompilerSetMinimumDeploymentTarget(c,IROperatingSystem_macOS,"26.0.0");
  IRError*ce=NULL;IRObject*ir=IRCompilerAllocCompileAndLink(c,entry,obj,&ce);
  if(!ir){printf("compile fail %u\n",ce?IRErrorGetCode(ce):0);return 1;}
  IRMetalLibBinary*lib=IRMetalLibBinaryCreate();
  if(!IRObjectGetMetalLibBinary(ir,IRShaderStageCompute,lib)){printf("no compute bytecode\n");return 1;}
  size_t sz=IRMetalLibGetBytecodeSize(lib);uint8_t*b=malloc(sz);IRMetalLibGetBytecode(lib,b);
  FILE*f=fopen(out,"wb");fwrite(b,1,sz,f);fclose(f);printf("wrote %s (%zu bytes)\n",out,sz);
  // reflection: resource offsets in the GRS
  IRShaderReflection*refl=IRShaderReflectionCreate();
  if(IRObjectGetReflection(ir,IRShaderStageCompute,refl)){
    size_t cnt=IRShaderReflectionGetResourceCount(refl);
    IRResourceLocation*locs=malloc(cnt*sizeof(IRResourceLocation));
    IRShaderReflectionGetResourceLocations(refl,locs);
    printf("GRS resources (%zu):\n",cnt);
    for(size_t i=0;i<cnt;i++)printf("  space=%u slot=%u topLevelOffset=%u type=%d name=%s\n",locs[i].space,locs[i].slot,locs[i].topLevelOffset,locs[i].resourceType,locs[i].resourceName?locs[i].resourceName:"?");
    free(locs);
  }
  return 0;
}
