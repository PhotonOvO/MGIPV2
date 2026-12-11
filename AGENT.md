# Agent 执行系统（Pi）

本仓库的 AI 改动由 `tools/agent` 的本地编排器驱动：owner 写授权合同，Pi 只负责生成补丁，
确定性 check 与独立审查决定是否通过。默认模型 `deepseek/deepseek-flash`；凭据放在 Pi 自己的
`~/.pi/agent/auth.json`（或 `DEEPSEEK_API_KEY`），不写进合同。

## 目录地图

| 路径 | 作用 |
|---|---|
| [`tools/agent/orchestrator.py`](tools/agent/orchestrator.py) | CLI：`plan` / `run` / `resume` / `pause` / `status` / `report` |
| [`tools/agent/core.py`](tools/agent/core.py) | 合同校验、SQLite 状态机、严格 gate |
| [`tools/agent/pi.py`](tools/agent/pi.py) | Pi 1.9.1 print 适配器（无工具，只收 JSON） |
| [`tools/agent/workspace.py`](tools/agent/workspace.py) | worktree、补丁路径校验、候选提交 |
| [`roadmap/agent/pilot.json`](roadmap/agent/pilot.json) | 未授权 preview 合同（M09 / PILOT-001） |
| [`validation/policies/local.json`](validation/policies/local.json) | owner 维护的 check 与 policy |
| [`validation/schemas/`](validation/schemas) | 合同、任务、结果的 JSON Schema |
| [`tests/agent/`](tests/agent) | 标准库 unittest，模型用 FakePi |
| [`tools/agent/examples/imgui-decoupling/`](tools/agent/examples/imgui-decoupling/README.md) | 已落地的示例案例 |

## 流程

```text
owner 合同（authorized）+ 受信任 policy
  -> 从 base 提交创建 detached worktree
  -> Pi（无工具）返回单个 unified diff
  -> Git 先解析路径 -> 字面 allowlist -> 候选提交
  -> 确定性 check -> 证据与哈希封存
  -> 独立 Pi 会话审查 base..candidate
  -> 严格 gate -> checkpoint ref -> 报告（不合并、不 push）
```

1. **合同**：目标、精确 `allowed_paths`、`required_checks`、修复预算、`authorized: true`。`run` 拒绝 preview。
2. **隔离**：worktree 从 base 提交创建，主 checkout 不被写入。
3. **提案**：Pi 只返回 `{"patch": "..."}`，没有 shell、文件或验证工具。
4. **落盘**：Git 解析补丁路径后，受保护路径（`tests/`、`tools/`、`validation/`、`roadmap/`）与字面 allowlist 才允许提交。
5. **证据**：每个 check 记录真实 argv、退出码、耗时、环境和产物哈希。
6. **审查**：独立 Pi 会话审完整 diff，要求 `approved` 且无 critical/high。
7. **Gate**：缺 check、过期 SHA、哈希不符、BLOCKED 都不会变成 PASS；通过后只建 `refs/agent-checkpoints/...`。

## 快速开始

```powershell
# 不调用模型：记录 checkout、工具、缺失测试源
python -m tools.validation.cli audit --output out/agent-audit-001

# 不调用模型：检查合同/policy 并生成初始状态（pilot 是未授权 preview）
python -m tools.agent.orchestrator plan --plan roadmap/agent/pilot.json --policy validation/policies/local.json --state out/pi-agent-preview
python -m tools.agent.orchestrator status --plan roadmap/agent/pilot.json --policy validation/policies/local.json --state out/pi-agent-preview

# 正式任务：owner 另存合同并置 authorized: true
python -m tools.agent.orchestrator run --plan <approved.json> --policy <policy.json> --state <new-dir> --model deepseek/deepseek-flash
```

`run/resume` 只有在全部 required check 通过、独立审查批准、证据哈希一致时才返回 0；
`BLOCKED` 或 `REPAIRING` 返回非零。状态目录、日志和 worktree 都在被忽略的 `out/` 下。

## 信任边界

- Pi 无工具：它不写源码、不跑验证，补丁由 Git 解析并受 allowlist 约束。
- worktree 是隔离，不是 OS sandbox；Pi 运行时、构建脚本和候选可执行文件都属于受信任环境。
- 不支持 glob、rename、binary、symlink、submodule 和 mode 修改。
- 不 merge、不 push；checkpoint 只把候选提交钉在 ref 上。
- 阈值：源码上下文 192 KiB、prompt 256 KiB、补丁 1 MiB、单次调用默认 300 秒。

## 当前状态

| 路线图 | 已实现 | 未验收 |
|---|---|---|
| M00/M01 | audit、argv runner、preflight、超时、日志、边界检查 | Vulkan baseline 与 runbook marker |
| M03/M04 | SQLite DAG、worktree、范围 guard、有限重试、恢复；Pi 真实完成合成任务 | 真实渲染工程构建与 GPU 验收 |
| M05 | 独立审查与严格本地 gate | OS 隔离、全平台 milestone gate |
| M09 | ImGui 解耦已提交 `b9250d5`，TU 编译与 RHI 边界已复核 | 完整链接、Vulkan smoke、图像回归（check 仍 BLOCKED，gate PENDING） |

已知缺口：`deepseek-flash` 在 99 KB 上下文下多次产出非法 unified diff（hunk 计数错误），
框架目前没有 apply 失败回灌；把 diff 单元拆小、补充 apply 重试、补齐测试源与 MSVC 环境是下一步。

## 参考

- 框架细节与自测：[`tools/agent/README.md`](tools/agent/README.md)
- 案例复盘：[`tools/agent/examples/imgui-decoupling/README.md`](tools/agent/examples/imgui-decoupling/README.md)
- 仓库代理规则：[`AGENTS.md`](AGENTS.md)
