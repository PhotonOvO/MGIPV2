# AR-M02 收尾报告（Scene & Visibility 切片）

日期：2026-12-12。范围：A313/A314/A316/A317/A319 的 Pass 绑定与 Visibility 模块部分，
对应 [AR-M02.md](AR-M02.md) 的 M02-001…M02-106 与 [A301-visibility-ownership.md](A301-visibility-ownership.md)。

## 1. 指标（guard 口径：`render/passes/*.{h,cpp}` 出现次数）

| 指标 | 基线 `533d55d` | 现在 | 说明 |
| --- | --- | --- | --- |
| `binding_getter`（pass 回读绑定环境） | 46 | **0** | guard 无例外，新增即硬失败 |
| `renderer_deref`（`m_renderer->`） | 397 | **319** | A313 进度；剩余为特征数据 |
| `renderer_include`（pass 引用 renderer 头） | 31 | **30** | `GPUDrivenCullingPass`、`GPUDrivenDepthPyramidPass` 均为 0 |

guard 新增第四个信号 `visibility_getter`（`m_renderer->getGPUCulling*(`），把下一批迁移目标钉在
**18/18**，任何新增都会硬失败。分布：
`getGPUCullingIndirectCommandStride`×4、`getGPUCullingObjectCount`×2、
`getGPUCullingIndirect/DrawCountBufferRHIHandle`×2+2、`getGPUCullingResultBufferAddress`×2、
`getGPUCullingObjectBufferAddress`×2、`getGPUCulling(Pipeline|DebugPipeline|ArgumentTable)Handle`×4。

## 2. 交付内容

| 契约 | 落地物 |
| --- | --- |
| A314 显式 Pass 输入 | `render/PassBindings.h`（argument table / extent / temporal serial）+ `PassContext::passBindings` |
| A314 模块输入 | `render/VisibilityFrame.h` + `PassContext::visibility` |
| A316 绑定环境所有权 | `GPUDrivenRenderer::render()` 每帧发布；21 个 pass 改读 frame 输入 |
| A317 会话/每帧资源 | `render/VisibilityResources.h`：`VisibilityResources`（culling pipeline、回读快照、overlay 列表）+ `VisibilityFrameResources`（4 输出 + 3 staging + 4 RHI 镜像）+ `VisibilityBootstrapRing`（sorted/raw 每槽状态 + topology 生成校验） |
| A313 pass 去 renderer 化 | `GPUDrivenCullingPass` 零依赖（成员/构造参数/include 全删）；`GPUDrivenDepthPyramidPass` 自生成 Hi-Z 并发布 culling 绑定，`executeDepthPyramidPass()` 删除 |
| guard | `tools/check_pass_boundary.py` + `.pass-boundary-baseline.json` + 策略项 `architecture.pass_boundary`（**四**信号逐文件 ratchet：`binding_getter` / `renderer_deref` / `renderer_include` / `visibility_getter`；`--update-baseline` 拒绝上升，缺基线 fail-closed） |

## 3. 证据索引（`out/`，未提交）

| 内容 | 位置 |
| --- | --- |
| Checkpoint 链（A–L） | `refs/agent-checkpoints/AR-M02-{A..L}`，`AR-M02-L-contaminated` 为作废证据 |
| 每任务封存 manifest / 检查结果 / 审查 | `out/run-ar-m02-<a..k>/attempt-*/{manifest.json,*/result.json,review.json}` |
| L 的完整门禁（无审查） | `out/run-ar-m02-l/attempt-cb1014a1…/`：`build.project`、`runtime.bound.metal`、`architecture.runtime_boundary`、`architecture.pass_boundary`、`architecture.rhi`、`contract.gpu`、`contract.rt` 全 PASS |
| 像素等价 | `out/ar-m02/current.png` = `76dc0c24…16e4b3`（H00/H01 参考），`out/ar-m02/final-legacy/`、`out/h04/phase3/final/` |
| 汇总 | `out/ar-m02/final-status.json` |

## 3b. 当前工作区的复验（含并发 A302 改动）

`out/ar-m02/post-m/result.json` 是对**当前工作区**（`AR-M02-M` 之后对方继续改的 A302 工作）
重跑全部门禁的结果：

| 门 | 结果 |
| --- | --- |
| 全目标构建 + 显式 harness 目标 | PASS |
| 隐藏窗口第 39 帧 | `76dc0c24…16e4b3`（**仍逐字节一致**） |
| `check_pass_boundary`（四信号） | 0/0、337/337、30/30、18/18 |
| `check_runtime_boundary` | PASS |
| `architecture.rhi` / `contract.gpu` / `contract.rt` | PASS |
| `GPUHarness` / `tests/agent` | exit 0 / 31 OK |
| `tools/validation/legacy.py`（无窗口等价） | PASS（max Δ18、mean Δ0.00074、0.13% 像素） |

结论：并发会话的 A302 改动**没有破坏** A301 建立的等价性与边界约束。

## 4. 未完成 / 阻塞

| 项 | 状态 | 原因 |
| --- | --- | --- |
| M02-107（分配/复用/退休计数） | **已完成** | `VisibilityDiagnostics` + 三处埋点 + harness 打印 + validator 断言；实测 `ring-alloc=2/reuse=39/readbacks=0/pending=40/age=41`，并记录「无窗口路径不消费回读」这一事实 |
| ~~剩余 18 处 culling 访问器~~ | **已完成（M02-106）** | `visibility_getter` 18→0；ring/绑定归 `VisibilityFrameData`，scene 侧输入归 `Params::visibilityInputs` |
| `AR-M02-L` 的审查 seal | 阻塞 | 候选 diff 323 KB > 262 KB 审查负载上限（含并发会话的 A302 改动） |
| milestone（`smoke.macos.metal`/`image.macos.metal`） | BLOCKED | 缺已批准参考图与 worker；`runtime.bound.metal` 已能真实跑通 |
| Windows/DX12/Vulkan/移动端 | 未验证 | 本机只有 Metal 4 |

## 5. 给 AR-M03 的交接

1. **不要把特征数据塞进 `PassBindings`**：A319 禁止它变成新 Service Locator。`getDDGIConfig`、
   `getRTReflectionRawView`、`getFlaxDDGICascadeDescs`、culling 输入 buffer 都应跟随各自模块
   （A302 Geometry / A306–A309）。
2. **模块输入的形状已经确定**：一个 POD + `PassContext` 上一个指针 + 帧 owner 每帧发布一次；
   新增模块照此扩展，不要新增 getter 家族。
3. **每步都必须过同一道门**：全目标构建、`architecture.{pass_boundary,rhi,runtime_boundary}`、
   `contract.{gpu,rt}`、`runtime.bound.metal`（真实 Demo 截图）、隐藏窗口第 39 帧逐字节一致。
4. **并发编辑**：同一工作区有第二个会话在以 `git add -A` 敏感的方式重构（A302）。建 checkpoint 时
   **必须显式列出 pathspec**，否则会把别人的改动卷进候选（本次已发生一次，见 AR-M02.md §5a）。
