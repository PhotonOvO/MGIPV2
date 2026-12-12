# Headless Rendering Harness（历史归档）

**本计划已停止执行。** 当前流程见 [Agent 验收说明](../../AGENT.md)。保留 H00 隐藏窗口和 H01 完整构建与候选绑定。以下依赖图和未完成项仅记录历史，不再约束后续重构。GPUHarness 与 RenderHarness 仅可显式构建。

**里程碑 ID 为 HEADLESS。** H00–H09 独立规划、授权、记录证据和验收。沿用 Agent 的 M00–M09 和架构的 A/B、AR-M 编号。这里只规定交付顺序和验收条件，不授予执行、修改基线或合并权限。

**H01 本机 Metal 证据已复核，阶段审批待完成。** 独立候选 `768be34` 以完整默认目标构建并运行隐藏窗口截图。该候选只包含退出标记改动，不包含 PILOT-001。M09 原有的 Metal smoke 和图像验收仍阻塞。AR-M00 仍需固定 A002 参考图和 A003 性能口径。H02、H03 已先行开展本机技术验证。

## 执行顺序

```mermaid
flowchart TD
    Agent[Agent Execution Framework] --> H01[H01 完整工程构建与候选产物绑定]
    H00[H00 隐藏窗口截图] --> Legacy[AR-M00 Legacy Rendering Baseline]
    H01 --> Legacy
    Legacy --> H02[H02 GPUHarness]
    H02 --> H03[H03 GPURuntime Extraction 与 Presentation 分离]
    H03 --> H04[H04 Headless RenderHarness]
    H04 --> H05[H05 Legacy 与 Headless 等价验证]
    H05 --> H06[H06 多帧与中间数据导出]
    H06 --> Scene[AR-M02 GPU Scene / Pass Migration]
    Scene --> Renderers[AR-M03 至 AR-M05 Three Independent Renderers]
    Renderers --> Cleanup[AR-M06 至 AR-M07 应用整理与验收]
    Cleanup --> Research[Autonomous Rendering Research]
    H06 --> H07[H07 Pi 自主调用及视觉诊断]
    H05 --> H08[H08 自动 Benchmark 与性能回归]
    H04 --> H09[H09 Android / iOS 真机 Worker]
    H07 --> Research
    H08 --> Research
    H09 -. 真机专项 .-> Research
```

P0 的出口是 H01–H06 按授权平台通过。H07–H09 可按依赖并行，分别限制自主诊断、性能结论和真机验收。保留 M09 的必需检查和原有架构授权边界。单个任务的 checkpoint 不代表阶段已获批准。

## 交付与验收

| 阶段 | 优先级 | 交付物 | 必须提供的证据 |
|---|---|---|---|
| H00 | 已有基础 | Hidden Window 自动截图 | 固定场景、相机、帧序列、PNG、metrics、日志与正常退出。明确记录窗口和 Swapchain 仍存在 |
| H01 | P0 | 完整工程构建与候选产物绑定 | 每个候选及最终 SHA 配置并构建默认全部目标，核对链接产物。实际运行的可执行文件、shader 和资产与构建清单一致，旧二进制或篡改样本必须失败 |
| H02 | P0 | 独立 GPUHarness，无窗口 Compute Readback | 用现有公共 RHI 完成 Upload → Dispatch → Submit → Readback，逐元素对照 CPU 结果。无需 Renderer、Scene、Window、Surface、Swapchain、ImGui。错误结果、过早复用和超时必须被拒绝 |
| H03 | P0 | GPURuntime 与 Presentation 分离 | A101–A108、A111/A112。将 H02 相同 workload 迁至 Runtime，复验 CPU/GPU 一致性、slot 重用、abandon、提交成功后 Present 失败、资源退休。Legacy 交互路径继续通过 |
| H04 | P0 | 独立 RenderHarness，无窗口 Graphics | 复用 A501–A503 旧管线适配和 A612 的无窗口部分。显式传入输出尺寸、格式和色彩空间，输出离屏 PNG/PFM。验证未初始化窗口、Surface、Swapchain、ImGui、Editor，Acquire 和 Present 调用均为零 |
| H05 | P0 | Legacy 与 Headless 图像等价验证 | 同设备、后端、构建配置、资产、场景、相机、dt、seed、画质和帧号下比较两条路径相同的 UI 合成前输出。提交参考图、候选图、差异图和受保护阈值。黑图、NaN、错帧和超差样本须失败 |
| H06 | P0 | 多帧、Signal、Buffer 导出 | 覆盖静止、运动、停止、camera cut、resize。至少验证一条历史信号与一组可见 ID 或 Indirect Args，记录 frame、slot、提交身份、内容有效性和布局。无请求时不强制导出或增加常驻调试资源 |
| H07 | P1 | Pi 自主调用及视觉诊断 | Pi 能从失败证据定位帧、按需导出中间结果并发起复验。模型诊断引用 evidence ID，确定性检查失败时不得由模型改判 |
| H08 | P1 | 自动 Benchmark 与性能回归 | B105–B112、M07。同设备同负载 Release 重复 A/B，关闭额外导出和验证开销，保存原始样本、分位数和方差。波动过大保留 INCONCLUSIVE，分开报告有无 Present |
| H09 | P1 | Android / iOS 真机 Worker | B113、M06。Android Vulkan 分列 Adreno/Mali，iOS Metal 4 单列。各自回传构建、部署、设备、运行和退出证据。保留移动应用生命周期，缺设备不得用桌面结果替代 |

### 与重构批次的交接

- **AR-M00** 在 H01 后用 H00 建立 A001–A007 和最低限度的 B101–B108 基线。A002 的图像与阈值需批准，A003 在结构迁移前保存可比性能样本。H08 负责后续自动化。
- **AR-M01** 先做 H02 的最小 RHI 用例，再以 H03 提取 Runtime。H04 通过 Legacy Adapter 复用当前渲染管线，无需先完成三个 Renderer。若设备初始化要求 WSI，先记录并解决对应后端的显式 capability 缺口，不用隐藏窗口代替。
- **AR-M02** 在 H05/H06 通过后开始依赖图像与数据等价性的迁移。H06 先读现有 Legacy 数据，不要求预先实现 A201 或 A301。后续每条迁移复用同一套检查。
- **AR-M03–AR-M07** 按 Renderer 和后端分别验证。保留交互窗口、UI、Present、Frame Generation 专项测试。删除 Legacy 前仍需 A510–A512 的保留功能清单、平台证据和独立授权。

## 共用 Gate

1. **构建**。接受 CMake 增量构建完整默认目标图，要求成功链接 Demo 及当期已引入的 Harness。单文件、单翻译单元或只编译被修改目标仅供诊断。CTest 和 GPU runtime 分列，缺失必需测试不能记为通过。
2. **产物**。固定 base/candidate SHA、dirty 状态、工具链、平台、配置、完整命令、退出码、程序与依赖哈希。每次尝试独立目录。运行前后核对产物，修复生成新候选时重新验证。H01 须演练修改无关翻译单元导致链接失败、替换旧 Demo、缺失 shader 三种负例。
3. **生命周期**。按真实 SubmissionToken 完成证据读取和回收。禁止将末帧截图的设备级等待带进常规逐帧路径。录制放弃不发布状态或 History，已提交工作即使 Present 失败也必须退休。
4. **退出**。现有 Demo 每进程默认总时限 180 秒，完成后退出时限 30 秒，先到者生效。新 Harness 使用等价的 workload 完成、资源释放开始、释放完成和进程退出证据。缺标记、超时、析构异常或非零退出均失败，即使图像已写入。记录最后阶段、耗时、退出码或信号。仅凭超时不能判定 GPU Hang。
5. **交付**。各 H 阶段单独列出任务、候选 SHA、检查结果、运行命令、产物清单、证据索引、独立审查、阻塞项和恢复点。平台或能力缺失保留 BLOCKED/PENDING，只有预先批准的不适用项可以排除。

## 当前证据索引

| 本机证据 | 已观察到 | 适用范围 |
|---|---|---|
| `out/shutdown-check/metal/result.json`、`runtime.log` | Sponza 8/24/8，1920×1080，第 39 帧，Metal Release，正常退出 | H00 隐藏窗口，不能证明真正 Headless 或参考图已获批准 |
| `out/run-pilot-001/report.json` 和对应任务 manifest | 候选 `04b3b29` 的 build.project 通过，阶段仍 BLOCKED | H01 已有构建基础，尚缺同候选运行绑定 |
| `out/h01/integration/manifest.json`、`out/h01/tests-final.log` | H01 隔离候选完整构建，613 步，核对 241 个 shader 产物和 52 个资源，Metal 40 帧正常退出，23 项 Agent 测试通过 | macOS Release 本机验证，未覆盖 Windows、移动设备、API Validation 或画质等价 |

H01 本机复核命令和固定摘要如下。

```sh
python3 -B -m tools.validation.verify --output out/h01/integration \
  --sha 768be341f6cdc2ebd72665c70c14133bee6af675 \
  --expected 6addfe3b73b93b96cdee80d4ea56c352f3d39f344417e50bfc8c2bddda98124e
```

证据目录保留在仓库外或被忽略的 out 下。以上均为历史样本，不能作为新候选的通过记录。详见 [Agent 操作说明](../../AGENT.md)、[Phase 0](../phase0/README.md) 和 [AR-M02 草案](../slices/AR-M02-draft.md)。

### H02 本地技术验证

macOS Metal 4 / M3 Ultra，工作树增量 Release all 构建，复用生产 Slang 双调排序。运行证据位于 `out/h02/metal-01/result.json`，提交 token 1、2 各验证 128 对键值。第二进程的受控回读错误在 round=1、index=0 处被拒绝。运行方式见 [AGENT.md](../../AGENT.md)。这是先行的无窗口 Compute 验证，未替代 AR-M00 审批、候选提交封存和其他后端验收。

### H03 第一阶段，帧调度与上传生命周期

`render/GPURuntime.h` 借用 Device，按调用方指定的槽数管理 FrameScheduler 和 UploadManager。Legacy 仍根据 Swapchain 选择槽数并处理 late acquire 和 Present。GPUHarness 使用一个槽，先放弃空录制并检查队列头和槽 token，再提交原 H02 两轮计算。上传数据仍由测试自行管理 staging。

本机 Metal Release 全工程增量构建见 `out/h03/build.log`。无窗口回读和负例见 `out/h03/compute/result.json`。Legacy 隐藏窗口退出见 `out/h03/legacy/result.json`，Sponza 第 39 帧与 H01 参考图逐像素一致，见 `out/h03/compare/metrics.json`。该对照不覆盖 H05 无窗口 Graphics。（本段为 H03 第一阶段历史记录；后续阶段见下。）

### H03 第二阶段，Presentation 分离与失败路径

`render/Presentation.h/.cpp` 把 Surface/Swapchain、图像 acquire/present 和逐图像状态从 `RenderDevice` 中拆成独立的 `Presentation`。它可与 `GPURuntime` 分开创建：没有 Swapchain 时 `headless()` 为真，`acquire()` 返回 false、`present()` 为 no-op 成功，因此 Compute/Copy/Readback 不需要窗口、Surface 或 Swapchain。`RenderDevice` 只持有 `Presentation` 并委托 acquire/present；`endFrame` 先提交后 Present，Present 失败只设置 rebuild 标志，不回滚已提交的 SubmissionToken。无 Swapchain 时仍不创建任何 WSI 对象。

GPUHarness 在原有两轮排序后新增一个失败阶段：用仅实现 `rhi::Swapchain` 接口的 `FailingSwapchain` 让 `present()` 返回 out-of-date，验证 acquire 成功、提交 token 有效、Present 报告 rebuild、提交仍可完成；同一阶段在提交后立即销毁被 copy 使用的 buffer，再等待 token、`collectGarbage()` 并回读，证明资源退休不早于 GPU 完成。日志标记为 `present-failure token=N status=rebuild` 与 `retire-in-flight reclaimed token=N`，`tools/validation/compute.py` 要求二者 token 一致且晚于第二轮提交。

`GPURuntime` 现同时提供借用（`init`，`RenderDevice` 使用）和拥有设备（`initOwned`）两种初始化。GPUHarness 改用 `initOwned`，由 Runtime 自己初始化并持有 `rhi::Device`（以及其队列）直到 `shutdown()` 排空两个 ring 后再释放，日志输出 `owns-device=1`；这落实了 H03/A101 在独立无窗口路径上的 Device/Queue 所有权。`RenderDevice` 仍借用其设备，整体所有权迁移属于 AR-M01 的剩余工作。

同一 GPUHarness 进程还覆盖了 A105/A112 的其余路径：`runGraphics` 在 16×16 `rgba8Unorm` 离屏目标上执行一次 render pass（fullscreen triangle 采样统一色 2×2 源纹理），再 `copyTextureToBuffer` 回读并逐像素校验（`graphics submitted token=N draw=fullscreen-triangle`、`graphics verified pixels=256`）；`runUploadManager` 用 `UploadManager::stageAndExecuteTransfer` 把 128 字节 host pattern 经独立 staging ring 上传并用其自身 `flush(true)` 同步，再经 frame ring 回读校验（`upload-manager staged-bytes=128 token=N verified`）。这些阶段都不创建窗口/ Surface / Swapchain。

A106：`TransientAllocator` 已从 `RenderDevice::FrameUserData` 移入 `FrameScheduler::FrameSlot`。`beginFrame()` 在该槽 token 完成后 reset 其 per-slot 环形；`shutdown()` 在释放设备前排空并销毁。`RenderDevice` 经 `frameScheduler.transientAllocator(index)` 使用同一分配器，Legacy 第 39 帧仍逐字节一致。GPUHarness 校验容量、两次分配不重叠、reset 后复用偏移 0，以及 destroy/init 扩容到 4096（`transient-allocator capacity=4096 reuse-offset=0 verified`、`transient-allocator growth-from=256 to=4096 verified`）。

A108：新增 `render/FrameContext.h`，只携带 `device/queue/commandBuffer/frameIndex/submission`，不含 GBuffer/Scene/材质/FeatureSettings。`GPURuntime::frameContext(commandBuffer)` 在录制期填充，harness 断言其 `frameIndex`/`commandBuffer`/`device`/`queue` 与 recording 帧一致（`frame-context index=0 valid=1`）。

本机 Metal 4 / M3 Ultra Release 证据：全工程默认目标构建通过；无窗口 Compute/Copy/Graphics/Readback、负例、Present 失败、资源退休、`owns-device=1`、UploadManager staging、TransientAllocator 复用/扩容与 FrameContext 见 `out/h03/compute-9/result.json`；Legacy 隐藏窗口正常退出见 `out/h03/legacy-8/result.json`，Sponza 第 39 帧与既有 H01 参考图逐字节一致（`76dc0c24…16e4b3`），见 `out/h03/compare-8/metrics.json`。仍未完成：AR-M00/A002 基线批准与独立审查；H03 仍未正式验收。

### H04 第一阶段，独立无窗口 RenderHarness

新增独立可执行 `RenderHarness`（`tools/harness/RenderHarness.cpp`），只依赖 `GPURuntime`/`Presentation`/公共 RHI，不创建窗口、Surface、Swapchain、ImGui 或 Editor。它显式接收 `--width/--height/--format/--colorspace/--output`：`rgba8unorm` 输出 PNG（可选 sRGB 编码），`rgba16sfloat` 输出线性 PFM。画面为离屏 render pass 的 fullscreen triangle，回读后逐像素校验并写出文件；运行期日志固定输出 `wsi window=0 surface=0 swapchain=0 imGui=0 editor=0` 与 `present acquire=0 present=0`（`Presentation` 为 headless，acquire/present 计数保持 0）。

这是 H04 的第一阶段：无窗口 Graphics、显式输出尺寸/格式/色彩空间、PNG/PFM 与零 WSI 契约已打通。尚未完成的是 H04 的主体——“通过 Legacy Adapter 复用当前渲染管线”：需要 `RenderDevice`/`GPUDrivenRenderer` 的无 Surface 初始化与场景加载路径。该适配是 H05（Legacy vs Headless 图像等价）、H06（真实 Signal/Buffer 导出）和 H08（真实渲染负载 Benchmark）的前置。

证据：`tools/validation/render.py` 依次运行 LDR/HDR 两次并校验标记、退出码、PNG 非黑/尺寸与 PFM 头/像素，见 `out/h04/render-2/result.json`；全工程默认目标构建通过，`RenderHarness` 随 `all` 构建。


### H04 第二阶段，Legacy 管线的无 Surface 初始化

`RenderDevice` 拆出 `initDeviceBackend()` 与 `initCommonResources(imageCount, initUi, window)`，新增 `initHeadless(extent, format)`/`shutdownHeadless()`：跳过 Surface、Swapchain 与 ImGui，用显式 extent/format 建立 frame ring、SceneResources、IBL/CSM/DDGI 与全部 pipeline。`GPUDrivenRenderer` 同样拆出 `initRendererResources()`，新增 `initHeadless()`/`shutdownHeadless()`，并在 headless 下禁用 PresentPass 与 ImGuiPass。`RenderHarness --legacy-device` 已验证完整管线集在无 WSI 下初始化、录制一帧并 dump `outputTextureImage`；Legacy 隐藏窗口第 39 帧仍逐字节一致（`76dc0c24…16e4b3`）。

`--legacy-device` 随后用 `GltfLoader` 加载 `resources/GLTF_Sponza/sponza.gltf`，经 `uploadGltfModel` 上传后调用 `render()`，dump 出 64×48 的非黑 Sponza 输出（`out/h04/phase2/legacy.png`，颜色范围 R6–122/G7–147/B7–175），证明 Legacy 渲染管线本身可在无 WSI 下产出真实画面。该临时上传路径已在第三阶段替换为 `commitSceneUploadPlan`（与编辑器投影同布局）。

### H04 第三阶段，Legacy Adapter 无窗口等价捕获

`RenderHarness --legacy-device` 现在按 Legacy 截图完全同构的参数驱动真实管线：显式
`--width/--height`、`--warmup/--motion/--hold`、`--automation=csm-translate-stop|rotate-stop`、
`--taa|--no-post`、`--no-ddgi`、`--dump-frame`、`--scene`。场景通过
`SceneAssetBuilder`（`buildMeshlets`+`buildMeshLod`，与编辑器投影同选项）+
`SceneUploadPlanner` + `GPUDrivenRenderer::commitSceneUploadPlan` 上传，因此 GPU 场景布局与
hidden-window 路径一致，而不是旧的 `uploadGltfModel` 路径；相机、光照、intro schedule
（realtime/fallback step）与逐帧 `RenderParams` 按 `MinimalLatestApp` 的同名逻辑复刻。

同构性结论（本机 Metal 4 / M3 Ultra / Release 全目标构建）：

| 比较 | 结果 |
| --- | --- |
| hidden-window `--no-editor-overlay` vs 无窗口 harness | max Δ18/255，mean Δ0.0007，0.13% 像素有差（仅边缘亚像素 AA 噪声）× PASS |
| hidden-window 默认（含编辑器 overlay）vs 无窗口 harness | 差值全部集中在编辑器 gizmo 轴线：一行整宽实色 + 竖线 + 斜线及其抗锯齿渗色 |
| 默认 hidden-window 截图 hash | 仍为 `76dc0c24…16e4b3`，未被本阶段改动影响 |

三点必须记录的事实：

1. **overlay 属于 UI 层**。编辑器 grid/axes/gizmo 由 `EditorOverlayPass` 画进输出纹理，
   窗口路径捕获时包含它。新增 `Demo --no-editor-overlay` 关闭该层（默认行为不变），
   使 hidden-window 与无窗口两条路径可以逐像素比较。H05 的参考图必须明确使用哪一策略。
2. **需要 1 帧 preroll**。应用在场景 ready 之前已经渲染了一帧（同机位、同画质），
   自动化序列从下一帧开始，因此 TAA jitter 相位相差一个采样；harness 的
   `--preroll 1` 复现这一点，缺省时差值上升到 mean Δ1.4。
3. **debug layer 会零填充输出纹理**。开启 `MTL_DEBUG_LAYER`/load-action 校验后，
   无窗口路径的输出纹理被零填充（图像全黑），因此校验脚本把「validation 通过」与
   「像素等价」分成两个 pass：validation pass 只断言 API 校验干净与标记，capture pass
   在关闭 debug layer 的干净环境下断言像素。

顺带修正：`RenderDevice::commitSceneUploadPlan` 的 staging 预算漏算 `meshLodPayloads`
的派生索引，导致带 LOD 链的 `SceneAsset`（编辑器投影的默认产物）在
`BatchUploadContext` 处断言中止。预算已包含该部分；hidden-window 路径走 scene
transaction，不受影响，默认截图 hash 不变。

复现：

```sh
# reference（同一二进制，去掉 overlay 层）
./build-macos-xcode26/Release/Demo --backend=metal --automation=csm-translate-stop \
  --fixed-dt=0.0166666667 --warmup-frames=8 --motion-frames=24 --hold-frames=8 \
  --taa --no-ddgi --no-ui --no-editor-overlay --hidden-window --auto-exit \
  --dump-frame=$PWD/out/h04/phase3/final/demo-no-overlay.png

# 校验（validation pass + capture pass + 像素比较）
python3 -m tools.validation.legacy \
  --exe build-macos-xcode26/Release/RenderHarness \
  --expected $(shasum -a 256 build-macos-xcode26/Release/RenderHarness | cut -d' ' -f1) \
  --output out/h04/phase3/final/legacy-parity \
  --reference out/h04/phase3/final/demo-no-overlay.png
```

证据：`out/h04/phase3/final/result.json`（两次 Demo 捕获 hash、harness hash、
validation/capture 两个 pass、`comparison` 阈值）、`legacy-parity/result.json`、
`legacy-parity/{validation.log,capture.log}`、`demo-*.log`；校验器
`tools/validation/legacy.py`，单测 `tests/agent/test_validation.py::test_legacy_parity_comparison`。

仍未完成：H05 参考图与阈值审批（含 overlay 策略决定）、第 39 帧之外的帧号覆盖、
H06 的 history/visible-ID 导出、H08 的 Release A/B 重复采样。

（历史记录）第二阶段之前的缺口是：headless 只渲染单帧且未复刻 8+24+8 帧轨迹。
该缺口已由上面的第三阶段关闭。H02/H03/H04 早期证据：`out/h03/compute-9/result.json`、
`out/h03/legacy-8/result.json`、`out/h03/compare-8/metrics.json`、
`out/h04/render-2/result.json`、`out/h04/phase2/legacy.png`。
