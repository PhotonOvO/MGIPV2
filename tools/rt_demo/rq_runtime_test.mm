#define NS_PRIVATE_IMPLEMENTATION
#define MTL_PRIVATE_IMPLEMENTATION
#define CA_PRIVATE_IMPLEMENTATION
#define IR_PRIVATE_IMPLEMENTATION
#define IR_RUNTIME_METALCPP
#include <Metal/Metal.hpp>
#include <Metal/MTL4CommandAllocator.hpp>
#include <Metal/MTL4CommandBuffer.hpp>
#include <Metal/MTL4CommandQueue.hpp>
#include <Metal/MTL4ComputePipeline.hpp>
#include <Metal/MTL4Compiler.hpp>
#include <Metal/MTL4LibraryFunctionDescriptor.hpp>
#include <Metal/MTLResidencySet.hpp>
#include <Foundation/Foundation.hpp>
#include <metal_irconverter_runtime/metal_irconverter_runtime.h>
#include "MetalSceneAccelerationStructure.h"
#include <cstdio>
#include <vector>
using namespace demo::rhi::metal;
static MTL::Library* loadLib(MTL::Device*d,const char*p){FILE*f=fopen(p,"rb");fseek(f,0,SEEK_END);long n=ftell(f);fseek(f,0,SEEK_SET);std::vector<uint8_t>b(n);fread(b.data(),1,n,f);fclose(f);dispatch_data_t dd=dispatch_data_create(b.data(),n,NULL,DISPATCH_DATA_DESTRUCTOR_DEFAULT);NS::Error*e=nullptr;return d->newLibrary(dd,&e);}
int main(){
  setvbuf(stdout,NULL,_IONBF,0);
  MTL::Device*dev=MTL::CreateSystemDefaultDevice();
  float verts[]={-1,-1,2, 1,-1,2, 0,1,2};uint32_t idx[]={0,1,2};
  MTL::Buffer*vb=dev->newBuffer(verts,sizeof(verts),MTL::ResourceStorageModeShared);
  MTL::Buffer*ib=dev->newBuffer(idx,sizeof(idx),MTL::ResourceStorageModeShared);
  std::vector<SceneBlasInput>meshes(1);meshes[0]={vb,0,12,3,ib,0,3};
  std::vector<SceneInstanceInput>insts(1);insts[0].blasIndex=0;
  MetalSceneAccelerationStructure as;bool ok=as.build(dev,meshes,insts);
  printf("AS ok=%d\n",ok);if(!ok)return 1;
  MTL::Library*lib=loadLib(dev,"rq.metallib");
  auto*cd=MTL4::CompilerDescriptor::alloc()->init();MTL4::Compiler*comp=dev->newCompiler(cd,nullptr);cd->release();
  auto*pd=MTL4::ComputePipelineDescriptor::alloc()->init();
  auto*fd=MTL4::LibraryFunctionDescriptor::alloc()->init();fd->setLibrary(lib);fd->setName(NS::String::string("rq_cs",NS::UTF8StringEncoding));
  pd->setComputeFunctionDescriptor(fd);NS::Error*pe=nullptr;
  MTL::ComputePipelineState*pipe=comp->newComputePipelineState(pd,nullptr,&pe);
  if(!pipe){printf("pipe fail %s\n",pe->localizedDescription()->utf8String());return 1;}
  const uint32_t W=64,H=64;
  auto*td=MTL::TextureDescriptor::texture2DDescriptor(MTL::PixelFormatRGBA8Unorm,W,H,false);
  td->setUsage(MTL::TextureUsageShaderRead|MTL::TextureUsageShaderWrite);td->setStorageMode(MTL::StorageModeShared);
  MTL::Texture*out=dev->newTexture(td);
  // MSC AS header + descriptor tables + GRS
  MTL::Buffer*asHeader=dev->newBuffer(sizeof(IRRaytracingAccelerationStructureGPUHeader)+4,MTL::ResourceStorageModeShared);
  uint32_t contrib[1]={0};
  IRRaytracingSetAccelerationStructure((uint8_t*)asHeader->contents(),as.tlas()->gpuResourceID(),
     (uint8_t*)asHeader->contents()+sizeof(IRRaytracingAccelerationStructureGPUHeader),
     asHeader->gpuAddress()+sizeof(IRRaytracingAccelerationStructureGPUHeader),contrib,1);
  IRDescriptorTableEntry dt0{};IRDescriptorTableSetAccelerationStructure(&dt0,asHeader->gpuAddress());
  IRDescriptorTableEntry dt1{};dt1.textureViewID=out->gpuResourceID()._impl;
  MTL::Buffer*dt0b=dev->newBuffer(&dt0,sizeof(dt0),MTL::ResourceStorageModeShared);
  MTL::Buffer*dt1b=dev->newBuffer(&dt1,sizeof(dt1),MTL::ResourceStorageModeShared);
  uint64_t grs[2]={dt0b->gpuAddress(),dt1b->gpuAddress()};
  MTL::Buffer*grsb=dev->newBuffer(grs,sizeof(grs),MTL::ResourceStorageModeShared);
  auto*rd=MTL::ResidencySetDescriptor::alloc()->init();MTL::ResidencySet*rs=dev->newResidencySet(rd,nullptr);rd->release();
  MTL::Allocation*al[]={(MTL::Allocation*)as.tlas(),(MTL::Allocation*)as.blas(0),(MTL::Allocation*)out,(MTL::Allocation*)vb,(MTL::Allocation*)ib,(MTL::Allocation*)as.scratch(),(MTL::Allocation*)asHeader,(MTL::Allocation*)dt0b,(MTL::Allocation*)dt1b,(MTL::Allocation*)grsb};
  rs->addAllocations(al,10);rs->commit();
  auto*qd=MTL4::CommandQueueDescriptor::alloc()->init();MTL4::CommandQueue*q=dev->newMTL4CommandQueue(qd,nullptr);qd->release();
  MTL4::CommandAllocator*a2=dev->newCommandAllocator();MTL4::CommandBuffer*c2=dev->newCommandBuffer();
  c2->beginCommandBuffer(a2);c2->useResidencySet(rs);
  MTL4::ComputeCommandEncoder*e2=c2->computeCommandEncoder();e2->setComputePipelineState(pipe);
  auto*ad=MTL4::ArgumentTableDescriptor::alloc()->init();ad->setMaxBufferBindCount(4);ad->setMaxTextureBindCount(1);
  MTL4::ArgumentTable*at=dev->newArgumentTable(ad,nullptr);ad->release();
  at->setAddress(grsb->gpuAddress(),kIRArgumentBufferBindPoint);
  e2->setArgumentTable(at);e2->dispatchThreads(MTL::Size(W,H,1),MTL::Size(8,8,1));e2->endEncoding();c2->endCommandBuffer();
  MTL::SharedEvent*ev=dev->newSharedEvent();q->commit(&c2,1);q->signalEvent(ev,1);ev->waitUntilSignaledValue(1,10000);
  std::vector<uint8_t>px(W*H*4);out->getBytes(px.data(),W*4,MTL::Region::Make2D(0,0,W,H),0);
  int red=0,blue=0;for(uint32_t i=0;i<W*H;i++){if(px[i*4]>128)red++;if(px[i*4+2]>128)blue++;}
  printf("inline RayQuery vs TLAS: %d red(hit) %d blue(miss) / %u\n",red,blue,W*H);
  printf(red>0?"SUCCESS: MSC inline RayQuery traces TLAS\n":"FAIL\n");
  return 0;
}
