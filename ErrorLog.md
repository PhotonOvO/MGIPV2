# 无人值守中断记录 · ErrorLog

本文件记录**无人值守链路停下或差点停下**的每一次事件，目的是把它们整理成 Agent 的测试用例。

不适合记录在这里的：模型单纯答错后由重试/修复循环自动救回、且没有消耗掉一次以上尝试的情况（记为 `recovered` 一行即可）；以及设计上就必须人来做的事（授权、参考图批准），它们单独归类为 `policy-bound`，不是缺陷。

## 记录格式

每条必须是可复现的，字段如下：

| 字段 | 含义 |
| --- | --- |
| ID | `E-<编号>` |
| 时间 | 本机时区（UTC+8）；原始时间戳来自状态目录 `state.sqlite` 的 `events.at`（UTC） |
| 阶段 | `plan` / `implement` / `check` / `milestone` / `verify` / `gate-config` |
| 触发点 | 具体任务 id、检查名或工具 |
| 症状 | 链实际给出的状态与原因文本（保留原文，不改写） |
| 分类 | `gate-defect`（门禁自身写错）、`agent-system`（编排缺能力）、`model-output`（模型输出）、`model-grounding`（模型没有事实依据）、`policy-bound`（设计上需人）、`env-drift`（环境/路径漂移） |
| 是否阻断 | `blocking`（必须换状态目录或人工介入）、`recovered`（自动救回）、`near-miss`（被守卫拦下） |
| 证据 | 状态目录、attempt 目录、日志、capture |
| 建议测试 | 能够把这类失败变成一次红/绿判定的最小断言 |

---

## E-001 · `recovered` · model-output

- 时间：2026-12-14 10:55:19
- 阶段：implement
- 触发点：p1-001 / P1-101
- 症状：`response is not JSON: {"edits":[{"path":"CMakeLists.txt"...`（回复被截断，`json_payload` 解析失败）
- 分类：`model-output`
- 是否阻断：`recovered`（`ask()` 的 1 次重试 + 1 次 repair 后成功，第 2 次 attempt 产出正确编辑）
- 证据：`G:/Temp/mgif-agent/p1-001/attempt-3088cd4a.../implement.log`、`implement.retry.log`；events 序 1-3
- 建议测试：给定一条被截断的模型回复，断言 `json_payload` 只重试一次、写 `*.retry.log`、并在第二次失败时抛 `ValueError` 而不是继续消费。

## E-002 · `blocking` · gate-defect

- 时间：2026-12-14 11:25:00
- 阶段：milestone / check
- 触发点：p1-002 / `@milestone`（`test.runtime.regression`）
- 症状：`unexpected changes in G:\Temp\mgif-agent\p1-002\attempt-1624.../work`
- 分类：`gate-defect`（检查把 8 个 sm01 二进制的 `*.txt` 输出写进了候选 checkout，`clean()` 判定脏树）
- 是否阻断：`blocking`（当时 `@milestone` FAILED 是终态，整个状态目录作废）
- 证据：`p1-002/attempt-1624efe.../test.runtime.regression/*`；`git status --porcelain` 列出 8 个 `sm01_*_tests.txt`
- 根因修复：运行步骤改为 `subprocess.run(..., cwd={out}/regress)`，产物落在检查目录内
- 建议测试：运行 `test.runtime.regression` 后断言候选 worktree 的 `git status --porcelain` 为空；即"任何检查都不得写候选 checkout"。

## E-003 · `blocking` · gate-defect

- 时间：2026-12-14 11:58:59
- 阶段：milestone / check
- 触发点：p1-003 / `image.bound.vulkan`
- 症状：`No such file or directory: '...\image.bound.vulkan\build.project\result.json'`，检查 0.4s 即失败
- 分类：`gate-defect`（策略里写 `--build-result {out}/build.project`，而 `{out}` 在检查内展开为该检查自己的目录）
- 是否阻断：`blocking`（同 E-002，里程碑终态）
- 证据：`p1-003/attempt-b1151cf4.../image.bound.vulkan/0.log`
- 根因修复：`bound_windows.py` 默认取 `output.parent / "build.project"`（兄弟目录），策略不再传该参数
- 建议测试：断言每个检查的输入路径解析结果位于 `attempt-*/` 下而不是 `attempt-*/<check>/` 内；等价断言：任何检查的 argv 中不得出现 `{out}/<自身检查名>`。

## E-004 · `near-miss` · model-grounding

- 时间：2026-12-14 13:50
- 阶段：plan
- 触发点：`tools/agent/planner.py` 首次运行（只给文件清单、不给文件内容）
- 症状：草案要求把 `renderer.getDevice()` 改成 `frameContext.device()`，这两个符号在 `GPUDrivenLightPass.cpp` / `GPUDrivenPresentPass.cpp` / `render/FrameContext.h` 中都不存在；两个任务还是互相复制的
- 分类：`model-grounding`（规划模型没有事实依据，只能编）
- 是否阻断：`near-miss`（被新增的反引号标识符守卫拦下，未进入链）
- 证据：`/tmp/plan-draft.json`、`plan-draft.logs/plan.log`
- 根因修复：planner 增加第二轮"读回它自己点名的文件后再写"，并加标识符存在性守卫
- 建议测试：给 planner 一份不含某符号的上下文，断言提案里出现该符号时被拒绝；再断言加入真实文件内容后的第二轮提案中所有反引号标识符都存在于所读文件中。

## E-005 · `blocking` · agent-system

- 时间：2026-12-14 11:25（与 E-002 同次暴露，随 E-003 复现）
- 阶段：milestone
- 触发点：`orchestrator.advance(task=None)`
- 症状：`@milestone` 一旦 `FAILED`，`advance()` 立即返回 False；修好门禁后 `resume` 也无法重试，只能换新状态目录，前一轮全部尝试与证据被弃用
- 分类：`agent-system`（任务有 repair 预算，里程碑没有）
- 是否阻断：`blocking`（这一条让两次门禁笔误各损失一个完整状态目录）
- 证据：`p1-002`、`p1-003` 的 `events` 末尾只有 `@milestone FAILED`，无后续状态
- 根因修复：`MILESTONE_RETRIES = 3`，FAILED 的里程碑在 `resume` 时可重试，但同一合同最多 3 次，避免无改动无限循环
- 建议测试：让里程碑因环境原因失败一次，修好后 `resume` 应重新进入 `VALIDATING` 并能到达 `CHECKPOINTED`；连续 3 次失败后第 4 次 resume 必须拒绝。

## E-006 · `policy-bound` · model 之外的授权点

- 时间：2026-12-14 11:38 / 12:13 / 14:02
- 阶段：plan / gate-config
- 触发点：`authorized=true`、批准参考图、批准新检查形态
- 症状：每次换门禁形态或换参考图都必须由所有者签字，链无法自签
- 分类：`policy-bound`（AGENTS.md 要求授权、参考图、验收用例由维护者独立审阅；不是缺陷）
- 是否阻断：按设计阻断，但**不应因此向用户追问技术判断**
- 证据：`validation/policies/windows.json` 中固定的 `--reference-sha256`；`core.ordered()` 拒绝 `authorized` + `base=HEAD`
- 建议测试：断言 `authorized=false` 的合同 `run` 直接抛错；断言 planner 输出恒为 `authorized=false`；断言参考图哈希被改动时守卫拒绝。

## E-007 · `policy-bound` · 环境阻塞

- 时间：2026-12-14 10:40 起持续
- 阶段：check preflight
- 触发点：`smoke.macos.metal`、`image.macos.metal`、`smoke.windows.vulkan`、`build.windows.debug`
- 症状：`preflight` 返回 blocked 原因，任务进入 `WAITING`
- 分类：`policy-bound`
- 是否阻断：按设计阻断
- 证据：`validation/policies/local.json` 的 `blocked` 条目
- 建议测试：断言引用 blocked 检查的合同在校验阶段即被拒绝（`planner.validate`），而不是跑到一半才 WAITING。

## E-008 · `near-miss` · env-drift

- 时间：2026-12-14 14:59
- 阶段：gate-config
- 触发点：`gates.py` 冒烟（把工作目录从 `C:\Temp` 迁到 `F:\Temp` 后）
- 症状：`image.bound.vulkan` 0.7s 失败，`No such file or directory: 'F:\Temp\mgif-agent\ref\assets.json'`
- 分类：`env-drift`（策略里钉的参考资产路径与文件系统实际位置漂移：参考图原本在 `G:\Temp`，迁移时只搬了 `C:\Temp` 那一份）
- 是否阻断：`near-miss`（被新建的 `tools/agent/gates.py` 在 0.7s 内捕获，未进入任何链）
- 证据：`G:/Temp/mgif-agent/gates-002/image.bound.vulkan/0.log`；修正后同一检查 PASS
- 根因修复：参考资产统一放 `F:\Temp\mgif-agent\ref`，策略路径随之提交更新
- 建议测试：断言策略中每个绝对路径存在且内容哈希匹配，若不匹配则在 `gates.py` 阶段以非零退出；即"批准一次门禁前先自证一遍"。

## E-009 · `blocking` · rhi-barrier defect (被新门禁抓到)

- 时间：2026-12-14 15:54:31
- 阶段：check（`runtime.bound.transaction` 预演）
- 触发点：隐藏窗口事务运行 `--editor-transaction --registry-check`，走到 `[SceneRegistryGPU] case=initial` 之后
- 症状：进程 `exit 0x80000003`（STATUS_BREAKPOINT），日志末尾：
  `Validation Error: [ VUID-VkMemoryBarrier2-srcAccessMask-03905 ] ... pMemoryBarriers[0].srcAccessMask (VK_ACCESS_2_SHADER_SAMPLED_READ_BIT) is not supported by stage mask (VK_PIPELINE_STAGE_TRANSFER_BIT)`
- 分类：`rhi-barrier`（Debug 构建的 validation 层拒绝该 barrier，进程按既有策略中断）
- 是否阻断：`blocking`（A101 事务证据与 A105–A106 上传路径都走这里）
- 证据：`F:/Temp/mgif-agent/p1-transaction-001/runtime.log`；capture 结果 `status=FAIL, exit_code=2147483651`
- 定位：`rhi/vulkan/VulkanBarrierConversions.h` 的 `inferProducerAccess()`：`readBeforeWrite` 分支无条件返回
  `MEMORY_READ | SHADER_SAMPLED_READ | SHADER_STORAGE_READ`，没有按 producer stage 掩码收敛，于是 transfer 阶段也拿到了 shader 访问位
- 建议测试：把 `runtime.bound.transaction` 纳入门禁；断言该运行 `status=PASS` 且 validation 层无输出。
  单测层面：对 `inferProducerAccess(HazardFlags::readBeforeWrite, StageFlags::transfer)` 断言结果不含任何 `SHADER_*_READ` 位。

## E-010 · `near-miss` · 门禁实现违反无人值守定义

- 时间：2026-12-14 16:5x
- 阶段：gate-config（尝试为 A107 交互 resize 取证）
- 触发点：`F:/Temp/mgif-agent/resize_test.ps1`
- 症状：脚本启动 Demo 时**漏了 `--hidden-window`**，弹出可见窗口，再用 `SetWindowPos` / `ShowWindow`
  从外部戳进程窗口；随后 `Command aborted`，没有任何证据产出
- 分类：`gate-defect`（门禁实现与"无人值守 = 隐藏窗口"的定义冲突，且依赖外部窗口操作这种不可靠手段）
- 是否阻断：`near-miss`（未进入任何链，也没有污染仓库）
- 证据：`F:/Temp/mgif-agent/resize_test.ps1`（无 `--hidden-window`）；`tools/validation/capture.py` 的 argv 恒带 `--hidden-window`
- 正确做法：隐藏窗口同样有真实 HWND，`WM_SIZE` 照常触发；resize 应作为 Demo 自动化参数的一部分脚本化驱动，
  不得在外部显示窗口再戳它
- 建议测试：断言任何门禁启动的 Demo 进程 argv 含 `--hidden-window`；断言门禁脚本不调用显示类 Win32 API
  （`ShowWindow` / `SetForegroundWindow`）

## E-011 · `near-miss` · planner 提案只加 API 不迁移消费者

- 时间：2026-12-14 16:4x
- 阶段：plan
- 触发点：`tools/agent/planner.py`（A108 方向，第二轮已读文件内容）
- 症状：提案给 `UploadManager` 新增 `graphicsRecordingSlot(const FrameContext&)` 重载，但没有任何调用点改用；
  A108 要的是"把 Legacy 消费方接进 FrameContext"，新增一个无消费者的重载反而扩大了 API 表面
- 分类：`model-grounding`（提案技术上属实，但方向与目标相反）
- 是否阻断：`near-miss`（在授权前被我驳回，未进入链）
- 证据：`/tmp/plan-a108.json`；`render/GPUDrivenRenderer.cpp:12051` 的 5 个调用点都只有 `rhi::CommandBuffer&`，
  重载无法被消费
- 建议测试：给 planner 一条"迁移消费者"类目标，断言提案中至少有一个既有签名被删除或替换、且
  `allowed_paths` 覆盖调用点文件；只新增重载的提案应被拒绝

---

## 维护约定

1. 每次无人值守链停下或需要人工介入，立刻在本文件追加一条，时间取 `state.sqlite` 的 `events.at`（UTC 换算到 UTC+8）。
2. 症状字段保留原文状态与原因，不改写成结论。
3. 只有把条目对应的"建议测试"实现并通过，才可以在该条目标注 `test: done`。
4. `policy-bound` 的条目不计入 Agent 缺陷率，但需要在测试里固定其拒绝行为，避免以后被无意放松。
