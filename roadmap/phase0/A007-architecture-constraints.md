# A007 — 架构约束固定

> 下文保留基底审计。当前设备所有权、显示路径和 Runtime/Pass 检查见 [Phase 1](../phase1/README.md)。

## 1. 已有约束（不改动，作为后续任务的前提）

仓库级契约在 [`AGENTS.md`](../../AGENTS.md)，已明确：

- 公共 RHI 不泄漏 native 类型；转换集中在 `rhi/<backend>/`。
- typed `index + generation` handle；`CommandBuffer` 状态机；`CommandAllocator` 只在
  对应提交完成后 reset；`StageBarrier` vs `ResourceBarrier` 的分工。
- Renderer 不缓存 native handle、不按后端 layout 写分支。
- 证据分级 L0–L6；未运行的必需检查标 `PENDING`/`BLOCKED`，不得视为 PASS。
- 禁止未经授权删测试、改参考图、放宽阈值、扩大 allowlist、`git reset --hard`、`git clean`。

本阶段**未**修改 `AGENTS.md`（除本次已在工作区的既有改动之外），也未放宽任何既有 guard。

## 2. 机器化 guard 现状

| guard | 命令 | 本次实测 |
| --- | --- | --- |
| RHI 边界 | `python3 -B tools/check_rhi_boundary.py --root .` | PASS（`backend_include` / `vk_token` / `native_getter` 0 违规） |
| Pass→Renderer（单点） | policy `architecture.imgui` | **FAIL**（`GPUDrivenImguiPass.{h,cpp}` 仍引用 `GPUDrivenRenderer`，即路线图 PILOT-001 未实施） |
| RT signal | `tools/check_rt_signal_contract.py` | PASS |
| GPU-driven CPU 契约 | `tools/test_gpu_driven_core_contract.py` | PASS |
| 全量工程构建 | policy `build.project` | PASS（Ninja/Release/Metal4，`Demo` 链接成功，84 s） |
| CTest 合同测试 | policy `contract.rhi` | **BLOCKED**：`CMakeLists.txt` 引用 94 个不存在的测试源（含 `tests/rhi_public_contract_tests.cpp`） |

## 3. 待建 guard（不在本次引入）

按 A006 的反向依赖，后续需要（具体实现留到对应任务，避免本次引入过宽规则）：

1. `architecture.pass_boundary`：`render/passes/*.h` 不得 include `GPUDrivenRenderer.h`
   或其他具体 Renderer 头（当前 62 个文件违反）。
2. `architecture.layer`：`loader`/`scene` 不得 include `render`；`common` 不得 include
   `rhi` 之外的渲染层头（需先确认这 4 处反向依赖是否必要）。
3. `architecture.runtime_boundary`：`gpu/`（GPURuntime）不得 include `render`/`app`/`imgui`。

这三条在对应迁移任务落地并由维护者审阅后才加入 policy，避免用 ratchet 把未迁移状态
"合法化"。

## 4. 本次新增的仓库内文档

- `docs/architecture-refactoring-roadmap.md`、`docs/agent-validation-roadmap.md`：
  冻结目标与范围（原文件在仓库外）。
- `roadmap/phase0/*`：A001–A007 审计产出。
- `roadmap/agent/*.json`：编排器合同（受保护路径，agent 不可修改）。

## 5. 约束是否被本次工作放宽

否。本次只新增文档与 policy 条目；`architecture.*`、`contract.*` 的判定逻辑没有修改，
`validation/policies/local.json` 中新增的 `build.macos.metal` 是**新增可执行检查**
（不是放宽既有检查），且 Windows/图像/Metal smoke 仍保持 `BLOCKED`。
