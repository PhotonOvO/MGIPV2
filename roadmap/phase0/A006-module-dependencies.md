# A006 — 模块依赖图（静态）

## 1. 构建目标

当前**没有**模块级 target 边界：

```
imgui_demo (STATIC)  ──┐
scene_change_contract ─┤
scene_editor_document ─┤
scene_editor_core ─────┼──> demo_core (STATIC, 单一巨型库) ──> Demo / DemoAndroid / DemoMac
editor_*_runtime ──────┤
sdf_baker, texture_converter 等工具 ─┘
```

`add_library(demo_core STATIC ...)`（`CMakeLists.txt:2373`）同时编译 `render/`、`rhi/`、
`loader/`、`scene/`、`app/` 相关源码，`Demo` 只 `target_link_libraries(Demo PRIVATE demo_core)`。
⇒ 任何分层保护只能靠**源码级 guard**，不能靠 target 依赖。

## 2. Include 依赖矩阵（正则统计 `#include "..."`，按目录聚合）

```
render/passes   -> render            124      ← 主要耦合来源
render          -> rhi                69
render          -> common             38
render/rt       -> rhi                33
render/rt       -> render             28
render          -> scene              15
render/passes   -> render/rt          14
render/passes   -> rhi                11
rhi             -> common             11
tests           -> render/rt          11
app             -> render             10
render          -> loader              9
scene           -> common              8
render/scene    -> rhi                 7
app             -> scene               5
render/scene    -> render              5
render/editor   -> rhi                 5
app             -> common              4
loader          -> common              4
render/passes   -> render/editor       4
loader          -> rhi                 3
scene           -> loader              3
render/passes   -> common              3
render/rt       -> common              3
render/editor   -> common              3
app             -> render/editor       3
app             -> render/rt           2
loader          -> scene               2
scene           -> render              2   ← 反向依赖
scene           -> rhi                 2
render/rt       -> render/scene        2
app             -> loader              1
app             -> rhi                1
common          -> rhi                1   ← 反向依赖（common 应最底层）
loader          -> render              1   ← 反向依赖
scene           -> render/editor       1   ← 反向依赖
render/editor   -> render/passes       1   ← 反向依赖（editor 依赖具体 pass）
```

规模：`render` 225 个 TU 文件，`rhi` 96，`scene` 85，`app` 39，`loader` 10，`common` 8。

### 结论

1. **`render/passes -> render` 的 124 处**是 A313（移除 Pass 的 Renderer 指针）的真实工作量。
   62 个 pass 文件包含 `GPUDrivenRenderer` 字样，头文件里各出现 3–4 次。
2. **反向依赖 4 处**必须在 A601–A604 / A313 中切断：
   - `common -> rhi`：公共基础层依赖 RHI 头（需确认是否为必要公共契约）。
   - `loader -> render`：资源加载依赖渲染层。
   - `scene -> render` / `scene -> render/editor`：场景层反向依赖渲染与编辑器。
   - `render/editor -> render/passes`：编辑器 UI 依赖具体 pass。
3. `app -> render/editor` (3)、`app -> render/rt` (2)：Application 直接触达编辑器与 RT 子系统
   ⇒ A601/A603 的拆分依据。
4. `tests -> render/rt` (11)：现有测试集中在 RT，`render` 主体与 `rhi` 几乎没有 CPU 侧测试
   ⇒ 与 `out/audit` 中 "94 missing test inputs" 一致：`BUILD_TESTING=ON` 的测试源
   在当前 checkout 缺失。

## 3. 具体耦合点（分模块迁移的阻塞项）

| 阻塞 | 证据 | 对应任务 |
| --- | --- | --- |
| `RenderDevice.h` include `ImGuiRhiRenderer.h` / `SceneResources.h` / `CSMShadowResources.h` / `rt/intro/IntroHybridPipeline.h` | `render/RenderDevice.h:3-25` | A110 / A303 / A304 / A308 |
| `RenderPassNode`/`ComputePassNode` 只有 `getName/getDependencies/execute`，无输入输出类型 | `render/Pass.h:264-280` | A314/A319 |
| 全局 `kPass*Handle` 常量（20+ buffer、30+ texture）集中在 `Pass.h` | `render/Pass.h:151-200` | A401（局部资源 ID） |
| `PassContext` 携带 `params`、`drawStream`、`gltfModel`、`rtSchedule`、`introSchedule`、`executor` | `render/Pass.h:24-57` | A319（避免 Service Locator 化） |
| `GPUDrivenSceneView` 同时含场景数据、GBuffer、Bloom、History、Hi-Z | `render/RenderTypes.h:265-348` | A201 |
| `SceneResources` 固定 Deferred + Bloom 金字塔 + UI 视图 | `render/SceneResources.h:35-135` | A201/A303/A311 |

## 4. 现有机器化 guard（可复用）

| Guard | 入口 | 覆盖面 |
| --- | --- | --- |
| RHI 边界 | `tools/check_rhi_boundary.py`（policy `architecture.rhi`） | `backend_include`、`vk_token`、`native_getter` 三类泄漏 |
| Pass→Renderer 解耦（单点） | policy `architecture.imgui` | 只检查 `GPUDrivenImguiPass.{h,cpp}` 是否提到 `GPUDrivenRenderer` |
| RT signal 契约 | `tools/check_rt_signal_contract.py`（policy `contract.rt`） | RT signal 注册/消费契约 |
| GPU-driven CPU 契约 | `tools/test_gpu_driven_core_contract.py`（policy `contract.gpu`） | 间接绘制/stream 的 CPU 数据结构 |

缺口：没有"目录分层"guard（例如 `render/passes` 不得 include 具体 Renderer 头、
`loader` 不得 include `render`）。A007 记录为待建，不在本次引入宽泛规则。

更新：基底审计中的 GPUDrivenSceneView 耦合已在 [Phase 2 第一批](../phase2/README.md) 拆分。其余依赖项仍按各自任务验收。
