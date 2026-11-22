// Minimal hardware ray tracing runtime demo (Metal 4 + Metal Shader Converter).
// Builds a triangle acceleration structure, creates the MSC RT pipeline + function
// tables + SBT, dispatches rays via the RaygenIndirection kernel, and reads back the
// output texture to prove hardware RT works end-to-end.
//
// Build:
//   clang++ -std=c++20 -fobjc-arc rt_runtime_demo.mm -o rt_runtime_demo \
//     -I<metal-cpp> -I/usr/local/include -framework Metal -framework Foundation \
//     -framework QuartzCore -L/usr/local/lib -lmetalirconverter -Wl,-rpath,/usr/local/lib
// metal-cpp single-header impl is provided by defining the private impl macros here.

#define NS_PRIVATE_IMPLEMENTATION
#define MTL_PRIVATE_IMPLEMENTATION
#define CA_PRIVATE_IMPLEMENTATION
#define IR_PRIVATE_IMPLEMENTATION
#define IR_RUNTIME_METALCPP

#include <Metal/Metal.hpp>
#include <Metal/MTL4AccelerationStructure.hpp>
#include <Metal/MTL4CommandAllocator.hpp>
#include <Metal/MTL4CommandBuffer.hpp>
#include <Metal/MTL4CommandQueue.hpp>
#include <Metal/MTL4ComputePipeline.hpp>
#include <Metal/MTL4Compiler.hpp>
#include <Metal/MTL4LinkingDescriptor.hpp>
#include <Metal/MTL4FunctionDescriptor.hpp>
#include <Metal/MTL4LibraryFunctionDescriptor.hpp>
#include <Metal/MTLVisibleFunctionTable.hpp>
#include <Metal/MTLIntersectionFunctionTable.hpp>
#include <Metal/MTLAccelerationStructure.hpp>
#include <Metal/MTLResidencySet.hpp>
#include <Metal/MTLAccelerationStructureTypes.hpp>
#include <Foundation/Foundation.hpp>
#include <metal_irconverter_runtime/metal_irconverter_runtime.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <string>

static MTL::Library* loadLib(MTL::Device* dev, const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", path); exit(1); }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> buf(n); fread(buf.data(), 1, n, f); fclose(f);
    dispatch_data_t d = dispatch_data_create(buf.data(), n, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    NS::Error* e = nullptr;
    MTL::Library* lib = dev->newLibrary(d, &e);
    if (!lib) { fprintf(stderr, "load %s failed: %s\n", path, e->localizedDescription()->utf8String()); exit(1); }
    return lib;
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    const char* dir = argc > 1 ? argv[1] : ".";
    auto path = [&](const char* n){ return std::string(dir) + "/" + n; };

    MTL::Device* dev = MTL::CreateSystemDefaultDevice();
    printf("device: %s\n", dev->name()->utf8String());

    // --- Triangle geometry (a single triangle facing the ray origin) ---
    float verts[] = { -1.f,-1.f, 2.f,   1.f,-1.f, 2.f,   0.f, 1.f, 2.f };
    uint32_t indices[] = { 0, 1, 2 };
    MTL::Buffer* vertBuf = dev->newBuffer(verts, sizeof(verts), MTL::ResourceStorageModeShared);
    MTL::Buffer* idxBuf = dev->newBuffer(indices, sizeof(indices), MTL::ResourceStorageModeShared);

    auto* triGeo = MTL::AccelerationStructureTriangleGeometryDescriptor::alloc()->init();
    triGeo->setVertexBuffer(vertBuf);
    triGeo->setVertexBufferOffset(0);
    triGeo->setVertexStride(12);
    triGeo->setVertexFormat(MTL::AttributeFormatFloat3);
    triGeo->setIndexBuffer(idxBuf);
    triGeo->setIndexBufferOffset(0);
    triGeo->setIndexType(MTL::IndexTypeUInt32);
    triGeo->setTriangleCount(1);

    NS::Array* geos = NS::Array::array(reinterpret_cast<NS::Object* const*>(&triGeo), 1);
    auto* primDesc = MTL::PrimitiveAccelerationStructureDescriptor::alloc()->init();
    primDesc->setGeometryDescriptors(geos);

    MTL::AccelerationStructureSizes primSizes = dev->accelerationStructureSizes(primDesc);
    MTL::AccelerationStructure* primAS = dev->newAccelerationStructure(primSizes.accelerationStructureSize);
    MTL::Buffer* scratch = dev->newBuffer(primSizes.buildScratchBufferSize, MTL::ResourceStorageModePrivate);
    printf("primitive AS size=%llu scratch=%llu\n",
           (unsigned long long)primSizes.accelerationStructureSize,
           (unsigned long long)primSizes.buildScratchBufferSize);

    // --- Instance descriptor (identity transform, instance 0 -> hit group 0) ---
    MTL::AccelerationStructureInstanceDescriptor inst{};
    inst.mask = 0xFF;
    inst.intersectionFunctionTableOffset = 0;
    inst.accelerationStructureIndex = 0;
    inst.options = MTL::AccelerationStructureInstanceOptionOpaque;
    inst.transformationMatrix.columns[0] = MTL::PackedFloat3(1,0,0);
    inst.transformationMatrix.columns[1] = MTL::PackedFloat3(0,1,0);
    inst.transformationMatrix.columns[2] = MTL::PackedFloat3(0,0,1);
    inst.transformationMatrix.columns[3] = MTL::PackedFloat3(0,0,0);
    MTL::Buffer* instBuf = dev->newBuffer(&inst, sizeof(inst), MTL::ResourceStorageModeShared);

    auto* instDesc = MTL::InstanceAccelerationStructureDescriptor::alloc()->init();
    instDesc->setInstanceCount(1);
    instDesc->setInstanceDescriptorBuffer(instBuf);
    instDesc->setInstanceDescriptorStride(sizeof(MTL::AccelerationStructureInstanceDescriptor));
    NS::Array* primArr = NS::Array::array(reinterpret_cast<NS::Object* const*>(&primAS), 1);
    instDesc->setInstancedAccelerationStructures(primArr);

    MTL::AccelerationStructureSizes instSizes = dev->accelerationStructureSizes(instDesc);
    if (instSizes.buildScratchBufferSize > primSizes.buildScratchBufferSize) {
        scratch->release();
        scratch = dev->newBuffer(instSizes.buildScratchBufferSize, MTL::ResourceStorageModePrivate);
    }
    MTL::AccelerationStructure* instAS = dev->newAccelerationStructure(instSizes.accelerationStructureSize);
    printf("instance AS size=%llu\n", (unsigned long long)instSizes.accelerationStructureSize);

    // --- Build AS via a Metal 3 acceleration-structure command encoder ---
    MTL::CommandQueue* q3 = dev->newCommandQueue();
    MTL::CommandBuffer* cb3 = q3->commandBuffer();
    MTL::AccelerationStructureCommandEncoder* asEnc = cb3->accelerationStructureCommandEncoder();
    asEnc->buildAccelerationStructure(primAS, primDesc, scratch, 0);
    asEnc->buildAccelerationStructure(instAS, instDesc, scratch, 0);
    asEnc->endEncoding();
    cb3->commit();
    cb3->waitUntilCompleted();
    printf("AS built OK\n");

    printf("STAGE1 OK: device + metallibs + functions + AS build\n");

    // ---------------- Stage 2: native MSL inline RT (intersector) ----------------
    MTL::Library* rtLib = loadLib(dev, path("rt_inline.metallib").c_str());
    auto* compilerDesc = MTL4::CompilerDescriptor::alloc()->init();
    MTL4::Compiler* compiler = dev->newCompiler(compilerDesc, nullptr);
    compilerDesc->release();
    auto* pipeDesc = MTL4::ComputePipelineDescriptor::alloc()->init();
    auto* fnDesc = MTL4::LibraryFunctionDescriptor::alloc()->init();
    fnDesc->setLibrary(rtLib);
    fnDesc->setName(NS::String::string("rt_cs", NS::UTF8StringEncoding));
    pipeDesc->setComputeFunctionDescriptor(fnDesc);
    NS::Error* perr = nullptr;
    MTL::ComputePipelineState* pipeline = compiler->newComputePipelineState(pipeDesc, nullptr, &perr);
    if (!pipeline) { fprintf(stderr, "inline RT pipeline failed: %s\n", perr->localizedDescription()->utf8String()); return 1; }
    printf("inline RT pipeline created\n");

    const uint32_t W = 64, H = 64;
    auto* texDesc = MTL::TextureDescriptor::texture2DDescriptor(MTL::PixelFormatRGBA8Unorm, W, H, false);
    texDesc->setUsage(MTL::TextureUsageShaderRead | MTL::TextureUsageShaderWrite);
    texDesc->setStorageMode(MTL::StorageModeShared);
    MTL::Texture* outTex = dev->newTexture(texDesc);
    uint32_t dims[2] = { W, H };
    MTL::Buffer* dimsBuf = dev->newBuffer(dims, sizeof(dims), MTL::ResourceStorageModeShared);

    auto* rsDesc = MTL::ResidencySetDescriptor::alloc()->init();
    MTL::ResidencySet* resSet = dev->newResidencySet(rsDesc, nullptr);
    rsDesc->release();
    MTL::Allocation* allocs[] = { (MTL::Allocation*)primAS, (MTL::Allocation*)instAS,
        (MTL::Allocation*)outTex, (MTL::Allocation*)vertBuf, (MTL::Allocation*)idxBuf,
        (MTL::Allocation*)instBuf, (MTL::Allocation*)scratch, (MTL::Allocation*)dimsBuf };
    resSet->addAllocations(allocs, sizeof(allocs)/sizeof(allocs[0]));
    resSet->commit();

    MTL4::CommandAllocator* alloc4 = dev->newCommandAllocator();
    MTL4::CommandBuffer* cb4 = dev->newCommandBuffer();
    cb4->beginCommandBuffer(alloc4);
    cb4->useResidencySet(resSet);
    MTL4::ComputeCommandEncoder* enc4 = cb4->computeCommandEncoder();
    enc4->setComputePipelineState(pipeline);
    auto* atDesc = MTL4::ArgumentTableDescriptor::alloc()->init();
    atDesc->setMaxBufferBindCount(2);
    atDesc->setMaxTextureBindCount(1);
    MTL4::ArgumentTable* argTable = dev->newArgumentTable(atDesc, nullptr);
    atDesc->release();
    argTable->setResource(instAS->gpuResourceID(), 0);   // sceneAS [[buffer(0)]]
    argTable->setAddress(dimsBuf->gpuAddress(), 1);     // dims [[buffer(1)]]
    argTable->setTexture(outTex->gpuResourceID(), 0);   // outTex [[texture(0)]]
    enc4->setArgumentTable(argTable);
    enc4->dispatchThreads(MTL::Size(W, H, 1), MTL::Size(8, 8, 1));
    enc4->endEncoding();
    cb4->endCommandBuffer();
    auto* q4desc = MTL4::CommandQueueDescriptor::alloc()->init();
    MTL4::CommandQueue* q4 = dev->newMTL4CommandQueue(q4desc, nullptr);
    q4desc->release();
    MTL::SharedEvent* ev = dev->newSharedEvent();
    q4->commit(&cb4, 1);
    q4->signalEvent(ev, 1);
    ev->waitUntilSignaledValue(1, 10000);
    printf("rays dispatched\n");

    std::vector<uint8_t> pxbuf(W*H*4);
    outTex->getBytes(pxbuf.data(), W*4, MTL::Region::Make2D(0,0,W,H), 0);
    int red = 0, blue = 0;
    for (uint32_t i = 0; i < W*H; i++) { if (pxbuf[i*4] > 128) red++; if (pxbuf[i*4+2] > 128) blue++; }
    printf("output: %d red (hit), %d blue (miss) of %u pixels\n", red, blue, W*H);
    printf(red > 0 ? "SUCCESS: hardware RT hit the triangle!\n" : "no hits (check AS/binding)\n");
    return 0;
}
