# MGIPV2 Hybrid Agent — V0.7 有界重规划与失败恢复

## 接管已有路线图

在改动源码前，指定实际开发基线。以下命令不切换分支、不联网、不调用模型，
不运行检查或签发任务，只写入新输出目录。远程跟踪分支只代表本地快照。

```powershell
python -B -m tools.agent.intake.audit --roadmap <roadmap.md> --revision <commit-or-ref> --output out/intake-001
```

支持 `### Phase N` 下的 `| A001 | [ ] 目标 | 验收 |` 和 B 系列表格，忽略勾选状态。
可重复传入 `--report <report.json>` 作为线索，或 `--history <plan.json> <state目录>`
读取可信本地历史（原 Git refs、SQLite、原路径下的 runs 必须可用）。默认按任务 ID
精确对应；若历史采用切片编号，可用 `--mapping <slices.json>`，例如
`{"A301":["M02-101","M02-102"]}`。请提供完整列表，一个编号只归属一项。

`inventory.md` 供阅读，`inventory.json` 保留基线 SHA、路线图哈希、子任务、历史引用、
未映射 ID、Git 提交标题中的 ID 匹配和源文件名线索。仅凭文件名、提交标题或报告不能验收。

- `VERIFIED_LOCAL`：原授权合同和 SQLite 绑定一致，原 checkpoint、检查产物、C/D 证据
  通过本地复核且候选 SHA 等于审计基线。仅代表**原合同**，不是新任务或全平台验收。
- `OTHER_SHA`：历史证据通过但版本不同，即使祖先提交也要确认影响范围并复验。
- `CHECK_EVIDENCE`：历史 checkpoint 未通过复核；`CANDIDATE` 仅有候选记录；
  `BLOCKED` 有阻塞记录；`MIXED` 表示切片结论不一致，需逐项查看。
- `UNKNOWN`：缺少足够的对应证据，不等于未实施。审计不会自动跳过或重做任何任务，
  不将旧授权扩展到新路线图，也不改写 `run/resume` 的状态或验收策略。

本实现根据 `MGIPV2_Agent_Validation_Roadmap.md` 的目标建立本地执行基础。
这是路线图的设计与可运行原型，不代表 M00–M09 已完成。开发分支为 `dev_agent`，
从当前 `main` 的 `40fa94eb66d7105aba0c330531ba4f04b4117401` 创建；没有合并
`origin/dev_hybridRT`。该分支与当前基线存在大量差异，不能复用其历史验收数字。

## 设计与信任边界

```text
owner plan + trusted policy
    -> SQLite DAG / serial scheduler
    -> A Codex analyst -> ordered steps per alternative
    -> B Pi executor (no tools) -> isolated worktree per alternative
    -> Git parser + literal file allowlist -> candidate commit
    -> trusted deterministic checks -> evidence hashes
    -> C Pi verifier -> independent evidence assessment
    -> D Codex reviewer -> complete base..candidate review and score
    -> strict check/review gate -> immutable checkpoint ref -> report
```

Python 3.11+、Git、Node.js、Codex CLI 和 Pi 是运行依赖。自测使用标准库与 Git。
JSON 是第一版的合同格式；暂不加载 YAML。`validation/schemas/` 提供 JSON Schema，
CLI 另做语义检查（依赖环、文件范围、状态转换、重试上限），不包含通用 JSON Schema 引擎。

Pi 使用本机 1.9.1 随包 `docs/cli.md` 核对过的非交互参数：`--print`、
`--no-tools`、`--no-extensions`、`--no-mcp`、`--no-skills`、
`--no-prompt-templates`、`--no-themes`、`--no-context-files`、
`--no-session`、`--no-approve`。Windows 官方安装优先直接使用 Node launcher，
避免 batch 参数解释。凭据不写进任务。正式运行会将授权源码、diff 和部分日志发送给相应模型，
请先确认两家服务的数据使用许可；本机 transcript 也应按源码保护。

默认读取同目录 `roles.json`，可用 `--roles` 指定受信任配置，替代单个 `--model`。
配置内容纳入状态绑定，旧状态请保留并另建目录。可用 `--codex`、`--pi` 指定启动器。
没有模型回退；CLI 不可用、超时或输出非法会阻塞任务。

- A/D 各自使用 Codex CLI `gpt-6.3-astra` + `max`，临时只读会话，禁用 shell，
  忽略用户配置。A 仅拆解已授权 DAG 节点为有序步骤，不改变依赖、授权、文件或检查。
- B/C 各自使用 Pi `deepseek/deepseek-flash`，不共享会话。B 只接收 A 的派单。
  Python 执行固定检查，失败直接退回；C 解读通过的检查、日志与 diff，可否决但不能覆盖失败。
- B/C 主动请求扩权或 B 补丁越界时，D 仲裁并记录 request/ruling。
  D 只能批准 owner 事先列出的资源，不能直接修改任务目标、签发补丁或豁免检查。
- 任务 `candidate_count` 默认 1，可设 1–4。各候选从同一 base 串行执行，分开工作树和证据。
  仅合格候选进入 D 独立百分制评分，拒绝或 critical/high 直接淘汰。按分数降序择优，
  同分取先派发者。仅赢家 checkpoint，见 report.json 的 rankings。无赢家按原预算重试；
  多方案重试从共同 base 重新派发，不合并失败补丁。协议或权限错误阻塞整组。

- 编排器提供 task、显式源码上下文、祖先 AGENTS.md、最近两次有界失败日志。
- Pi 返回单个 JSON `{"patch":"git unified diff"}`；不直接写源码或运行验证。
- D 返回 `approved`、`score`、`reason` 和结构化 `findings`；完整 diff 从任务 base 开始。
- Git 先解析补丁中的路径，再检查允许的精确文件名。不支持 glob、rename、binary patch、
  symlink、submodule 或 mode 修改。保护 tests、tools、validation、roadmap 和代理规则。
- Windows 路径拒绝尾随点/空格、设备名、反斜杠、冒号和 traversal；保护比较忽略大小写。
- worktree 隔离保护原工作区，不是 OS sandbox。Pi 运行时、全局模型配置、
  本地 validator/policy、编译器与候选程序均属于受信任的本地开发环境。
  此实现不能隔离恶意 Pi 安装、恶意构建脚本或候选可执行文件；不应作为运行不受信任代码的服务。

## Owner Charter：一次授权，按需启用

在 `assess` 或常规 `plan` 前，将以下可选字段放入已审阅的里程碑 JSON。示例只展示
字段结构，不是执行授权；仍须显式 `authorized: true`，替换完整 SHA 和任务 ID。

```json
{
  "owner_charter": {
    "baseline": "<完整 Git SHA>",
    "tasks": {
      "A201": {
        "extra_paths": ["render/GPUSceneRegistry.h"],
        "extra_checks": ["contract.rhi"]
      }
    }
  }
}
```

- `baseline` 必须匹配实际基线；同时使用 incremental 时两个 SHA 必须一致。
  已有合同、策略和授权内容绑定到状态目录。修改授权需新建状态，增量模式需重新评估。
- `extra_paths` 只能是该任务 `context_paths` 中尚不可写的精确文件名，保护路径始终禁止。
  `extra_checks` 必须是可信 policy 中尚未要求的检查 ID。两个数组可选其一；不支持通配符、
  取消检查、修改阈值、删除保护、合并或推送授权。无契约时不能自动扩权。
- B 或 C 返回 `{"escalate":"原因","requested":["精确路径或检查 ID"]}`。D 只能对整组请求
  作出裁决，不可添项。没有具体清单、越界或混合请求时不提供 approve 选项。
  基线复验不使用扩权；授权仅对正式执行生效。
- B 获批后原提案不落地，由 A 重新派单，本轮不占用修复次数。C 获批后保留原候选 SHA，
  重新执行全部必需检查和新增检查，失败照常阻塞或修复。新增检查不能被评分抵消。
- 每个执行节点 B、C 各最多批准一次，覆盖该节点所有候选及后续修复，不向兄弟切片传播。
  多方案在应用前先检查整批提案，避免中途授权时只写入一部分候选。
- `deny` 和 `owner_required` 阻塞当前节点及依赖，不影响独立任务；`resume` 不会重开这些裁决。
  状态和裁决在 SQLite 同一事务记录；查看 `report.json` 的 `arbitrations`、`report.md`
  以及对应目录中的 `request.json`、`ruling.json`。普通终审仍须独立通过。

## Codex 额度停工与复工

`run/resume` 在 A 开始新任务尝试前、D 每次评审和权限仲裁前，使用同一个 Codex
启动器的 [app-server](https://developers.openai.com/codex/app-server/) 调用
`account/rateLimits/read`，不通过推理探测额度。需要 ChatGPT 登录及可识别的
`codex` 桶（300 和 10080 分钟）。剩余按 100 减 usedPercent 计算。任一窗口
**剩余 ≤ 5%** 即停止 A/D，不再派发新批次。已派发的整批方案按原顺序完成 B 和 C，
遇到必须仲裁的工作则停在 D 前，不越权继续。检查不是预扣费，不能中断已发出的请求。

- 进入低额度等待时，独立的 Pi DeepSeek Flash 一次性设置 60–900 秒复查间隔。
  只提供窗口余量和重置时间，不提供项目、凭据或执行工具。Flash 不可用或输出无效时
  Python 每 300 秒复查。遇到更早的窗口重置，在服务端给出的时间后约 1 秒提前复查。
- Python 保持原进程和工作区锁，计时期间不再调用模型。仅当实际查询两个窗口均 > 5%
  才自动继续原调用，不重复已完成的 B/C。Codex 请求失败且重新查询发生等待时，
  恢复后最多补试一次。查询失败或窗口不完整时保持停工、定时重查，不猜测刷新时间。
- 等待时用相同参数执行 `status`，或查看状态目录下的 `quota.json`。
  `WAITING_QUOTA` 表示额度不足，`QUOTA_UNKNOWN` 表示查询不可用，`next_check`
  为 Unix 秒。这里只是最近一次快照，不代表进程仍存活。持续未知请检查登录和 CLI。
- `pause` 优先于自动复工。手动停止或主进程退出后必须显式 `resume`；
  不安装系统定时任务。重新启动适用原有中断恢复规则，可能重新验证已登记候选。
  新代码改变框架哈希，不能直接复用升级前的状态目录。

## 可选：对已授权切片复验现有实现

与离线 inventory 不同，以下命令会创建 detached worktree、执行可信 policy 命令，
向 Codex 和 Pi 发送授权源码及检查上下文，并消耗模型额度。仅对可信版本使用。
指定 inventory 中的完整 SHA；计划需显式 `authorized: true`，任务 ID 必须对应
inventory 的切片 ID。每项独立评估同一基线，不组合补丁、不代替依赖验收。

```powershell
python -B -m tools.agent.intake.assess --inventory out/intake-001/inventory.json --baseline <full-sha> --plan <authorized-plan.json> --policy <trusted-policy.json> --output out/assessment-001
```

预检缺失时直接 BLOCKED。A 在指定源码和上下文中给出覆盖程度、文件行号及剩余工作；
Python 校验行号并在基线运行必需检查。检查失败时不提交模型表决。通过后 C、D 分别独立
复核原始源码和检查证据，不接收 A 的结论。只有 A 判断完整、检查及 C/D 全部通过，
才建议 `SKIP_RECOMMENDED`。分歧标为 `RECONCILE`，不自动派发给 B。

查看 `assessment.json` 和 `runs/<id>/`。全部建议跳过时返回 0，其余返回 2。
该命令不发布 checkpoint、不自动修改正式任务状态，不代替里程碑 gate。
沿用额度等待及手动暂停；进程退出后需要在新目录重新评估，不支持 `resume`。

## 可选：从复验结果生成增量执行图

在 **assess 前**，由 owner 在授权计划顶层加入
`"incremental": {"baseline": "<完整 Git SHA>", "max_slices": 2}`。
不带该字段的旧计划仍走原调度；旧复验报告不能在补授权后复用。执行时 `--root`
必须是固定 SHA 的 checkout，不能只用另一个分支的远程引用代替。只使用可信本机证据。

```powershell
$inputs = @('--plan', 'approved.json', '--policy', 'validation/policies/local.json',
            '--inventory', 'out/intake-001/inventory.json',
            '--assessment', 'out/assessment-001/assessment.json', '--state', 'out/incremental-001')
python -B -m tools.agent.orchestrator plan @inputs
python -B -m tools.agent.orchestrator run @inputs
python -B -m tools.agent.orchestrator resume @inputs
```

`plan` 不调用模型，输出 `execution-graph.json`。每次启动重新校验基线、完整任务集合、
inventory、策略、角色及复验证据。中断的复验不能直接接管；若复验返回 2 但所有任务都有
结论，仍可预览。不要将执行图本身当作新的授权合同。

- `REUSE`：A 完整、原始检查和 C/D 证据复核通过且前驱全部复用，不调用 B、不伪造新 checkpoint。
- `IMPLEMENT`：A 明确缺失或部分完成，列出差距且存在实际 FAIL。按 A 给出的依赖顺序拆分，
  超出上限的步骤合并到最后一个节点。每个节点继承原范围、必需检查、候选数与修复预算，
  后一节点从前一节点的获胜 SHA 开始；最后节点沿用原任务 ID。上限 1–8，默认 1。
  增大上限也增加调用预算；若中间状态不能单独通过全套检查，请使用 1。
- 证据缺失或篡改拒绝启动。未知、分歧、平台不可用、多前驱需要合并、前驱改变后需要复验
  等情况挂起相应任务及其后继，不影响独立任务。报告保留原任务与生成节点的映射，
  存在挂起项时本地 gate 不会通过。切片不会扩大授权；不会自动合并或跨里程碑发布。

## 使用

从仓库根目录执行。状态与日志放在忽略的 `out/` 或仓库外目录。

```powershell
# 不调用模型：记录当前 checkout、工具路径、缺失测试源和平台待验状态
python -m tools.validation.cli audit --output out/agent-audit-001

# 不调用模型：检查合同和 policy，生成初始 SQLite 和报告
python -m tools.agent.orchestrator plan --plan roadmap/agent/pilot.json --policy validation/policies/local.json --state out/pi-agent-preview

# 查看状态/报告；pause 在当前任务尝试结束后生效
python -m tools.agent.orchestrator status --plan roadmap/agent/pilot.json --policy validation/policies/local.json --state out/pi-agent-preview
```

`pilot.json` 是未授权的 scope preview，`run/resume` 会拒绝它。它不启动 ImGui 重构。
正式任务由 owner 另存合同并设置 `authorized: true`，冻结精确源码范围和 required checks。
这与路线图要求的阶段授权一致；配置不是由模型生成或批准的。

```powershell
python -m tools.agent.orchestrator run --plan <approved-plan.json> --policy <trusted-policy.json> --state <new-artifact-directory>
python -m tools.agent.orchestrator pause --plan <approved-plan.json> --policy <trusted-policy.json> --state <same-directory>
python -m tools.agent.orchestrator resume --plan <approved-plan.json> --policy <trusted-policy.json> --state <same-directory>
python -m tools.agent.orchestrator report --plan <approved-plan.json> --policy <trusted-policy.json> --state <same-directory>

# 单独验证：只接受干净的已提交候选 checkout，输出目录不能复用
python -m tools.validation.cli run --root <clean-worktree> --policy validation/policies/local.json --case architecture.rhi --output <new-evidence-directory>
```

每次模型调用默认 300 秒，可通过 `--timeout` 设置为 1–3600 秒。源码上下文最多
192 KiB，总 prompt 最多 256 KiB，补丁最多 1 MiB，单次调用日志阈值 16 MiB。
日志大小轮询会有短暂超量；超时结束只清理当前进程组/Windows kill-on-close Job。
修复最多三次，同一失败 fingerprint 最多两次。第一版没有货币或供应商 token 硬配额；
需要该限制时应使用 provider 侧独立账户/配额，不能把这些输入和时间限制称为费用上限。

## 失败恢复与独立任务调度

在原任务中设置 `"max_repairs": 3, "same_failure_limit": 2, "max_replans": 1`
可启用 D 的恢复决策。三个字段均为整数，`0 <= max_replans <= max_repairs <= 3`，
`same_failure_limit` 为 1 或 2。默认 `max_replans: 0` 保留普通修复，不额外调用 D。
增量模式需在基线复验之前设置，预算按生成的执行节点计算。

所有候选均未通过检查、C 或 D 时，先排除环境阻塞和已达上限的失败。
仍有修复与重规划额度时，D 阅读失败摘要、日志尾部和当轮派单，选择：

- `repair`：沿用普通修复，单候选在失败提交上继续；多候选仍从公共 base 开始。
- `replan`：消耗一次重规划名额，在原任务 base 新建独立工作树，保留原失败现场。
  A 根据 D 的诊断重新派单，拒绝与上一轮完全相同的派单。所有必需检查和独立评审重新执行。
- `stop`：当前授权下无安全解，阻断该节点及其后继。

重规划消耗原有修复预算，不改变检查、文件权限或依赖。D 的恢复决策不是验收；
普通修复不消耗重规划名额，因此 D 的恢复调用数可能大于 `max_replans`。
达到修复上限、同类失败上限或 D 停止时，`resume` 不重新开启，必须重新审阅并使用新状态。
模型调用失败、协议错误、脏工作树或权限仲裁不按普通源码失败处理。

独立的首次执行优先于失败重试，重试按失败先后排队。每次产生 checkpoint 后，
重新探测仅因启动预检缺失而阻塞的任务；条件恢复则自动入队。没有其他任务可推进时
返回 2，不持续轮询环境；环境修复后用 `resume`。不绕过实际依赖、审批或平台门禁。
查看失败目录的 `recovery.json`、`report.json` 的 `recovery` 字段和 `report.md`，
可追踪每轮决策、阻塞原因及尚未完成的直接前驱。

## 状态、恢复、证据与 Gate

SQLite 保存任务状态、base/candidate、worktree、尝试次数和事务化事件。
同一状态目录有 OS 文件锁，避免同时执行两个编排器。计划、policy、base SHA 或
框架/边界检查器 hash 变化，拒绝复用状态目录。

验证/审查阶段中断后 `resume` 对同一 candidate SHA 重新执行所有 required checks 和审查，
不重新调用实现会话，不复用可能过期的 evidence。`VERIFIED` 到 ref 创建之间的中断也走重新验证。
实现/补丁应用期间的脏 worktree、丢失 worktree、Git 与 SQLite 之间尚未登记的 commit
需要人工检查；不会自动 reset、删除、回滚或悄悄采用未知修改。Pi 原始 session 不续接，
恢复依赖磁盘合同、候选提交、日志和新的独立会话。

每次尝试保存 `task.json`、补丁、实现/审查 transcript、每个 check 的实际 argv、
退出码、耗时、环境、`result.json`、日志 hash，以及成功执行阶段的 `manifest.json`。
Gate 只接受全部必需 checks 的 PASS、匹配的 SHA/policy、完整的文件 hash、
结构化且无 critical/high finding 的独立审查；SKIP/NOT_APPLICABLE 不替代必需项。
checkpoint 使用 `refs/agent-checkpoints/...` 保留候选提交；不合并、不 push。

当前调度器可以检测一般 DAG，但代码任务只支持最多一个前驱。分支汇合需要明确的集成任务；
不会自行 merge。不同 ready 任务串行执行，一个任务阻塞不阻止无依赖任务。
Local Gate 与完整路线图/平台 Gate 分开；后者在第一版始终 PENDING。

## 当前验证覆盖与缺口

| 路线图 | 已实现 | 尚未验收 |
|---|---|---|
| M00 | checkout/工具/preset/缺失测试源 inventory | 真实 Vulkan baseline、资产/驱动清单、GPU 工具探测 |
| M01 | argv runner、preflight、超时、hash、日志、边界检查、CMake driver | Vulkan runbook marker/顺序验证与真实 runtime |
| M02 | 没有替代真实 GPU 的假 PASS | GPU readback、图像/PFM/temporal baseline 与比较 |
| M03 | SQLite、DAG、worktree、范围 guard、有限重试、恢复 | 分支汇合、实现 commit 登记崩溃窗口自动协调 |
| M04 | Pi 1.9.1 调用 `deepseek/deepseek-flash` 完成合成标签规范化任务。首轮受控缺陷触发断言失败，修复后同一断言通过，独立 Pi 会话批准候选 `dc54043`，本地 Gate 为 PASS。运行记录位于本机 `out/pi-live-4eeafd04/state/report.json` | MGIPV2 渲染工程 Pilot 的构建、GPU 与图像验收 |
| M05 | 独立 reviewer 调用与严格本地 gate | OS 隔离 validator、全平台 milestone gate |
| M06/M07 | 明确的平台 PENDING 状态 | 远程/真机 workers、RenderDoc/Superluminal、性能 Gate |
| M08 | JSON/Markdown 报告与 evidence manifest | 自动 artifact 保留/清理与完整阶段报告 |
| M09 | 未授权 Pilot 合同示例 | 真实 ImGui 重构及 GPU/图像验收 |

本次 audit 发现 CMake 引用的既有测试源未在 checkout 提供，当前 shell 未加载 `cl`，
preset 使用旧机器的绝对路径。CMake driver 用独立 `-B` 覆盖输出路径，
不会改写现有 preset。示例 policy 把未接通的 Vulkan/image checks 明确置为 BLOCKED；
不能通过删除这些 required checks 来验收 Pilot。

工具层没有改动 RHI/后端/Renderer/shader，不新增 native API、GPU 同步或资源生命周期行为。
没有对 Metal、D3D12、Android、iOS 或 Vulkan runtime 发布验证结论。

## 自测

无需安装 pytest；使用标准库 unittest。模型调用由测试替身模拟，Git 与 SQLite 为真实临时实例。

```powershell
New-Item -ItemType Directory -Force out/agent-test-temp | Out-Null
$env:TEMP = (Resolve-Path out/agent-test-temp).Path
$env:TMP = $env:TEMP
python -m unittest discover -s tests/agent -v
python tools/check_rhi_boundary.py --root .
```

测试范围包括 DAG/状态、权限路径、超时/失败、环境缺失、输出缺失、证据篡改、
过期 SHA、必需项缺失、阻塞 Review、实际补丁应用、失败修复、完整 diff 审查、
checkpoint、原工作区保护，以及中断后对同一 SHA 恢复验证。
