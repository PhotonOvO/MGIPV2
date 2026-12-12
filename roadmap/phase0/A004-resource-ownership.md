# A004 — GPU 资源所有权清单（静态审计）

> 下文保留基底审计。当前设备所有权、显示路径和 Runtime/Pass 检查见 [Phase 1](../phase1/README.md)。

范围：`render/RenderDevice.{h,cpp}`、`render/GPUDrivenRenderer.{h,cpp}`、`render/SceneResources.{h,cpp}`、
`render/FrameScheduler.*`、`render/UploadManager.*`、`render/TransientAllocator.*`。
结论全部来自源码结构，**运行时创建/销毁顺序尚未用 GPU 证据验证**。

## 1. RenderDevice（当前实际仍是"设备 + 运行环境 + 管线资源"三合一）

| 分组 | 位置 | 内容 | 迁移目标 |
| --- | --- | --- | --- |
| `DeviceLifetimeResources` | `RenderDevice.h` | `rhi::Device`、`rhiStagingBuffers`、`staticBufferUploadPolicy`、`sceneLinearSamplerHandle`、`gbufferLinearSamplerHandle`、`vertexBuffer`、`pointsBuffer`、IBL 环境元数据、`gpuCullingArgumentTables`、`shadowCullingArgumentTables`、6 组 `ArgumentLayoutHandle`、`PrebuiltPipelineVariants` | Device/Queue/提交 → GPURuntime；ArgumentLayout/PSO → 对应模块 |
| `SwapchainDependentResources` | `RenderDevice.h` | `rhi::Swapchain`、`SceneResources sceneResources`、窗口/视口 extent、swapchain 格式、`imageStates`、acquire/render 提交点、vSync | Surface/Swapchain → Presentation（A107）；`SceneResources` → 各渲染模块（A201/A303…） |
| `PerFrameResources` | `RenderDevice.h` | `activeCommandBuffer`、`FrameScheduler`、`frameUserData[]`（`TransientAllocator`、若干 ArgumentTable、lighting/light-culling/GPU-culling/shadow-culling 缓冲、MDI draw data、staging readback 缓冲、CPU 侧 scratch vector） | FrameSlot/CommandAllocator/TransientAllocator → GPURuntime（A102/A106）；culling/light 缓冲 → Visibility/Lighting 模块（A301/A305） |
| Pass GPU profile | `RenderDevice.cpp` `m_passGpuProfile` | timestamp query、每 pass CPU/GPU 时长 | GPURuntime profiling hooks（A411） |
| CSM / IBL / DDGI | `m_csmShadowResources`、`m_iblResources`、`m_ddgi...` | 见成员表 | Shadow / Lighting / Radiance Cache 模块（A304/A305/A309） |
| ImGui | `ImGuiRhiRenderer`（`RenderDevice.h` 直接 include） | UI GPU 资源、viewport 纹理注册表 | ImGuiRhiRenderer 独立 target（A110/A608） |

`RenderDevice::init(void* window, rhi::Surface&, bool)` 直接接受平台窗口句柄 ⇒ GPURuntime 与
窗口系统仍是耦合的（A101/A107 的边界）。

## 2. GPUDrivenRenderer（管线资源与算法状态的集中点）

统计（`render/GPUDrivenRenderer.h` 成员声明）：

| 资源种类 | 数量 | 归属模块（目标） |
| --- | --- | --- |
| `PipelineHandle` | 25 | 各模块（A315） |
| `rhi::BufferHandle` | 24 (+9 `std::array`) | Visibility/Geometry/Shadow/RT |
| `rhi::TextureHandle` | 21 | Surface(GBuffer/HDR/velocity)/Bloom/Shadow Atlas/RT Signal |
| `rhi::TextureViewHandle` | 22 | 同上 |
| `rhi::ArgumentLayoutHandle` | 20 (+2 array) | 各模块 descriptor 契约（A316） |
| `rhi::ArgumentTableHandle` | 13 (+11 vector, 2 array) | 每帧/每次执行绑定（A316） |
| `rhi::SamplerHandle` | 5 | Material/Surface |
| `rhi::SubmissionToken` | 5 | 证明 Retirement 逻辑已分散在 renderer 内部（A104） |

已拆分出的子对象（说明"模块化"已经开始，但不是按路线图边界）：

| 成员 | 当前职责 | 路线图归属 |
| --- | --- | --- |
| `PassExecutor m_passExecutor` | pass 顺序、依赖、barrier | A401–A406 |
| `GPUSceneRegistry m_sceneRegistry` | dense instance 存储、generation handle、dirty range | A204/A205 |
| `HiZDepthPyramid m_hiZDepthPyramid` | Hi-Z 链 | A301 |
| `GPUDrivenLightResources m_lightResources` | clustered light culling 缓冲 | A305 |
| `GPUMeshletBuffer m_meshletBuffer` | meshlet 数据 | A302 |
| `AccelerationStructureManager m_asManager` | BLAS/TLAS、ResidencySet | A307 |
| `GPUGeometryMaterialDB m_geometryMaterialDB` | RT 几何/材质数据库 | A208/A307 |
| `FlaxDDGIResources` / `GlobalSurfaceAtlasPass` / `SurfaceAtlasRasterPass` | DDGI + SDF atlas | A309 |
| `TemporalSurfaceHistory` / `SignalReconstruction` | 历史与重建信号 | A310/A318 |
| `RadianceCache` / `RayScheduler` / `StochasticDirectLightFeature` | Hybrid RT 子系统 | A308/A309 |
| `IBLResources m_iblResources` | IBL | A305 |
| 24 个 `std::unique_ptr<XxxPass>` | pass 实例 | A301–A312 |

关键问题：这些子对象**仍然只由 GPUDrivenRenderer 拥有和调度**，pass 通过 `GPUDrivenRenderer*`
反查其方法（62 个 pass 文件引用 `GPUDrivenRenderer`）。所有权未迁移 ⇒ A313/A317 的核心工作量。

## 3. SceneResources（固定 Deferred/PostProcess 布局）

| 资源 | 说明 |
| --- | --- |
| `colorImages`（`kPackedGBufferTargetCount=3`） | GBuffer 0/1/2，按 `size * renderScale` 创建 |
| `depthImage` + `depthView` | 场景深度 |
| `outputTextureImage`（bgra8Unorm） | PBR 最终色 |
| `sceneColorHdrImage`（rgba16Sfloat） | HDR 场景色 |
| `bloomMask*`：half/quarter/eighth/sixteenth/thirtySecond + 3 级 upsample + `bloomOutput` | 固定 Bloom 金字塔 |
| `colorGradingLutImage`（32³ rgba8） | LUT |
| `velocityImage`（rg16Sfloat） | 运动矢量 |
| `sceneColorHistoryImages[2]` | TAA 历史 ping-pong |
| `shadowMapImage`（2048²） | 旧 shadow map |
| `depthPyramidImage` + `depthPyramidMipViews` | Hi-Z 副本 |

全部在 `SceneResources::init/update/deinit` 中创建/重建/销毁，由 `SwapchainDependentResources`
持有 ⇒ 与 swapchain 生命周期、窗口尺寸、固定管线布局绑定。对应 A201（拆分 SceneView 与
Surface/Post/Temporal）与 A317（模块自管 resize）。

**该重建设置会丢弃全部历史内容**（`create()/destroy()`），因此 resize 后 TAA/Hi-Z/DDGI 必须
显式重置；当前代码没有集中的 content-validity 标记（A406）。

## 4. 执行与退休基础设施（已存在，可复用）

| 组件 | 位置 | 现状 |
| --- | --- | --- |
| `FrameScheduler` | `render/FrameScheduler.*` | N 个 `FrameSlot{allocator, commandBuffer, submission}`；`beginFrame` 等待该 slot 的 token 后 `allocator->reset(token)` 并 `device.collectGarbage()` |
| `UploadManager` | `render/UploadManager.*` | graphics + transfer 两个 Channel，各自 slot 环形；每 slot 一个 staging buffer |
| `TransientAllocator` | `render/TransientAllocator.*` | 单 buffer 线性 ring + `markLogicalRelease(timeline)`；`lifetimeTier=PerFrame` |
| RHI 侧 | `rhi/RHIResourceLifetime.h` | `SubmissionToken`、`ResourceLifetimeTier`、`RetirementPolicy`、`collectGarbage()` |

结论：路线图 A103/A104/A105/A106 **不需要新写二次封装**，需要的是把它们的拥有权从
`RenderDevice`/`GPUDrivenRenderer` 挪到 GPURuntime 并去掉与 swapchain、pass 列表的隐式耦合。

## 5. 待消除的隐式耦合 / 风险

1. `RenderDevice::init(void* window, ...)` 需要平台窗口 ⇒ 无窗口 GPU workload 不可达。
2. `RenderDevice.h` 直接 include `ImGuiRhiRenderer.h`、`SceneResources.h`、`CSMShadowResources.h`、
   `rt/intro/IntroHybridPipeline.h` ⇒ 设备层依赖算法与 UI。
3. `FrameSlotReadyCallback` 把 GBuffer/CSM/DDGI 级别的每帧提交塞进 `renderWithPassExecutor`
   回调（`render/GPUDrivenRenderer.cpp` 中的实现），属于管线策略进设备层（A108/A505–A507）。
4. `SceneResources` 的 resize = 全量销毁重建，但 `imageStates`/历史资源没有统一的
   "提交后才发布" 标记（A318/A406）。
5. `GPUDrivenRenderer` 内部出现 5 个 `rhi::SubmissionToken`、多个 `std::vector<...FrameResources>`
   ⇒ 退休逻辑分散，与 `FrameScheduler` 的重叠范围未审计完（A104 需逐处核对）。

## 6. 未验证

- 以上为静态结构。资源创建/销毁时序、跨帧复用、resize 期间的使用中访问都**没有** GPU 证据。
- `resources/` submodule 未初始化，无法跑运行期用例，所以本清单不能替代 L3/L4 验证。
