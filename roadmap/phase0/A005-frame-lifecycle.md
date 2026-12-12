# A005 — 帧生命周期（静态梳理）

> 下文保留基底审计。当前设备所有权、显示路径和 Runtime/Pass 检查见 [Phase 1](../phase1/README.md)。

一句话：**帧的"机制"已经在 `FrameScheduler`/`UploadManager`/`TransientAllocator` 里，
但帧的"策略"（哪些资源在本帧可用、哪些历史需要推进、哪些状态在提交后发布）仍留在
`RenderDevice` + `GPUDrivenRenderer` 的隐式约定里。**

## 1. 入口调用链

```text
app 主循环 / RenderThread
  -> GPUDrivenRenderer::render(...)                      render/GPUDrivenRenderer.cpp
       -> submitPassGraph(params, onFrameSlotReady)      render/GPUDrivenRenderer.h:1712
            -> RenderDevice::renderWithPassExecutor(...) render/RenderDevice.cpp:1499
```

`RenderDevice::renderWithPassExecutor` 的顺序（`RenderDevice.cpp:1499-1585`）：

1. `RendererPreRecord.ProfileSetup` — pass 数量/名字变化时重建 GPU profile 资源。
2. `RendererPreRecord.ResizeCheck` — `params.viewportSize` 与当前 viewport 不同时 `resize()`。
3. `prepareFrameResources()`
   - `rebuildSwapchainDependentResources()`（按需）
   - `frameScheduler.beginFrame()` → 等待该 slot 的 token、`allocator->reset(token)`、
     `device.collectGarbage()`、`commandBuffer->begin()`
   - `syncMaterialArgumentTable()`、`flushPendingUploadCommands(false)`
   - `resolvePassGpuProfileResults()`、`transientAllocator.reset()`、
     销毁上一轮该 slot 的 `transientArgumentTables`
   - `hasAcquiredImage = false`
4. `onFrameSlotReady(frameIndex)` — **管线策略回调**（见第 4 节）。
5. `cacheGPUCullingStats(frameIndex, ...)` — 读上一轮该 slot 的 readback。
6. `beginCommandRecording()` → `drawFrame(cmdBuffer, params, passExecutor)`。
7. `endFrame(cmdBuffer)`。

## 2. 提交与 Present

`RenderDevice::endFrame`（`RenderDevice.cpp:3929`）：

```text
if hasAcquiredImage: swapchain->encodePresent(cmdBuffer)
submitted = frameScheduler.submitFrame(cmdBuffer, acquireWaitPoint, renderCompleteSignal)
  -> commandBuffer.end()
  -> queue.submit(...)，记录 m_recordingBaseline = queue.lastSubmittedToken()
  -> 返回 SubmissionToken
m_frameSlotSubmissions[submittedSlot] = submitted
[MGIF_ENABLE_SCENE_TRANSACTIONS] m_lastSubmittedFrameToken = submitted; release...
presentResult = swapchain->present()
  -> suboptimal/outOfDate ⇒ requestRebuild()
frameCounter++
```

关键点：

- **late acquire**：swapchain image 在 pass 执行到 `PresentPass`/`GPUDrivenPresent` 时才
  `acquireSwapchainImageForPresent()`（`RenderDevice.cpp:3279`），因此 acquire 的
  wait/signal point 只有在录制完 present pass 之后才有效。
- **Present 失败 ≠ 提交失败**：`present()` 返回 `suboptimal`/`outOfDate` 只请求 rebuild，
  GPU 工作已经提交。
- `submitFrame` 在 `commandBuffer.end()` 之后重新采样 `queue.lastSubmittedToken()` 作为
  abandonment baseline（`FrameScheduler.cpp`），说明"提交是否成功"必须与录制期的队列头区分。

## 3. 失败与放弃路径

| 场景 | 当前行为 |
| --- | --- |
| `prepareFrameResources()` 返回 false | `renderWithPassExecutor` 返回 false，无提交。（当前实现恒返回 true，属于死分支） |
| 录制中抛异常（`submitPassGraph` try/catch） | `GPUDrivenRenderer.h:1737` 捕获后调用 `reconcileEditorOverlayFrameAfterRenderAttempt()` / `abandonEditorPickingRecordedFrame(token)`，并按提交前后 `lastSubmittedToken()` 判断是否真的提交了 |
| 显式放弃未提交录制 | `FrameScheduler::abandonFrame(cmdBuffer)`：仅当队列头仍等于 `beginFrame()` 观察到的 baseline 时才放弃；从不等待 |
| swapchain outOfDate | `acquireSwapchainImageForPresent()` 返回 false + `requestRebuild()`；该帧没有 present |
| 窗口 resize | `resize()` → `swapchain` 重建 + `SceneResources::update()`（销毁重建全部附件） |

**缺口**：`drawFrame` 里没有统一的"提交成功后提交跨帧状态"的提交点。历史 ping-pong
（`sceneColorHistoryRead/Write`）、`depthPyramidGeneration`、`clusterStats` 的推进分散在
`GPUDrivenRenderer` 的成员上，按"这一帧没有异常"隐式推进，而不是按
`SubmissionToken` 发布（对应 A405/A406/A318）。

## 4. 管线策略侵入设备层

`RenderDevice::renderWithPassExecutor` 接收 `FrameSlotReadyCallback`，唯一的实现位于
`GPUDrivenRenderer.cpp:9862` 的 lambda 中，它做的是：

```text
ASSERT(slot 数量与 lightResources frameCount 一致)
m_lightResources.cacheClusterStats(frameIndex)
准备 history read/write、bloom 各级、GBuffer、sceneColorHdr、velocity、CSM
绑定 pass 资源 / 设置 prepared* 状态
```

这些都是**管线级**决策，却必须在设备层"已等待 slot、尚未 begin 录制"的窗口内执行。
这正是 A108（FrameContext 只表达执行环境）与 A501/A502（RenderInput/Output）要解决的问题：
现在的窗口是隐式时序契约，没有类型表达。

## 5. Frame Slot 数量与资源对齐

- `frameScheduler.init(device, numFrames)` 的 `numFrames` 来自
  `swapchain->getMaxFramesInFlight()`（`RenderDevice.cpp:900`、`:1640`）。
- 因此 **windowless workload 没有 frame slot**（A111 阻塞点）。
- 多个子系统必须手工对齐 slot 数：`m_frameSlotSubmissions`、`frameUserData`、
  `m_lightResources.frameCount`，并且用 `ASSERT(frameSlotCount == m_lightResources.getFrameCount())`
  维持一致性 —— 说明"帧槽身份"还没有单一事实来源（A102/A108）。

## 6. RenderThread

`render/RenderThread.h`：单深度串行 worker，`submit()` 在队列满时阻塞，`waitIdle()` 排空。
注释中明确"job 只能捕获在 job 完成前不会被主线程修改的数据"，但没有类型化约束
（A611：Frame-owned Input/UI Packet）。

## 7. 未验证

- 以上全部为源码阅读结论。没有 GPU validation、没有跨帧 readback、没有 resize 期间的
  使用中访问证据。
- `annotate` 的 `ASSERT` 在 Release 下是否生效需按构建配置确认（未被本次审计覆盖）。
