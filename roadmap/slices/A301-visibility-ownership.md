# A301 剩余部分：Visibility 资源所有权迁移（A317）

状态：**M02-101–M02-106 已执行**（每帧 bundle、会话级 pipeline、回读快照/可见列表、bootstrap
ring 状态机、Hi-Z→culling 绑定发布权、culling 访问器收敛、生命周期计数，行为不变）。**A301 完成**。M02-001–006 只把**消费方**显式化了（`render/VisibilityFrame.h`，
`GPUDrivenCullingPass` 已无 renderer 指针）。本文件描述把**所有权**从 `RenderDevice` 迁到
Visibility 模块的任务分解、生命周期规则与验收门，供下一步逐条授权执行。

## 1. 现在谁拥有什么（M02-101 之后，实测）

会话级状态已收进 `VisibilityResources`（`render/VisibilityResources.h`，
`RenderDevice::m_visibilityResources`）：culling pipeline（`cullingPipeline`），创建/销毁随设备，
不参与任何帧提交。

每帧状态已收进 `VisibilityFrameResources`（同一头文件，每帧槽一个实例，成员名
`RenderDevice::PerFrameResources::FrameUserData::visibility`）：

| 状态 | 成员 | 数量 |
| --- | --- | --- |
| 设备本地输出 | `indirectBuffer` / `drawCountBuffer` / `statsBuffer` / `resultBuffer` | 4 × ring |
| CPU 回读 staging | `statsStaging` / `drawCountStaging` / `resultStaging` | 3 × ring |
| RHI 镜像 | `indirectBufferRHI` / `drawCountBufferRHI` / `statsBufferRHI` / `resultBufferRHI` | 4 × ring |

仍留在 `RenderDevice`（后续任务项）：

| 状态 | 位置 | 数量 |
| --- | --- | --- |
| 每帧 culling **输入** buffer | `frameUserData[i].gpuCullingObjectBuffer` / `gpuCullingUniformBuffer`（+ 各自的 RHI 镜像与 external 变体） | 2 × ring |
| 共享 scene dynamic bind group | `frameUserData[i].sceneArgumentTable`（`ArgumentSlot::drawDynamic`，非 visibility 私有） | 1 × ring |
| （已迁移 M02-104）bootstrap ring 状态 | `VisibilityBootstrapRing`（`sorted` / `raw` 两组每槽状态 + 生成版本校验），`GPUDrivenRenderer` 只决定何时 record/invalidate | — |
| （已迁移 M02-103）stats 回读快照与可见列表 | `VisibilityResources::stats / drawCounts / valid / readFailures / overlayObjects`，每帧 `VisibilityFrameResources::results` | — |


公开访问器 20+ 个（`getGPUCulling*`、`getPreviousGPUCulling*`、`get*Address`），
`GPUDrivenRenderer::publishVisibilityFrame()` 每帧把它们复制进 `VisibilityFrameData`。

## 2. 目标形态

```
render/VisibilityModule.h/.cpp          // 或 render/visibility/VisibilityResources.{h,cpp}
  class VisibilityResources {
    init(Device&, ringDepth, desc)      // pipeline + 每帧 buffer/staging/argument table
    beginFrame(FrameContext&, ringIndex) // 该槽已退役 → 刷新回读元数据
    frame(ringIndex) -> const VisibilityFrameData&
    retire(SubmissionToken)              // 只以真实 token 释放
    shutdown()
    diagnostics() -> counters            // allocation/reuse/retirement 计数
  };
```

- `GPUDrivenRenderer::render()` 不再填 `VisibilityFrameData`，改为把模块返回的引用放进
  `PassContext::visibility`（`RenderDevice` 只做转发，和 `m_rtSchedule` 一样）。
- `GPUDrivenCullingPass` 的构造点改为持有 `VisibilityResources*`（或继续只吃
  `VisibilityFrameData`，由模块负责发布），**不**新增对 `RenderDevice` 的依赖。
- `RenderDevice::getGPUCulling*` 全部删除；剩余使用者（GBuffer/DepthPrepass/Velocity/
  ShadowAtlas/overlay）改走模块。

## 3. 生命周期与同步规则（不得放宽）

1. 每个 ring 槽的 buffer/staging/pipeline 只有在**该槽上次提交的 `SubmissionToken` 完成**后才可
   reset/覆写；沿用 `FrameScheduler::beginFrame()` 的等待点，不新增 `waitIdle`。
2. 回读（stats/result/draw-count）只在槽退役后由 `beginFrame` 消费一次，消费后清零
   “已消费”标记；`abandonFrame` 不推进回读状态。
3. culling argument table 内容在 GPU 仍可能读取时不得原地改写；需要更新时走版本化或复用同一
   frame slot（同一槽只有一次提交在飞）。
4. resize 时模块自行重建（`Device` 已 idle），重建前后必须重写 `PassContext` 里的句柄，
   不允许 `PassExecutor` 保留旧 view。
5. `shutdown` 前必须 drain 两个 ring；不得只销毁 CPU 侧句柄。

## 4. 任务分解（每项应独立可构建、可像素验证）

| ID | 内容 | 预计 diff | 验收 |
| --- | --- | --- | --- |
| M02-101 | 新增 `VisibilityFrameResources`（`render/VisibilityResources.h`）：**4 个设备本地 buffer**（indirect / draw-count / stats / result）+ **3 个 gpuToCpu staging** + **4 个 RHI 镜像**收进每帧槽一个实例，`RenderDevice::FrameUserData` 用单个成员持有，访问器转发（行为不变）。**culling 描述的 bind group 不在其中**：`FrameUserData::sceneArgumentTable` 是共享的 scene dynamic bind group（`ArgumentSlot::drawDynamic`，scene bindless-info UBO），属场景绑定层，归到 visibility 名下会误导所有权。`tools/test_gpu_driven_core_contract.py` 的成员路径同步更新 | 已执行（约 80 处机械改名） | 构建、`architecture.rhi`、`contract.gpu`、`contract.rt`、`architecture.pass_boundary`、帧 39 hash 不变、`GPUHarness`、`legacy.py` 全部 PASS |
| M02-102 | **已执行**：新增会话级 `VisibilityResources`，`RenderDevice::m_gpuCullingPipeline` 移除并改为 `m_visibilityResources.cullingPipeline`（创建/销毁/访问器全部转发）。上一帧 bootstrap 状态经评估与回读结果同源，改由 M02-103 一起迁 | 约 10 处 | 同上 + `architecture.pass_boundary` |
| M02-103 | **已执行**：回读快照（stats/drawCounts/valid/readFailures）、overlay 可见列表与每帧可见 id 向量迁入 `VisibilityResources` / `VisibilityFrameResources`；`RenderDevice` 的四个 `m_lastGPUCulling*`/`m_stats*` 成员与 `gpuCullingResults` 删除，访问器转发。契约测试改为跟新成员路径 | 约 25 处 | 同上 + `GPUHarness` |
| M02-104 | **已执行**：bootstrap 状态机（sorted/raw 两组每槽状态 + scene topology 版本校验 + `invalidate*`/`record*`/`previous*`）迁入 `VisibilityBootstrapRing`，`GPUDrivenRenderer` 的两个 vector 成员删除并改为委托。**语义保持的细节**：sorted 与 raw 的整环失效是两个独立方法（`invalidateAllSorted` / `invalidateAllRaw`），`getPreviousRawCullingBootstrap` 保留「raw ring 槽数必须等于当前帧环深度」的 resize 安全门（`rawSlots()`）。`getPreviousRawCullingBootstrap` 仍由渲染器解析 ring 句柄（模块边界见 M02-105） | 约 140 行 | 同上 |
| M02-105 | **已执行**：`GPUDrivenRenderer::executeDepthPyramidPass()` 删除，`GPUDrivenDepthPyramidPass` 自己生成 Hi-Z 并发布到 culling bind group。输入全部显式：`HiZDepthPyramid*`（构造注入）、`params.frameTargets` 的深度视图/extent、`context.executor->getDevice()`、`context.visibility->cullingArgumentTable`。绑定写入下沉为 `writeCullingDepthPyramidBinding()`（`render/VisibilityResources.h`，绑定索引 `kCullingDepthPyramidBinding`），`RenderDevice` 的同名 API 改为调用它；pass 不再需要 `bindTexture`（帧槽回调每帧已绑定）。`renderer_deref` 338→337 | 约 90 行 | 同上 + `architecture.pass_boundary` |
| M02-105 备注 | 该任务是**第一个在当前工作区（含并发 A302 改动）上验证**的提交：全目标构建 + harness 目标、第 39 帧 hash 不变、guard 337/337/30、contract 与单测全 PASS | — | 同上 |
| M02-106 | **已执行**：18 处 `m_renderer->getGPUCulling*` 全部收敛。归属划分：culling 的 pipeline / argument table / 每帧 ring buffer（native+RHI 镜像）/ 回读 staging / result 地址 / debug pipeline / 每槽 `cullingObjectCount` 由 `VisibilityFrameData` 提供；**scene 侧输入**（culling 输入 object buffer 地址、authority、overlay 对象、`usePersistentCullingObjects`）继续走并发会话已有的 `RenderParams::visibilityInputs`。间接命令 stride 属后端常量：`VisibilityFrameData::indirectCommandStride` 是**pass 唯一读取源**，`visibilityInputs` 的副本留给构造命令的算法，二者由同一个后端查询在同一帧填充（审查要求：pass 不得同时依赖两个来源，也不得为取 stride 去解引用可空的 `visibilityInputs`）。`visibility_getter` 18→**0**，`renderer_deref` 337→**319** | 约 60 行 | 全部现有门 |
| M02-107 | **已执行**：`VisibilityDiagnostics`（`ringAllocations` / `slotReuse` / `readbacks` / `readbacksPending` / `readbackAgeFrames`）挂在 ring 重建、回读消费与每帧发布三处；`RenderHarness --legacy-device` 打印计数，`tools/validation/legacy.py` 断言「ring 建过、槽确实被复用、跳过的回读必须在 age 里被计账」。实测：`ring-alloc=2 reuse=39 readbacks=0 pending=40 age=41` —— 暴露出**无窗口路径从不消费回读**（它不等每帧完成），这是 H06/H08 需要知道的性质 | 约 80 行 | 全部现有门 + legacy 计数断言 |
| ~~M02-108~~ | 与 M02-107 是同一件事，已合并 | 已并入 M02-107 | — |

## 5. 验收门（每项都必须全部满足）

1. **构建**：`build.project`（全默认目标，含 Demo/RenderHarness/GPUHarness 链接）。
2. **静态合同**：`architecture.rhi`、`contract.gpu`、`architecture.pass_boundary`（ratchet 下降）。
3. **行为不变**：隐藏窗口第 39 帧 `76dc0c24…16e4b3` 逐字节一致 + `tools/validation/legacy.py`
   （validation/capture 两个 pass + 像素阈值）。
4. **生命周期**：`GPUHarness` 的资源退休负例仍然通过（提交后立即销毁、token 完成后才回收）。
5. **agent 门禁**：按 `roadmap/agent/` 的 plan 形态跑成功检查 + 独立审查；@milestone 仍因
   `smoke.macos.metal` / `image.macos.metal` 保持 BLOCKED，不声称通过。

## 6. 已知风险

- `RenderDevice` 的 culling 资源与 GPU culling 的 **scene 对象 buffer**（`externalGPUCullingObjectBuffer`
  路径）耦合；对象 buffer 属于 GPU Scene（A201），不能一起搬，模块只持有“结果与计数”，
  输入 buffer 通过 `VisibilityFrameData` 或显式参数传入。
- 迁移期存在“同一状态两处可写”的窗口；每一项都必须让旧路径变成**只读转发**而不是并行写。
- 本机只能验证 Metal 4；D3D12/Vulkan 的 culling 路径需要在对应 worker 上重跑同一套门。
