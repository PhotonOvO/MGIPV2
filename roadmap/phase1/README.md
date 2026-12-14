# Phase 1 运行时提取

## 验收口径（2026-12-14 起）

本地验收的参考后端为 **Windows x64 / Vulkan 1.4 / MSVC Debug**，验收目标是**运行时提取完整性**，不再要求 macOS Metal 或 D3D12 的运行证据。跨后端运行与画面 parity 属于 Phase 3，证据在该阶段的文档里单独记录，不参与本阶段判定。

本阶段 Gate = 一次状态目录内的串行链满足全部下列条件，`verify` 返回 0：

| 检查 | 作用 | 现状 |
| --- | --- | --- |
| `build.project` | Ninja `all` 全工程构建，产物、CMakeCache 与生成 shader 一并指纹 | 通过（约 100–130 s） |
| `architecture.rhi` | `tools/check_rhi_boundary.py`，公共层不得泄漏后端类型 | 通过，baseline 缺失警告保留 |
| `architecture.runtime_boundary` | GPURuntime / FrameContext / FrameScheduler / UploadManager / TransientAllocator 直接依赖与 `waitIdle` | 通过 |
| `architecture.pass_boundary` | `render/passes` 不得回读渲染器绑定环境 | 通过；`renderer_deref 318/319`、`renderer_include 29/30`、`binding_getter 0/0` 为棘轮上限 |
| `architecture.imgui` | ImGui pass 不得依赖 `GPUDrivenRenderer` | 通过 |
| `contract.gpu` / `contract.rt` | GPU 源码合同、RT 信号合同 | 通过（31 项 / 5 项） |
| `build.runtime.regression` | 以 `DEMO_RUNTIME_REGRESSION_TESTS=ON` 编译 8 个 `tests/render/sm01_*` | 通过（约 100 s） |
| `test.runtime.regression` | 运行上述 8 个用例，工作目录在检查输出内 | 通过（约 110 s） |
| `image.bound.vulkan` | 绑定本次 `build.project` 的隐藏窗口 Sponza 第 39 帧，与批准参考零容差比对 | 通过（约 10–13 s） |
| `runtime.bound.transaction` | 同一 `build.project` 上的隐藏窗口事务运行（`--editor-transaction --registry-check`） | 通过（约 41 s） |
| `runtime.bound.resize` | 隐藏窗口上驱动两次尺寸变更，要求每个 client 尺寸都出现一次 swapchain 重建 | 通过（约 17 s） |

`image.bound.vulkan` 在本阶段只作**变化检测**：它证明候选没有改变画面，不证明画面正确。当前批准参考 `ed7c1f65…` 记录的帧右区发黑且左墙呈切片状，成因见 `investigations/2026-12-14-windows-vulkan-sponza-dark/`（已排除回读、隐藏窗口、缺失几何，剩光照项未验证）。换参考图必须同时更新 `validation/policies/windows.json` 里的哈希。

运行前先执行 `python -B -m tools.agent.gates --policy validation/policies/windows.json --state <新目录>`，它会用候选提交建独立 worktree 把上表跑一遍；任一非 PASS 即非零退出。授权合同前不做这一步，会等到整条链跑完才发现门禁本身写错。

状态目录与批准参考放在仓库外：`F:\Temp\mgif-agent`（参考图、脚本）与 `G:\Temp\mgif-agent`（状态目录）、依赖缓存 `G:\Temp\mgif-deps\cache`。候选 worktree 不含 `resources` 子模块，需要场景的检查从 `MGIP_RESOURCES` 暂存。

## 逐项状态

| 编号 | 现有证据（Windows Vulkan） | 尚未闭环 |
| --- | --- | --- |
| A101 | `runtime.bound.transaction` 通过：重命名/撤销/重做发布帧、Save As 重载语义、GPU 场景读回七种用例全部核对 | 多后端已移出本阶段 |
| A102–A104 | `sm01_present_failure`：`A103 REBUILD_REQUESTED` + `A103 READBACK_OK submission=1`，提交在 Present 失败后保留 | **设备丢失注入**未覆盖 |
| A105–A106 | `sm01_upload_retirement` `A105 words=32`；`sm01_transient_slots` `A106 capacity=4096`；事务门禁核对了 registry 上传字节（initial 704 / transform 176 / disjoint 352 / swap 176 / growth 11440 / retry 352）与 `[SceneResources] mesh_bytes=336 retired=6` | 跨队列上传 |
| A107 | `sm01_presentation_optional` `A107 headless=1 rebuild=1`；`Presentation::rebuild()` 已加 headless 守卫；`runtime.bound.resize` 在隐藏窗口上把 1280×720→1264×681、1600×900→1584×861 两次 client 尺寸变更驱动出两次真实 swapchain 重建，validation 层静默 | 最小化（零尺寸路径） |
| A108 | `sm01_frame_context` `A108 ROTATION_OK`（槽轮转与提交身份） | Legacy 消费方迁移到 FrameContext |
| A109–A110 | ImGui pass 已与 `GPUDrivenRenderer` 解耦（`architecture.imgui` 通过） | `RenderDevice` 仍持有管线资源与 ImGui；缺独立链接验收 |
| A111–A112 | `A111 pairs=128 rounds=2`、`A112 pixels=256`、`A110 HEADLESS_OK` | 专项析构顺序断言；其他后端已移出本阶段 |

## 剩余工作（按可验证性排序）

0. **已完成**（2026-12-14）：事务/上传路径的 barrier 缺陷（ErrorLog E-009，`VUID-VkMemoryBarrier2-srcAccessMask-03905`）已由 `runtime.bound.transaction` 门禁发现并修复（`137e0e0`），修复后 `image.bound.vulkan` 仍逐字节一致，说明未改变渲染结果。
1. **A102–A104 设备丢失注入**：在 RHI 层提供仅测试使用的丢失注入点，用例断言提交令牌不提前完成、资源不提前退休。
2. **A105–A106 跨队列上传**：用 transfer 队列提交一次上传，断言 graphics 侧读到数据且退休按同队列令牌判定。
3. **A107 最小化**：resize 已由 `runtime.bound.resize` 覆盖；仍需驱动零尺寸（最小化）路径并断言不创建 0×0 swapchain、恢复后能继续出帧。
5. **A108 Legacy 消费方**：把逐个仍传原始帧索引/槽位的调用点改为 `FrameContext`，以 `architecture.runtime_boundary` 与编译为准。
6. **A109–A110 收尾**：把管线资源与 ImGui 从 `RenderDevice` 拆出，并新增独立链接验收（候选不得通过 `RenderDevice` 传递持有后端内部类型）。
7. **A111–A112 生命周期**：补一组析构顺序断言（先排空上传与帧槽，再释放外部 Surface，最后销毁 Device）。

已移出本阶段（Phase 3 记录）：macOS Metal 4 运行、D3D12 运行。后者在本机仍卡在 `D3D12 sampler descriptor heap exhausted`，属实机缺陷而非配置问题。

## 历史记录

`533d55d` 基底上的 macOS Metal Release 结果是本阶段早期证据，按原口径保留但不再作为 Gate 条件。`out/p01/…` 等目录属于那次运行，不能记到当前提交上。
