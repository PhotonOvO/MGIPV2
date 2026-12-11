# Implementation Plan — HybridRT

## Summary

沿用现有 renderer、Slang shader 和公共 RHI。工作分为基线冻结、动态响应、能量守恒验证及后端验收。优先级以画质为准。

## 校准版本与证据（T001，2026-12-09）

以下是**当前实现图**，不是尚未接入模块的目标图。源码身份为 `b86b92e` 加当前未提交实现；不能仅凭 HEAD
重现。源码哈希、二进制哈希、完整命令与帧事件见 [verification.md](verification.md) 的 T001：
`/tmp/hybridrt003/T001_20261209_232102/`。Metal Release 二进制 SHA-256 前缀 `125f0177b970`。

证据分层：`source-schedule.json` 枚举逻辑 schedule；`schedule_retry/<s0..s8|reference>/frame.gputrace`、
`events.txt`、`event-groups.txt` 是实际 Metal 帧命令；同目录 `metrics.json` 是运行 telemetry。
`pass_count` 和外层 pass/debug group 的存在**不代表**内部录制了 dispatch。该快照只验证 Metal；Vulkan 无 ray-query
设备、D3D12 无 Windows 主机，T015/T016 的运行证据仍开放。

## Technical Context · 当前管线

|阶段|实际生产者 → 消费者|核查入口|
|---|---|---|
|选择路径|编辑器/CLI → `introBuildSchedule`；preset 经 `introApplyStepPresetToConfig` 写 DDGIConfig，再由 `updateRTSchedule` 合并 legacy feature/suppression gates|`render/rt/intro/IntroStepPresets.h`、`IntroHybridPipeline.cpp`、`render/rt/ui/IntroHybridUI.cpp`、`render/GPUDrivenRenderer.cpp`|
|准备场景|场景事务、几何/材质、解析灯表与 emissive 实例表、BLAS/TLAS；depth/G-buffer/velocity → 追踪与历史重投影|`render/scene/GPUGeometryMaterialDB.cpp`、`render/GPUDrivenLightResources.cpp`、`GPUDrivenRenderer.cpp`|
|直接光分支|G-buffer → raster direct（0–3）或 `StochasticDirectLightFeature`（4–8，内部同时重建直接漫反射/镜面）→ live lighting combine|`shaders/rt_direct_light.slang`、`shaders/intro/intro_restir_di*.slang`、`render/rt/StochasticDirectLightFeature.cpp`|
|间接光分支|Step 5+：SHaRC update → resolve；随后 `RTGITracePass` 选择独立 GI/反射（2–5）或统一间接 kernel（6–8）→ `RTGIDenoisePass`|`render/passes/SHaRCUpdatePass.cpp`、`SHaRCResolvePass.cpp`、`RTGITracePass.cpp`、`RTGIDenoisePass.cpp`|
|合成与显示|直接光 resolved、间接光 resolved 与材质 → `GPUDrivenLightPass` / `shader.light.slang::fragmentHdrMain` → 实时 HDR `Q32` log2 stability 离散化 → sky/forward、后处理与 FinalColor/视口|`render/GPUDrivenRenderer.cpp` 的 pass 注册顺序、`shaders/shader.light.slang`|
|参考与诊断|`UnifiedPathTracePass` 调用 `recordIntroReference`：独立 primary-ray PT 积累，在场景色写入者之后、FinalColor 之前复制到 scene HDR；PTDebugQuad/CSV 提供诊断|`render/passes/UnifiedPathTracePass.cpp`、`render/GPUDrivenRenderer.cpp`、`shaders/intro/intro_reference_pt.slang`、`shaders/pt_debug_quad.slang`、`tools/rt_sharc_pairs.py`|

实际注册顺序中，直接光及其重建在 SHaRC update/resolve **之前**；SHaRC 只给之后的间接路径提供尾项，
不是直接光的前置 pass。`IntroPass::DeferredCombine` 是逻辑项，不能据此声称 `intro_deferred_combine.slang`
已成为生产合成路径；live combine 仍是上表的 `shader.light.slang`。

**T003 单位核查补充**（见 verification.md 的 `/tmp/hybridrt003/T003_20261210_000849/`）：实时默认 HDR 在材质合成后
按每通道 `Q32(x)=exp2(floor(log2(max(x,2^-24))*32+0.375)/32)` 离散化；它仍是线性 Lo 色彩空间，却不是未量化的
估计量，旧 `MGIP_RTGI_DEBUG=9/10` 也各自经过 Q32，不能用它们直接作 FP16-only 的加法检验。新增只读诊断
`MGIP_RTGI_DEBUG=11/12/13` 分别返回 Q32 前的 full/direct+emission/indirect；保留默认和 9/10 行为。Reference 的
晚期复制不经过实时 Q32。另已修正 PTDebugQuad mode 24：将间接 diffuse E 按主表面材质换成 Lo 后再与 traced
specular Lo 比较，不再把 E 与 Lo 的原始幅值比称作能量比例。上述编号属于两个不同的 debug namespace。

### 步骤映射：逻辑 mask 与实际录制分开

条件：Metal、Sponza 回廊、1920×1080、128 个静态点灯、`--ibl`、warmup/motion/hold = 8/2/24；RT automation
的该 pose 不移动。帧捕获在 first-still 握手处启动（frame 10，后续 present 边界截取一帧）。表内 kernel 是
实际捕获的光照 kernel，**不含** tile classify、重建及其他 raster/服务 dispatch。

|步骤|逻辑 pass_count / Intro suppressed|实际光照路径|替代关系及限制|
|---|---|---|---|
|0|4 / `0x00`|光栅直接光 + FlaxDDGI；无独立 RTAO、屏幕 RTGI 或 RT 反射 dispatch|不由 Intro 抑制任何替代项；IBL、GTAO、SSR、shadow 是否启用还受各自配置控制|
|1|5 / `0x08`|Step 0 + `CS_TraceRTAO`|RTAO 替代 GTAO，保留 probe GI|
|2|7 / `0x18`|光栅直接光 + `CS_TraceRTGI`|RTGI 替代 FlaxDDGI/GTAO；**无独立 RTAO 或 RT Direct dispatch**；legacy gate 另抑制 SSR|
|3|7 / `0x1C`|光栅直接光 + `CS_TraceRTGI` + `CS_TraceRTReflection`|独立反射替代 SSR；不保留独立 RTAO|
|4|7 / `0x1F`|`CS_StochasticDirectLight`（preset M=1）+ 独立 GI/反射|RT Direct 替代 CSM/ShadowAtlas；不运行 SHaRC|
|5|9 / `0x1F`|Step 4 + `CS_SharcUpdate` / `CS_SharcResolve`|缓存供独立追踪路径查询；**不是**“只有直接光、没有 GI”的步骤|
|6|8 / `0x1F`|SHaRC + `CS_IntroIndirectPT`；直接光仍为 stochastic M=1|一个统一间接 kernel 替代独立 GI/反射 kernel；两个信号仍分开输出|
|7|8 / `0x1F`|同 Step 6 的间接分支；`CS_StochasticDirectLight`（preset M=8）|直接光改为 Streaming RIS，而非另开一个间接路径|
|8（默认）|8 / `0x1F`|同 Step 6 的间接分支；`CS_ReSTIRDIReuse` + `CS_ReSTIRDISpatial`|解析 local-light reservoir 做 temporal + pairwise-MIS spatial reuse；spatial 还要求 local light 数 >0、资源 ready、neighbors >0|
|Reference|4 / `0x1F`|`CS_ReferencePathTrace` + accumulator → scene HDR copy|独立模式，`active_step=9` 是 Custom 哨兵值，不是命名的 Step 9；实时 RT/SHaRC 路径不 dispatch，但仍有 raster/服务帧工作|

`IntroSubstitute` 位：CSM `0x01`、ShadowAtlas `0x02`、SSR `0x04`、GTAO `0x08`、FlaxDDGI `0x10`。
不得把它与 legacy `RTSubstitute` 的整数位值混读。

需要保留的实现差异（本任务只校准，不改生产代码）：

- Step 2 的 preset/schedule 仍含 RTAO，且 schedule 含 `DirectLighting`；但配置映射以 `!useGi` 关闭 RTAO，
  `isHybridRTDirectLightingActive()` 关闭 RT Direct。Step 2 的 Intro mask 未列 SSR，legacy schedule 却抑制它。
  所以不能只用启动 `[IntroSchedule]` 行宣称 FR-01 的实际执行可追溯性已完整交付。
- `RasterUnshadowed` 是枚举名，不是“永不读取 raster shadow”的保证；0–3 不抑制 CSM/atlas，并由 live shader
  的 raster direct 分支消费相应配置。本次这些步骤的计数为 executed=26，但捕获帧中 shadow group 没有 draw：
  executed 计数只证明进入记账位置，不证明实际 shadow draws。GTAO/SSR 默认关闭时的 0/0 也不是 suppression 证据。
- `restir.reuse_rate=0` 目前是固定占位字段；不能据此否认已捕获的 ReSTIR temporal/spatial dispatch，也不能把它
  当作复用率测量。缺能力 fallback 的 UI/运行报告仍由 T015/T016 验证。

### 信号替代关系与预算

- 间接漫反射 RGB 为辐照度 E；live combine 使用材质 `kD * baseColor / PI`（并保留 material AO）。反射 RGB
  已带主表面每样本 BRDF 权重，traced 像素以单位权重合成，不能再乘一次 split-sum。未追踪的负 alpha 分支另有 fallback。
- 直接漫反射是 demodulated direct 信号（估计时已含 `1/PI`），与上述 E 不可互换；合成为
  `kD * baseColor * directDiffuse + directSpecular`。RT Direct 开启时替代而非叠加 raster sun/local-light loop。
- SHaRC 存顶点出射辐亮度。缓存命中只在符合条件时替代追踪尾项，不能再额外叠一层光照；辐照度/辐亮度转换留在
  对应消费者。完整像素、单位及有效区域核查仍属 T003，本任务不把源码说明当成数值验收。
- 当前默认 trace/denoise scale=1.0、8 个路径顶点、4 diffuse + 4 reflection rays/px，反射 spatial iterations=2。
  SHaRC training 下采样宽高各 4 倍：1080p 时为 480×270（1/16 像素），捕获 dispatch 为 60×34 个 8×8 group。
  统一间接 dispatch 为 240×135。Reference 使用 32-sample block 合并到 FP16 accumulator。
- 本次 Reference 只做执行路径检查：target=4096 spp、最后为 1088/4096，**未收敛，不作为画质参考**。
  画质 gates 继续只读现有 8192/1024/512 spp 参考及其哈希。harness 中 `D4, matched 4b` 是历史 row 名，
  只证明使用了 4b 的房间参考；当前 RT 默认已是 8 个顶点，不能再把该行称为当前同反弹预算验收。T005 必须保留此区别。

## 证据版本的使用

002 的 verification 是按时间追加的调查史，含已撤回的归因；以其最后两节与本次同构建复测为当前状态，
不能重新引用早期“Reference 没有图”“Step 5 无 GI”“缓存固定读暗”“暗侧廊固定 -27.4%”等描述。
`docs/pt-reference-views.md` 的机位、参考哈希仍匹配本次输入；其旧 corridor 误差/20–30% guard 表在 T001 中明确撤回，
当前 harness 对两个额外机位均为 ±12%。T001 的 gates 是校准前提，不代替 T002 的冻结验收、T005–T007 的 MVP
验收或 SC-02/SC-03 的专项测量；所有规范阈值不变。

## Constitution Check

公共层只传 RHI 资源及能力；历史读写和资源退役遵守 submission 生命周期。优先复用已有缓存与读回环。
若改 shader ABI，同步修改 CPU 布局、reflection 和相关 contract。发生画质变化须按原配置重建并重新捕获。
T001 仅校准文档；T003 仅修正 shader 诊断单位并补充 Q32 前读回，未改变默认光照/Q32、资源绑定 ABI、公共 RHI
或同步行为。单位/alpha/有效域的具体约定见 contracts/signals.md，静态 source guard 为
`python3 tools/check_rt_signal_contract.py --root .`；该 guard 不替代 GPU 运行证据。

## Project Structure

[任务与依赖](tasks.md) · [信号及验收契约](contracts/signals.md) · [基线与决策](research.md) · [数据模型](data-model.md) · [执行入口](quickstart.md)
