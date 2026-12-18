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
| A109–A110 | 管线创建已迁至 `RendererPipelines`，IBL 元数据由 `SceneAssetResources` 持有。ImGui pass 已独立 | 帧绑定和目标格式仍由 `RenderDevice` 提供，待独立链接和运行验证 |
| A111–A112 | `A111 pairs=128 rounds=2`、`A112 pixels=256`、`A110 HEADLESS_OK` | 专项析构顺序断言；其他后端已移出本阶段 |

## 剩余工作（按可验证性排序）

0. **已完成**（2026-12-14）：事务/上传路径的 barrier 缺陷（ErrorLog E-009，`VUID-VkMemoryBarrier2-srcAccessMask-03905`）已由 `runtime.bound.transaction` 门禁发现并修复（`137e0e0`），修复后 `image.bound.vulkan` 仍逐字节一致，说明未改变渲染结果。
1. **A102–A104 设备丢失注入**：在 RHI 层提供仅测试使用的丢失注入点，用例断言提交令牌不提前完成、资源不提前退休。
2. **A105–A106 跨队列上传**：用 transfer 队列提交一次上传，断言 graphics 侧读到数据且退休按同队列令牌判定。
3. **A107 最小化**：resize 已由 `runtime.bound.resize` 覆盖；仍需驱动零尺寸（最小化）路径并断言不创建 0×0 swapchain、恢复后能继续出帧。
5. **A108 Legacy 消费方**：把逐个仍传原始帧索引/槽位的调用点改为 `FrameContext`，以 `architecture.runtime_boundary` 与编译为准。
6. **A109–A110 收尾**：帧绑定已按作用域拆分，待补充独立链接验收。

### A109 / A315 代码迁移记录（待验证）

`GPUDrivenRenderer::initRendererPipelines` 选择深度、GBuffer、阴影、前向、调试及计算管线，持有并销毁 `PipelineResources`。`RenderDevice::prepareRasterBindings` 创建逐帧参数表并返回布局与格式。布局为借用句柄，必须覆盖管线使用期。IBL 文件元数据在上传录制前加载，GPU 贴图仍由渲染器管理。

集中验证时覆盖窗口与无窗口初始化、各后端管线布局、缺失环境贴图、重建和关闭。此记录不代表构建或运行通过。
7. **A111–A112 生命周期**：补一组析构顺序断言（先排空上传与帧槽，再释放外部 Surface，最后销毁 Device）。

已移出本阶段（Phase 3 记录）：macOS Metal 4 运行、D3D12 运行。后者在本机仍卡在 `D3D12 sampler descriptor heap exhausted`，属实机缺陷而非配置问题。

## 历史记录

`533d55d` 基底上的 macOS Metal Release 结果是本阶段早期证据，按原口径保留但不再作为 Gate 条件。`out/p01/…` 等目录属于那次运行，不能记到当前提交上。

## A316–A318 资源所有权迁移（代码已实施，尚未验证）

| 资源 | 所有者 | 回收与发布 |
| --- | --- | --- |
| 材质参数表和布局 | `SceneAssetResources` | 关闭时先表后布局，再释放采样器 |
| 场景、相机、绘制和剔除绑定 | `RenderDevice` 组合的光栅和剔除 `ArgumentTableOwner` | 按帧槽持有表，布局跨槽共享，管线释放后统一清理 |
| 临时参数表 | 每个帧槽的 `temporaryBindings` | FrameScheduler 确认该槽提交完成后回收，关闭时清理最后一批 |
| 光照、屏幕空间、排序、透明可见性 | 各模块的 `ArgumentTableOwner` | 模块负责清理，SSR 按槽缓存并在槽可复用后更新 |
| RT、SHaRC、参考渲染 | 各自模块直接持有 | 创建方显式释放，不进入设备级重复清理清单 |
| AO、SSR、阴影图集、RTGI 和反射目标 | `PersistentRenderTargets` | 首次分配、完整尺寸变化、仅追踪比例变化、关闭。仅比例变化沿用原有设备等待 |
| 场景颜色、速度、Bloom 和 GBuffer 实体 | `SceneResources` | `FrameHistory` 仅跟踪物理句柄及布局，不销毁这些图像 |
| 上一帧深度和法线 | `TemporalSurfaceHistory` | 录制产生待提交标记，提交后发布，放弃录制撤销标记 |

`FrameHistory::Attempt` 保留相机、抖动、Hi-Z、TAA、MetalFX 和参考累积的 CPU 快照。帧未提交时恢复快照。提交成功后按实际写入决定历史有效性和 TAA 奇偶性。漫反射和反射分别记录降噪写入，使用已提交的光照键。相机跳变由 `RenderParams::cameraCutSerial` 标识，调用方在离散切换时递增，连续运动时保持。内容失效保留物理布局。更换纹理代际时按新建图像的 General 状态开始，设备关闭时清空代际记录。

### 待集中验证

- 使用 `DEMO_RUNTIME_REGRESSION_TESTS` 构建 `frame_history_tests`，覆盖放弃、跳过、成功提交、换代和设备重建。运行 GPU-driven Python 契约、RHI 与 Pass 边界检查。
- 在 Vulkan validation、D3D12 Debug Layer 和 Apple Metal 环境分别核对多帧重叠、提交失败、Present 失败、窗口与无窗口关闭、同一帧槽重用和描述符释放顺序。
- 对照固定相机与跳切序列，覆盖 TAA / MetalFX 切换、RTGI 比例变化、奇偶尺寸调整、反射启停、光照变化和参考累积。记录各平台实际覆盖范围。
