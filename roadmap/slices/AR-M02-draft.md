# AR-M02 切片草案（M02-001/002/003/004/005/006 已执行）

> 执行状态见 [AR-M02.md](AR-M02.md)：`render/PassBindings.h` 已落地，binding 读取已全部迁移
> （1 处记录在案的例外），`tools/check_pass_boundary.py` + `architecture.pass_boundary`
> 已作为 ratchet guard 生效；隐藏窗口第 39 帧全程保持逐字节一致。下面的任务序列保留为原始设计记录。

目标：把 `GPUDrivenSceneView` 与 pass→renderer 的反向依赖拆成**可独立构建的小步骤**，
而不是一次性重构 `GPUDrivenRenderer`。

## 为什么不能直接从"迁移一个 Pass"开始

实测（`render/passes/*.cpp`，当前 `533d55d`）：

- 62 个 pass 文件提到 `GPUDrivenRenderer`，共 **380 处 `m_renderer->` 调用**（按行计数的
  `*.cpp` 统计）。执行时以 [AR-M02.md](AR-M02.md) 的 guard 口径为准（出现次数，
  `render/passes/*.{h,cpp}`）：基线 `533d55d` = 397，part 1 后 = 384，part 2 后 = 339。
- 调用最集中的不是渲染算法，而是**绑定与环境访问器**：

| 调用 | 次数 |
| --- | --- |
| `getDDGIConfig` | 9 |
| `getCameraArgumentTable` | 9 |
| `getTemporalFrameCounter` | 8 |
| `getRTReflectionRawView` | 8 |
| `getLightingSceneArgumentTable` | 7 |
| `getGraphicsMaterialArgumentTable` | 7 |
| `getIBLEnvironmentView` / `getFlaxDDGICascadeDescs` / `getDisplayExtent` | 各 6 |
| `getSceneExtent` / `getOpaqueDrawIndices` / `getAlphaTestDrawIndices` / `getRenderDevice` | 各 5 |

单文件调用量：`RTGITracePass` 46、`GPUDrivenGBufferPass` 32、`FlaxDDGIPass` 30、
`GPUDrivenDepthPrepass` 29、`GPUDrivenTAAResolvePass` 23。

结论：先建立**统一的 pass 绑定视图**（A314/A316/A319），再逐个 pass 迁移，比
"每个 pass 单独搬状态"工作量小一个数量级。

## 执行器现状对任务粒度的约束

`tools/agent/pi.py` 的实现方式是：单次无工具调用 → 返回 `{"edits":[{path,old,new}]}` →
逐条精确匹配 → 单次提交。因此：

- 单任务改动应控制在 ~50–80 行 diff、3–6 个文件；
- 更大的重构必须拆成"先加接口 → 再迁调用点 → 最后删旧路径"三个可独立构建的提交；
- 每个任务都必须能通过 `build.project`（本机可跑）才算完成。

## 建议任务序列（草案，未授权）

| ID | 内容 | allowed_paths（草案） | required checks |
| --- | --- | --- | --- |
| M02-001 | 新增 `render/PassBindings.h`：POD 结构承载 `cameraArgumentTable`、`drawArgumentTable`、`materialArgumentTable`、`lightingSceneArgumentTable`、`displayExtent`、`sceneExtent`、`temporalFrameCounter`；`GPUDrivenRenderer` 每帧填充并挂到 `PassContext`（pass 暂不改） | `render/PassBindings.h`(新)、`render/Pass.h`、`render/GPUDrivenRenderer.{h,cpp}` | `architecture.rhi`、`contract.gpu`、`build.project` |
| M02-002 | 迁移 `GPUDrivenGBufferPass` 的 argument-table/extent 访问到 `PassBindings`（不改算法与 barrier） | `render/passes/GPUDrivenGBufferPass.{h,cpp}`、`render/GPUDrivenRenderer.{h,cpp}` | `architecture.rhi`、`contract.gpu`、`build.project` |
| M02-003 | 迁移 `GPUDrivenDepthPrepass` 同上 | 同上（对应文件） | 同上 |
| M02-004 | 删除 M02-002/003 已无调用点的 renderer 访问器，并加 `architecture.pass_boundary` guard | `render/GPUDrivenRenderer.h`、`tools/check_pass_boundary.py`(新)、`validation/policies/local.json` | `architecture.pass_boundary`、`build.project` |

注意 M02-004 会修改 `tools/` 和 `validation/`，属于受保护路径，必须由 owner 单独授权，
不能与实现任务混在同一候选提交里自动通过。

## 前置未完成项

本切片按 [Agent 验收说明](../../AGENT.md) 使用候选 Demo 隐藏窗口验证，保留场景数据与资源生命周期专项检查。

- A002 参考图 / A003 性能基线未建立 ⇒ 这 4 个任务最多只能拿到 L0/L1（静态 + 构建），
  不能宣称"效果不变"。
- 每个候选都需绑定完整构建和资产。截图通过不能替代已批准的参考图比较。
- `tests/rhi_public_contract_tests.cpp` 等 94 个测试源缺失 ⇒ `contract.rhi` (CTest) 无法运行。
