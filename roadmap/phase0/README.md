# Phase 0 — Legacy Baseline (A001–A007)

本目录是 MGIPV2 架构重构路线图 Phase 0 的
实际审计产出。所有结论来自当前 checkout 的源码与本次实际运行的命令，未运行的项明确标为
`BLOCKED` / `PENDING`，不视为通过。

基线：`533d55de5aa628a540705ed795174011fe642655`（`dev_hybridRT` worktree）。

| ID | 任务 | 状态 | 证据 / 阻塞 |
| --- | --- | --- | --- |
| A001 | 固定 Legacy Renderer 基线 | 部分完成 | [A001-baseline.md](A001-baseline.md)；macOS/Metal 4 本机可构建，Windows/DX12/Vulkan 未运行 |
| A002 | 建立 Reference Image | BLOCKED | [Sponza 三次逐像素一致](A002-A003-sponza.md)，参考图与配置待批准 |
| A003 | 建立性能基线 | PENDING | [Release Pass 耗时已重复采样](A002-A003-sponza.md)，已补提交间隔和进程峰值 RSS，性能波动待复核 |
| A004 | 梳理资源所有权 | 完成（静态） | [A004-resource-ownership.md](A004-resource-ownership.md)；运行时验证待 GPU 证据 |
| A005 | 梳理帧生命周期 | 完成（静态） | [A005-frame-lifecycle.md](A005-frame-lifecycle.md) |
| A006 | 梳理模块依赖 | 完成（静态） | [A006-module-dependencies.md](A006-module-dependencies.md) |
| A007 | 固定架构约束 | 部分完成 | [A007-architecture-constraints.md](A007-architecture-constraints.md)；已接入 Runtime 和 Pass 直接依赖检查，跨层依赖仍需清理 |

## 本阶段 Gate 判定

- 可复现运行路径：**macOS + Metal 4 构建通过**（Ninja/Release，`Demo` 链接成功）。H00 已有独立运行样本，H01 已在独立候选 768be34 验证同一产物，不能移用至 Pilot，A002 仍待批准。
- 现有代码正确性证据：`architecture.rhi` / `contract.gpu` / `contract.rt` 静态检查通过；
  `architecture.imgui` 在基线提交上**失败**（`GPUDrivenImguiPass` 仍持有 `GPUDrivenRenderer*`）。
- 本机 Sponza 对照与采样见 [A002/A003](A002-A003-sponza.md)，[Phase 1 记录](../phase1/README.md) 说明当前所有权。Bistro、正式回归批准与 Windows/DX12/Vulkan smoke 尚未通过。

## 已执行的第一个授权任务（M09 / PILOT-001）

基线 `533d55d` 上运行的 M09 pilot，合同见 [pilot.json](../agent/pilot.json)。

| 项 | 值 |
| --- | --- |
| base | `533d55de5aa628a540705ed795174011fe642655` |
| candidate / checkpoint | `04b3b29fd038fe96311ad7fa64336896c1c30772`（`refs/agent-checkpoints/PILOT-001`） |
| 任务状态 | `CHECKPOINTED` |
| 阶段状态 | `@milestone BLOCKED`（缺 Metal smoke worker 与参考图策略） |
| 改动 | 3 文件 +9/−9：`GPUDrivenImguiPass` 改为持有 `RenderDevice*`，构造点改传 `&m_renderer` |
| 验证 | `architecture.imgui` / `architecture.rhi` / `contract.gpu` / `build.project` 全部 PASS（全量构建 83 s） |
| 独立审查 | `deepseek/deepseek-v4-pro-responses`，`approved: true`，无 findings |
| 证据 | `out/run-pilot-001/attempt-f78e16aa.../manifest.json` |

复现：

```sh
MGIP_DEPENDENCY_CACHE="$PWD/build-macos-vulkan" \
  python3 -m tools.agent.orchestrator run --state out/run-pilot-001
python3 -m tools.agent.orchestrator verify --state out/run-pilot-001   # 退出码 2：阶段检查仍 BLOCKED
```

[HEADLESS 独立里程碑](../headless/README.md) 的 H01/H03 与 H04 第一至第三阶段已有本机证据
（H04 第三阶段拿到 hidden-window 与无窗口的可比参考）。[AR-M02](../slices/AR-M02.md) 的
M02-001/002/003 已执行：新增 `render/PassBindings.h` 并迁移 3 个 pass，
隐藏窗口第 39 帧逐字节不变。A301 的 M02-101…M02-105 也已落地（`VisibilityResources` 家族 +
`GPUDrivenCullingPass`/`GPUDrivenDepthPyramidPass` 去 renderer 化），ratchet 现为
`binding_getter` 0 / `renderer_deref` 337 / `renderer_include` 30。
详见 [AR-M02-closeout.md](../slices/AR-M02-closeout.md)。


## 复现命令

```sh
# 静态合同（本机可运行）
python3 -m tools.validation.cli audit --output out/audit-<新目录>
python3 -m tools.validation.cli check --case architecture.rhi --output out/rhi-<新目录>
python3 -m tools.validation.cli check --case contract.gpu --output out/gpu-<新目录>
python3 -m tools.validation.cli check --case contract.rt --output out/rt-<新目录>
python3 -m tools.validation.cli check --case architecture.imgui --output out/imgui-<新目录>

# 完整工程构建（需要既有依赖缓存，见 A001）
MGIP_DEPENDENCY_CACHE="$PWD/build-macos-vulkan" \
  python3 -m tools.validation.cli check --case build.project --output out/build-<新目录>
```

`ARCHITECTURE_REFACTORING_ROADMAP.md` 与 `AGENT_VALIDATION_ROADMAP.md` 目前放在仓库外
（`~/Downloads`）。本目录的 A001–A007 引用它们而不复制全文，避免两份任务清单漂移。
