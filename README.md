# Modern GPU Interface Architecture

See [renderer selection and migration status](roadmap/slices/A505-A512.md) for desktop, Android and headless entry points, capability checks and outstanding platform gates.

See [application and runtime scene migration](roadmap/slices/A601-A613.md) for import, frame ownership, debug exports, reload and deferred regression coverage.

A modern, low-level Rendering Hardware Interface designed for **Vulkan 1.3+**, **DirectX 12**, and **Metal 4**.

This RHI is built around modern GPU execution models instead of mirroring a single native graphics API.  
Its core design focuses on explicit resource lifetime, GPU-driven rendering, reusable command recording, argument-table based resource binding, and pass-level synchronization.

---

For offscreen workloads set `DeviceCreateInfo::enablePresentation` to `false` before device initialization. Vulkan then skips SDL video queries and surface/swapchain extensions. Windowed sessions keep the default `true`, including hidden windows and `--no-ui` runs. Validation layers are configured independently.

To run the standalone regressions without the editor test suite, configure with `-DDEMO_RUNTIME_REGRESSION_TESTS=ON -DBUILD_TESTING=OFF`, build `runtime_regression_tests`, then run `ctest --test-dir <build> -LE vulkan` followed by `ctest --test-dir <build> -L vulkan` on a Vulkan machine.

## 1. Core Objects

The RHI is organized around a small set of explicit objects.

```cpp
Device
Queue
CommandAllocator
CommandBuffer
RenderEncoder
ComputeEncoder

Buffer
Texture
TextureView
TextureViewPool
Sampler

ArgumentTable
Pipeline
ResidencySet
QueryPool
Timeline
```

### Device

`Device` owns resource creation, backend capability queries, pipeline creation, memory allocation, and argument table management.

```cpp
class Device {
public:
    BufferHandle createBuffer(const BufferDesc&);
    TextureHandle createTexture(const TextureDesc&);
    TextureViewHandle createTextureView(TextureViewPoolHandle,
                                        TextureHandle,
                                        const TextureViewDesc&);
    SamplerHandle createSampler(const SamplerDesc&);

    ArgumentTableHandle createArgumentTable(const ArgumentTableDesc&);
    void updateArgumentTable(ArgumentTableHandle,
                             Span<const ArgumentWrite>);

    PipelineHandle createGraphicsPipeline(const GraphicsPipelineDesc&);
    PipelineHandle createComputePipeline(const ComputePipelineDesc&);
    PipelineHandle createMeshPipeline(const MeshPipelineDesc&);

    GpuPtr getBufferGpuAddress(BufferHandle);
    GpuResourceId getTextureViewGpuId(TextureViewHandle);

    DeviceCapabilities capabilities() const;
};
```

### Queue

`Queue` submits one or more command buffers.

```cpp
class Queue {
public:
    void useResidencySet(ResidencySetHandle);

    void submit(Span<const CommandBufferHandle>,
                const SubmitInfo& = {});
};
```

The queue model maps naturally to modern explicit APIs:

| RHI | Vulkan | DirectX 12 | Metal 4 |
|---|---|---|---|
| Queue | `VkQueue` | `ID3D12CommandQueue` | `MTL4CommandQueue` |
| Submit multiple command buffers | `vkQueueSubmit2` | `ExecuteCommandLists` | Group commit |

### CommandAllocator and CommandBuffer

Command recording is transient, but command buffer objects can be reused.

```cpp
class CommandAllocator {
public:
    void reset();
};

class CommandBuffer {
public:
    void begin(CommandAllocatorHandle);
    void end();

    void useResidencySet(ResidencySetHandle);

    RenderEncoder beginRenderPass(const RenderPassDesc&);
    ComputeEncoder beginComputePass(const ComputePassDesc& = {});

    void barrier(StageFlags producer,
                 StageFlags consumer,
                 HazardFlags hazards);

    void resourceBarrier(Span<const TextureBarrier>,
                         Span<const BufferBarrier>);
};
```

The intended model is:

```text
Reusable CommandBuffer object
+ Per-frame CommandAllocator
+ Transient command contents
```

This maps well to:

| RHI | Vulkan | DirectX 12 | Metal 4 |
|---|---|---|---|
| CommandAllocator | Command pool / frame pool | `ID3D12CommandAllocator` | `MTL4CommandAllocator` |
| CommandBuffer | `VkCommandBuffer` | `ID3D12GraphicsCommandList` | `MTL4CommandBuffer` |

---

## 2. Abstraction Model

The RHI is not a wrapper around Vulkan, DirectX 12, or Metal.

Instead, it exposes a small set of modern GPU primitives:

```text
Stable typed handles
GPU buffer addresses
Argument tables
Texture view pools
Reusable command buffers
Render / compute encoders
Explicit stage barriers
Backend capability tiers
```

### Handles

All public resources are referenced by typed handles.

```cpp
template <typename Tag>
struct Handle {
    uint32_t index;
    uint32_t generation;
};

using BufferHandle          = Handle<BufferTag>;
using TextureHandle         = Handle<TextureTag>;
using TextureViewHandle     = Handle<TextureViewTag>;
using TextureViewPoolHandle = Handle<TextureViewPoolTag>;
using SamplerHandle         = Handle<SamplerTag>;
using PipelineHandle        = Handle<PipelineTag>;
using ArgumentTableHandle   = Handle<ArgumentTableTag>;
using ResidencySetHandle    = Handle<ResidencySetTag>;
```

Handles are stable logical references.  
They are not native API objects.

A buffer handle may keep the same logical identity while its backend allocation is updated.  
This is useful for per-frame resources such as:

- Culling indirect command buffers.
- Draw count buffers.
- Shadow culling buffers.
- Meshlet index buffers.
- Transient GPU memory.

### Hot / Cold Resource Data

Resource pools should split hot and cold data.

```cpp
struct BufferHot {
    BackendBufferHandle native;
    uint64_t gpuAddress;
    uint32_t descriptorIndex;
    uint32_t flags;
};

struct BufferCold {
    BufferDesc desc;
    MemoryAllocation allocation;
    void* mappedPtr;
    DebugName debugName;
};
```

Hot data is used by command recording.  
Cold data is used by debugging, destruction, validation, and resource inspection.

This keeps the hot command path compact and cache-friendly.

### GPU Pointer

The RHI exposes GPU buffer addresses through `GpuPtr`.

```cpp
struct GpuPtr {
    uint64_t value;
};
```

`GpuPtr` represents GPU-addressable **buffer memory**.

It does not represent:

- Textures.
- Samplers.
- Acceleration structures.
- Arbitrary native API objects.

Texture and sampler references are represented through descriptor indices, argument table entries, or backend-specific GPU resource IDs.

---

## 3. Resource Binding

The RHI uses an **ArgumentTable-first** binding model.

Argument tables store resource bindings such as buffers, texture views, and samplers.  
Encoders bind argument tables instead of binding individual native resources directly.

### RenderEncoder Binding

```cpp
class RenderEncoder {
public:
    void setPipeline(PipelineHandle);

    void setArgumentTable(ShaderStage stages,
                          uint32_t slot,
                          ArgumentTableHandle table);

    void setRootConstants(ShaderStage stages,
                          uint32_t slot,
                          const void* data,
                          uint32_t size);

    void setRootPointer(ShaderStage stages,
                        uint32_t slot,
                        GpuPtr ptr);
};
```

`RenderEncoder` keeps `ShaderStage` because graphics and mesh pipelines may contain multiple stages.

Examples:

- Vertex
- Fragment / Pixel
- Mesh
- Task / Amplification

### ComputeEncoder Binding

```cpp
class ComputeEncoder {
public:
    void setPipeline(PipelineHandle);

    void setArgumentTable(uint32_t slot,
                          ArgumentTableHandle table);

    void setRootConstants(uint32_t slot,
                          const void* data,
                          uint32_t size);

    void setRootPointer(uint32_t slot,
                        GpuPtr ptr);
};
```

`ComputeEncoder` does not need a `ShaderStage` parameter because compute visibility is implicit.

### Argument Writes

```cpp
enum class ArgumentType {
    uniformBuffer,
    storageBuffer,
    sampledTexture,
    storageTexture,
    sampler,
    accelerationStructure,
    indirectCommandBuffer,
};

struct ArgumentWrite {
    uint32_t binding;
    uint32_t arrayElement;
    ArgumentType type;

    BufferHandle buffer;
    TextureViewHandle textureView;
    SamplerHandle sampler;

    uint64_t offset;
    uint64_t size;
};
```

Argument writes accept RHI handles, not native descriptors.

### Frequency-based Binding Layout

A typical renderer may organize argument tables by update frequency:

| Slot | Purpose |
|---|---|
| 0 | Pass globals |
| 1 | Material resources |
| 2 | Shader / pass specific resources |
| 3 | Dynamic draw data / root pointer |

This keeps low-frequency resource binding out of the draw loop.

### Backend Mapping

| RHI Concept | Vulkan 1.3+ | DirectX 12 | Metal 4 |
|---|---|---|---|
| ArgumentTable | Descriptor set / descriptor buffer range | Root descriptor table / descriptor heap range | `MTL4ArgumentTable` |
| Buffer GPU address | Buffer Device Address | GPU Virtual Address | `MTLBuffer.gpuAddress` |
| Texture view ID | Descriptor index / image view | SRV / UAV descriptor index | `MTLResourceID` |
| TextureViewPool | Descriptor buffer range | Descriptor heap range | `MTLTextureViewPool` |

---

## 4. Command Recording

The public RHI exposes two encoder types:

```text
RenderEncoder
ComputeEncoder
```

There is no public `CopyEncoder`.

Copy, transfer, fill, indirect preparation, and acceleration-structure build operations are modeled as compute/transfer workloads under `ComputeEncoder`.

```cpp
class ComputeEncoder {
public:
    void dispatch(const DispatchDesc&);
    void dispatchIndirect(const DispatchIndirectDesc&);

    void copyBuffer(const CopyBufferDesc&);
    void copyBufferToTexture(const CopyBufferToTextureDesc&);
    void copyTextureToBuffer(const CopyTextureToBufferDesc&);
    void copyTexture(const CopyTextureDesc&);
    void fillBuffer(const FillBufferDesc&);

    // Future optional path.
    void buildAccelerationStructure(const BuildAccelerationStructureDesc&);
};
```

The public API treats copy as a workload category, not as a separate encoder type.

Backend implementations are free to route these commands internally:

| RHI Operation | Vulkan | DirectX 12 | Metal 4 |
|---|---|---|---|
| Dispatch | Compute / graphics queue | Compute / direct command list | Compute encoder |
| Buffer copy | Transfer / graphics queue | Copy / direct queue | Compute encoder copy command |
| Buffer to texture | Transfer command | `CopyTextureRegion` | Compute encoder copy command |
| Texture to texture | Copy / blit command | `CopyTextureRegion` | Compute encoder copy command |
| Acceleration structure build | AS build command | Raytracing AS build | Compute encoder AS path |

A `ComputeEncoder` does not necessarily mean the backend must use a hardware compute queue.  
Queue selection is a backend policy.

---

## 5. Resource and Memory Model

The RHI distinguishes between stable logical resources and changing backend allocations.

### Long-lived Resources

Examples:

- Mesh vertex buffers.
- Mesh index buffers.
- Persistent material buffers.
- Static textures.
- Pipeline resources.

These are created once and kept alive for a long time.

```cpp
struct MeshRecord {
    BufferHandle vertexBuffer;
    BufferHandle indexBuffer;
    uint64_t vertexOffset;
    uint64_t indexOffset;
    uint32_t indexCount;
};
```

### Per-frame Resources

Examples:

- GPU culling indirect command buffers.
- Draw count buffers.
- Shadow culling buffers.
- Meshlet index buffers.
- Frame transient buffers.

Per-frame resources use stable handles per frame slot.  
When the backend buffer is rebuilt or rotated, the resource record is updated without changing the handle.

```cpp
struct BufferBackingUpdate {
    BackendBufferHandle native;
    MemoryAllocation allocation;
    uint64_t gpuAddress;
    uint64_t size;
    BufferUsageFlags usage;
    void* mappedPtr;
};

void updateBuffer(BufferHandle handle,
                  const BufferBackingUpdate& update);
```

Recommended rule:

```text
BufferHandle generation changes only when the logical buffer is destroyed.
Backing version changes when the native allocation changes.
```

This avoids handle churn in high-frequency per-frame paths.

### Transient Allocations

Transient allocations return a stable buffer handle plus an offset and GPU pointer.

```cpp
struct TransientGpuAllocation {
    BufferHandle buffer;
    uint64_t offset;
    uint64_t size;
    void* cpu;
    GpuPtr gpu;
};
```

A transient ring buffer should not create a new handle for every allocation.

Instead:

```text
Stable BufferHandle
+ Changing offset
+ GpuPtr for shader access
```

---

## 6. Synchronization

The RHI does not perform automatic per-draw resource state tracking.

Synchronization is explicit and pass-oriented.

### Stage Barrier

```cpp
cmd.barrier(StageFlags::compute,
            StageFlags::fragmentShader,
            HazardFlags::bufferWrites);
```

Stage barriers express producer / consumer relationships between pipeline stages.

They are the primary synchronization primitive for:

- GPU-driven workloads.
- Bindless resource access.
- Indirect argument generation.
- Compute-to-render dependencies.
- Pass-level hazards.

Example:

```cpp
// Compute culling writes indirect arguments.
// Graphics command input reads them later.
cmd.barrier(StageFlags::compute,
            StageFlags::commandInput,
            HazardFlags::drawArguments);
```

### Resource Barrier

Resource barriers are still available for special cases:

```cpp
cmd.resourceBarrier(textureBarriers, bufferBarriers);
```

They are used for:

- Texture layout transitions.
- Swapchain present transitions.
- Queue ownership transfers.
- Transient resource aliasing.
- Depth / stencil transitions.
- Debug validation.
- Backend-specific fallback paths.

Copy commands do not implicitly transition resources for future use.  
The caller or RenderGraph must emit the required barriers.

---

### Meshlet Capability

Meshlets drive cluster-level draws. `render/MeshletConverter.cpp` packs each mesh into clusters;
`SceneAssetBuilder::buildMeshlets` stores them per mesh, and the scene-transaction path rebuilds the
shared meshlet buffers when a generation is published. `GPUCullObject` is then filled from
`Meshlet::indexCount` / `indexOffset` (rebased to the shared index buffer), so `gpuCullingMain`
culls and draws one cluster at a time. On the reference scene this turns 393 object draws into
3749 cluster draws covering the same 262204 triangles.

Cluster culling and mesh LOD do not compose: the meshlet path builds its cull objects without LOD
ranges, so `lodLevelCount` stays zero there. Measured on the reference scene, cluster culling alone
already removes about 29% of visible triangles without a quality change, so combining the two is not
worth the per-level meshlet data it would require.

### Mesh LOD Capability

Mesh LOD chains are built at load time (`render/MeshLodBuilder.cpp`) into
`SceneAsset::MeshLodPayload`, and `SceneProjectionOptions::buildMeshlets` / `buildMeshLod` request
them. `SceneMeshData::derivedIndices` uploads the derived levels directly after each mesh's source
range in the shared index buffer, and `GPUSceneRegistry::packCullObject` rebases the asset-relative
level offsets to `firstIndex + indexCount + levelOffset`, so `GPUCullObject::lodLevels` addresses
real geometry.

`gpuCullingMain` selects the coarsest level whose projected screen error fits
`kLodPixelErrorThreshold` pixels, using view-space depth rather than Euclidean distance. Selection
starts at "no level chosen", not level 0, because `lodLevels[0]` is already a derived (coarser) level:
when even that exceeds the budget the source range is the correct answer. A switch leaves
`vertexOffset` and `firstInstance` untouched, since derived levels reuse the source vertex buffer and
the draw identity stays per object.

LOD applies to the object-level path. With the meshlet path active the cull objects carry no LOD
ranges, so selection is inactive there. `SceneAssetSerializer` does not persist the payloads.

## 7. Multi-backend Mapping

The RHI is designed around a common modern GPU model.

| Feature | Vulkan 1.3+ | DirectX 12 | Metal 4 |
|---|---|---|---|
| Command buffers | `VkCommandBuffer` | Command list | `MTL4CommandBuffer` |
| Command memory | Command pool | Command allocator | `MTL4CommandAllocator` |
| Graphics work | Dynamic rendering / render pass | Direct command list | `MTL4RenderCommandEncoder` |
| Compute / copy work | Compute / transfer commands | Compute / direct / copy queues | `MTL4ComputeCommandEncoder` |
| Binding model | Descriptor set / descriptor buffer | Descriptor heap / root table | `MTL4ArgumentTable` |
| Texture views | Image views / descriptor indices | SRV / UAV descriptors | `MTLTextureViewPool` |
| Synchronization | Synchronization2 | Enhanced barriers | Next-generation barriers |
| Residency | Manual policy / sparse | Residency management | Residency sets |
| GPU buffer address | Buffer Device Address | GPU Virtual Address | `MTLBuffer.gpuAddress` |

The public API does not expose native handles such as:

- `VkBuffer`
- `VkImage`
- `VkDescriptorSet`
- `ID3D12Resource`
- `ID3D12DescriptorHeap`
- `MTLResource`
- `MTLTexture`

Backend-specific APIs stay inside backend implementation files.

---

## Renderer DebugDraw

On desktop, check that `RendererCreateResult::scenePicking` is present and reports `editorOverlayAvailable()` before submitting editor overlay geometry.
Assign a span of `demo::DebugDrawCommand` from `render/DebugDraw.h` to
`RenderParams::debugDraw` and keep its storage alive through `render()`.
Submit it again on each frame that needs it. The renderer processes up to
`kMaxDebugDrawCommands` commands per frame.

A line uses two world-space endpoints and a world-space width. Build wire
shapes from line segments and solid shapes from triangles. Colors are
display-linear RGBA. `sceneOccluded` samples the scene depth, and
`alwaysVisible` composites over world geometry. Debug geometry is drawn on
the final scene color after post-processing, before presentation and ImGui.
The desktop Vulkan and Metal 4 paths share the overlay pass. Metal 4 loads
the offline metallib from the embedded shader catalog.

For an image smoke test, run the following command from the Demo build
directory. Use `--backend=metal` on macOS to test Metal 4. Repeat with
`MGIP_DEBUG_DRAW_SMOKE=1` and a different PNG path.
The enabled frame should include a magenta line and a green solid triangle.
A cyan test triangle sits behind scene geometry and should be occluded where
the scene covers it. A third run with `MGIP_DEBUG_DRAW_SMOKE=xray` forces
that same cyan triangle above scene geometry to verify the depth comparison.

```sh
./Demo --backend=vulkan --automation=csm-translate-stop --hidden-window \
  --no-ui --no-post --no-ddgi --auto-exit --dump-frame=control.png
```

`DebugDrawBatch` builds reusable per-frame command storage. Use the same style
for any primitive, with display-linear RGBA, world-unit stroke width (zero for
a hairline), and the depth mode.

```cpp
demo::DebugDrawBatch debug;
const glm::quat orientation{1, 0, 0, 0};
const demo::DebugDrawStyle contact{{1, 0.5f, 0, 1}, 0.02f,
                                   demo::DebugDrawDepth::sceneOccluded};
debug.box({0, 1, 0}, {0.5f, 1, 0.5f}, orientation, contact);
debug.capsule({2, 1, 0}, 1, 0.4f, orientation, contact,
              demo::DebugDrawFill::solid);
params.debugDraw = debug.commands();
renderer.render(params);
```

Box, sphere, capsule, cylinder, cone and circle support wire and solid
geometry. The batch also provides arrows, rays, lines and polylines, indexed
double-sided triangle meshes, points, crosshairs, coordinate axes, grids and
view frusta. `DebugDrawView` provides an anchor visibility query and projects
world-anchored bitmap labels with pixel size, offset and optional shadow.
Labels support Latin letters (displayed uppercase), digits and basic
punctuation. Clear the batch before repopulating it, and use separate batches
for concurrent producers. Commands within a shape share the same style and
a shape exceeding the remaining batch budget is skipped in full.

Set `MGIP_DEBUG_DRAW_SMOKE=shapes` for the geometry and label gallery.
`MGIP_DEBUG_DRAW_SMOKE=shapes-xray` changes the depth mode of the distant
test box so it can be compared against the scene-occluded result.

## Windows 无人值守 worker

- 启动入口是 `tools/agent/run_windows.cmd`；它进入 VS 2022 x64 开发者环境，固定 `MGIP_DEPENDENCY_CACHE` 和 `MGIP_RESOURCES`，并把全部参数转发给 `tools.agent.orchestrator`。
- worker 策略为 `validation/policies/windows.json`，其中只包含可在此 worker 上运行的检查；因此 `validation/policies/local.json` 中的 macOS Metal smoke/image 与 Windows Vulkan smoke 条目保持阻塞，而不是静默通过。
- 每个任务都先运行 `build.project`，因为 orchestrator 会将其前置。
- `test.runtime.regression` 构建由 `DEMO_RUNTIME_REGRESSION_TESTS` 控制的八个 `tests/render/sm01_*` 可执行文件，并以检查输出内的工作目录运行它们，以保持 checkout 干净。
- `image.bound.vulkan` 将隐藏窗口的 Sponza 第 39 帧捕获绑定到同一 attempt 已封存的 `build.project`，按固定哈希从 `MGIP_RESOURCES` 暂存 profile 资产，并要求与策略中由 SHA-256 固定的已批准参考 PNG 零容忍匹配。
- 此 worker 上当前批准的参考记录的画面右区为黑色且内容发生剪切，因此该检查能发现渲染变化，但在 dump 缺陷修复并替换参考之前并不证明图像正确。
- 三种失败不能互相抵扣：绿色里程碑需要每个列出的检查通过，而 FAILED 里程碑是终态，需要新的状态目录。
