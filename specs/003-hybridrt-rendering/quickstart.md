# 执行入口

在工作树根目录运行。已有 Metal 构建目录时使用：

```sh
cmake --build build-macos-xcode26 --config Release --target Demo
bash tools/rt_effect_regression.sh
python3 tools/rtgi_light_events.py --help
python3 tools/rtgi_switch_stability.py --help
python3 tools/rt_sharc_pairs.py --help
python3 tools/check_rhi_boundary.py --root .
```

先检查回归退出码和运行目录中的 run.txt、captures.txt、metrics.json，再比较阶段图及连续帧。机位和参考配置见 [PT 机位记录](../../docs/pt-reference-views.md)。交互检查从无参数编辑器进入 RTGI；缓存对照可用 `--pt-debug-mode=sharc-pairs`。

## T004 · 回归取证目录与受控失败

- 不指定 `RUN_DIR` 时，脚本用 `mktemp` 在 `/tmp/effect_regression/runs/` 创建唯一目录，并在 `VERDICT` 中打印路径。
  指定 `RUN_DIR` 时，**该目录必须尚不存在**；脚本原子占用它，拒绝覆盖之前的证据。不要预先创建最终 `RUN_DIR`。
- 每个已启动的运行都会先创建 `run.txt`、`captures.txt`、`metrics.json`，并在正常/已处理失败退出时写入退出码、阶段、
  原因和各 gate 结果。缺参考是 preflight 失败：没有捕获图是正确结果，不能拿旧图充作失败图。
- 本轮图像在 `RUN_DIR/frames/`，分项日志在 `logs/`，错误指标关联的图在 `failures/`。原来的共享
  `/tmp/effect_regression/*.pfm` 和共享 status **不再是新运行的输入或权威产物**。
- `metrics.json` 序列化全部 12 个图像 gate（旧版本只写了 7 个），区分显示域与线性 HDR；阈值与相机/采样参数不变。
  `references.json` 及 `captures.txt` 记录这次实际选择的参考路径、哈希和声明 spp/顶点预算。
- 受控缺参考/错配使用已有 `REF_DARK_OVERRIDE` / `REF_BALCONY_OVERRIDE`，不改资源或参考。
  错配测试故意返回非零；之后必须用**新的目录且不带 override**重跑到 `VERDICT: PASS`。准确的本项目验收命令见
  [T004 evidence](verification.md)。统计 gate 失败可检测被测错配，但不能从统计相近自动推断任意参考的相机/场景身份正确。
- CPU-only 故障契约：`python3 tools/test_rt_effect_regression.py`（可用 `--out <全新目录>` 保留合成 fixture 证据）。
  `DEMO_OVERRIDE` 允许显式选取其他可执行文件，配合 `--no-build` 做有界捕获故障测试，不需替换真实 Demo。
  **合成可执行文件/数组只证明工具合同，不证明 Metal、Vulkan 或 D3D12 运行结果。**

## T006 · 默认编辑器切换、相机与尺寸取证

在全新目录创建 `frames/`，直接运行正常编辑器（不传 `--automation`、`--viewer`、`--no-ui`），可用：

```sh
MGIP_RTGI_TOGGLE_FRAMES=40,100,160 \
MGIP_RTGI_CAMERA_CUT=220,8,6.2,-5.2,168,-5 \
MGIP_RTGI_WINDOW_RESIZE=300,1280,720 \
MGIP_SEQ_DUMP_DIR=<new-run>/frames MGIP_SEQ_DUMP_FROM=10 MGIP_SEQ_DUMP_TO=399 \
MGIP_SEQ_DUMP_LDR=1 MGIP_SEQ_EXIT_AFTER_DUMP=1 MGIP_RTGI_HISTORY_TRACE=1 \
  build-macos-xcode26/Release/Demo --backend=metal
```

- toggle 请求与 UI 一样应用 Step 0/8 preset 和 deferred config/schedule，不再只翻 `rtgiEnabled`。
  旧脚本的结果不能当作 Step 8 验收。相机参数是 `frame,x,y,z,yaw,pitch`；窗口尺寸是
  `frame,logical_width,logical_height`，通过真实 SDL3/OS 事件及正常 ImGui viewport resize 路径。
- dump 位于帧首，读取前一帧完成的 scene HDR / 最终输出纹理。相机/resize 请求在 dump 后发出，
  GI deferred 请求通常在两个输出样本后生效；以实际日志为准。`SeqState` 是帧首当前配置，不要直接当作同编号图像的提交状态。
- `MGIP_SEQ_DUMP_LDR` 增加最终输出 PNG；`MGIP_SEQ_EXIT_AFTER_DUMP` 在区间结束后正常关闭。
  普通编辑器仅传 `--auto-exit --hold-frames` 并不保证在该帧退出。读回中的显式 recording-worker wait
  只属于已启用的取证路径，不增加普通帧同步。
- `SignalHistory` 记录实际编码的 reset push、kind、extent、读写 slot 和 host/render frame 映射；
  `HistoryReset` 记录 resize 后 TAA/surface 的 CPU 有效状态。它们**不等于 GPU 每像素 alpha/tap 计数**；
  相机重投影的逐 tap 拒绝也不等于全局 reset flag。
- 用 `python3 tools/rtgi_switch_stability.py <fixed-shape-frames> --format png --toggles 40,100,160 --json <report>`
  检查最终显示域；默认 `--format pfm` 是线性 HDR。两域分别计算相同算法，不混合数值。
  相机/resize 事件必须分段；不能跨尺寸相关后伪报位移为零。
- 分析器使用文件名中的绝对帧号；缺帧、缺事件窗口、NaN、未观察到切换及超限位移均失败并非零退出。
  判稳带为紧邻首次切换前安静段的 `max(3×median variation,1%)`，不是固定 1%；报告必须写出实际带宽。
  默认检查 lag≤3、连续3次 quiet、20帧内恢复、固定相机位移≤1像素。完整 T006 命令/数值/局限见 verification.md。
- CPU-only 契约：`python3 tools/test_rtgi_switch_stability.py --tool tools/rtgi_switch_stability.py --out <new-directory>`。
  `MGIP_*` 事件和 readback 不模拟实体鼠标操作，也不建立 T007 的 ReferencePT 变更重启或新收敛证据。

## T007 · ReferencePT 变更失效与目标 spp

`MGIP_REF_REVISION_TRACE=1` 现在逐帧给出 `RefAccum`：实际编码成功后的 render/host frame、revision、
上传 light key、publication generation、before/after/target、dispatch、first_sample/overwrite 及 bound camera。
固定目标 128 spp 应出现 **32→64→96→128** 后停止 dispatch；有效输入变化后首次编码必须从 **first_sample0** 开始。
日志计数不独立证明 GPU 像素正确，仍需 raw PFM 与独立新状态控制图核对。

- `MGIP_REF_MUTATION=material,40` 或 `geometry,40` 只在指定的 **emitter_room.gltf** 编辑器文档上通过正常
  inspector command/publication 路径修改内存材质或节点变换。它不保存文件、不强制 revision、不手动 reset accumulator。
- 示例：新目录 `frames/` 配合 `--pt-reference --pt-ref-samples=128 --scene=tests/assets/emitter_room/emitter_room.gltf
  --ibl --no-test-lights`、`MGIP_REF_REVISION_TRACE=1`、`MGIP_RTGI_HISTORY_TRACE=1`、
  `MGIP_RTGI_CAMERA_CUT=0,8,6.2,-5.2,168,-5`、`MGIP_REF_MUTATION=material,40` 及已有的序列 dump/exit 环境变量。
  本例经过实际验证；**不要把通用帧0 setter/SeqState 无条件当作参考 pass 已采样的相机**。
  Sponza 独立固定相机控制组使用正常 `--automation=rt-sponza-cloister` 初始化，核对 `RefAccum` 的实际 bound camera。
- 解析灯测试可用已有 `MGIP_LIGHT_SCRIPT=0.5,1.0` 与 `--with-test-lights`，A→B 保持一个灯，off 后为零。
  事件请求时间与实际上传 light key 的生效帧分别记录；数量不变也必须重启。该用例只验 Reference，
  不冒充 T008 的 RTGI 147帧/≤73帧恢复测量。
- T007 的控制图仅写入独占 `/tmp` 目录，包括修改后的 room **副本**。`resources/`、Sponza/mirror、原 room 和
  canonical references 不改写；样本预算完成不等于重新验收其统计收敛。完整命令、首块/最终图对照和失败证据见 verification.md。

## T008 · 解析灯 A→B→off 基线复核（仍阻塞）

原工具、原 legacy profile 的基本命令（必须选择全新目录，不覆盖历史证据）：

```sh
python3 tools/rtgi_light_events.py --demo build-macos-xcode26/Release/Demo \
  --step 8 --spp 128 --window-after-off 186 --out <new-run>
```

- 该工具用解析点灯、固定 automation 相机与 emitter-room；**不是 emissive mesh 移动**。
  沿用其未加 `--ibl` 的 profile，不能混作普通 effect harness 的 IBL-on 机位验收。
- 逐次启动的实际 app 退出码、`FRAME_DUMP` 帧号、参考目标样本数、相机/参数/哈希必须另外归档。
  当前 `capture_frame` 的名义帧 f 实际写出 f−1（逐次标记已核对）；保留两个坐标，不能静默改历史帧号。
- 工具的 `VERDICT` 只检查 replay 和原有 **±15% 的 A/B 区域线性均值偏差**，不是其 prose 所说的
  display-p50/near-black，也**不 gate 73帧恢复目标**。不能把它的 PASS 称作 SC-02 PASS。
- 原恢复量是对 pinned **RT off** 的首次单侧上界交点；同时复算双侧固定 ±1% 及保持至观测末尾的交点。
  T008 测得原口径 **146帧**，严格双侧/保持检查也是同一交点；目标 **≤73** 未通过，任务未勾选。
- 原 onset 条件在移动前就可能满足；T008 确认旧 B ROI 如此，因此原报告的 **0帧** 不是有效起亮证明。
  新增的独立 PT 差分 bbox/稀疏 mask 诊断也未建立 RT 上升段；保留为 N/A，不再选 ROI 追求好看的延迟。
- T008 采集加速只在 **88/88** 独立前缀图与连续 Metal 读回逐字节相等、单一固定帧映射后使用；
  另有 **3** 晚期独立检查点及原生 replay。复用样本明确标 `GPU_CAPTURE_REUSED` 并引用真实源日志/帧/哈希，
  不能声称每个逻辑样本都是新原生 app 调用。现有 renderer 和本工具源码均未改。
- **不放宽 1%/73帧、不在本任务修缓存/降噪或做阶段归因**。完整原始曲线、取证加速验证、steady120/300 对照、
  旧指标解释撤回与动态阻塞见 verification.md 的 T008；最终普通静态/构建 guards 仍应全绿。

## T009 · 真正 emissive mesh 事件（世界空间控制尚未通过）

先用仓库工具生成新副本，**不改原 `tests/assets/emitter_room` 或 `resources/`**：

```sh
python3 tools/rtgi_emissive_mesh_fixture.py --out /tmp/hybridrt003/<new-run>/inputs
python3 tools/test_rtgi_emissive_mesh_fixture.py  # 仅CPU，8个合同，不算后端证据
```

输出 A/B/off/B-baked 四个 `emissive_mesh_room.gltf`，房间 node0 不动；panel 为独立 node1/material1，
128triangles。B 只改 node1 translation=(2,0,0)；off 保持 B 几何但 emissionRGB=0。B-baked 单独烘焙
panel 顶点为相同世界三角形，不移动房间，供独立 PT 表示等价核对。输出目录必须**不存在且位于 `/tmp`**，
生成器的 `CPU_FIXTURE_ONLY` 不得称作 Metal 渲染结果。

普通编辑器可见面板事件（UIoff 是有界 GPU 取证，不是 T006 的 UI 验收）：

```sh
MGIP_RTGI_CAMERA_CUT=0,9,6.2,-4.2,-90,0 \
MGIP_EMISSIVE_MESH_SCRIPT=60,140 MGIP_EMISSIVE_MESH_TRACE=1 \
MGIP_REF_REVISION_TRACE=1 MGIP_RTGI_HISTORY_TRACE=1 MGIP_EMITTER_TRACE=1 \
MGIP_SEQ_DUMP_DIR=<new-run>/frames MGIP_SEQ_DUMP_FROM=40 MGIP_SEQ_DUMP_TO=220 \
MGIP_SEQ_EXIT_AFTER_DUMP=1 \
  build-macos-xcode26/Release/Demo --backend=metal \
  --scene=/tmp/hybridrt003/<new-run>/inputs/A/emissive_mesh_room.gltf \
  --intro-step=8 --no-test-lights --no-ibl --hidden-window --no-ui
```

- 运行前为该运行创建私有 `frames/`、`run.txt`、`captures.txt`、`metrics.json`，保存原样 argv/env、binary/scene
  SHA-256、实际退出码、实际 bound camera、1920×1080、8vertices/scale1/preset4+4；不要复用旧路径。
- `MGIP_EMISSIVE_MESH_SCRIPT=move_frame,off_frame` 仅允许这个双节点文档，走正常 inspector begin/commit 与
  scene transactions；不保存文档、不强制 revision/reset。拒绝与 `MGIP_LIGHT_SCRIPT` / `MGIP_LIGHT_STATE` 混用。
- `MGIP_EMISSIVE_MESH_TRACE` 的 `EmissiveMaterialLease` 标记正在录制的实际 publication 的 CPU 材质；
  `EmissiveInstanceState` 给出 instance index、triangles、RGB emission、world translation 及 packed arena offsets。
  两个完整场景实例应始终保留；emitter-list count 为 **1→1→0**。这不是 GPU table 字节读回或逐像素历史证明。
- 同样事件用 `--pt-reference --pt-ref-samples=512` 替换 `--intro-step=8` 复跑；不要把另一个 camera 的图当控制。
  fresh A/B/off/B-baked 分别独立启动、不带 mesh script；每个变更 epoch 应从 `first_sample0/overwrite1` 合并
  32→…→512后停止 dispatch。`before512/after32` 中 before 是上个 epoch，不表示新 epoch 继续积累。
- 序列文件名为 `frame_NNNNN.pfm` 的 capture sample。dump 在事件请求之前；本次 receiver 验证显示请求 source
  host60 后首个 B 输出为 sample61，Reference 的 render61/sourcehost60（首块与 fresh B32 原始图完全相同）。
  不将 free-camera `SeqState` 当 bound uniforms，也不把 T008 的逐次启动 f−1 映射套用到这条连续序列。
- 原 receiver-view 控制使用 `--automation=rt-sponza-cloister`、pose(8,6.2,-5.2)/yaw168/pitch−5，**面板不在主视图**；
  它仍是必要的照明/世界空间控制，不能因换可见相机而丢弃。该机位下 node-B vs world-equivalent baked-B
  **线性均值 +22.79933%，三带 +22.92295/+23.31333/+22.08684%**，未过预声明 ±1% 表示等价检查。
  same-encoding fresh/动态512spp图相同不抵消此失败，物理 mesh 响应/onset 暂不验收。
- 正视机位的 Step8 A/B 各425,104个 `minRGB>2Lo` 像素，质心 **(633.5,539.5)→(1285.5,539.5)**，
  移动(652,0)px且off为0，说明不是只改 CPU flag。但 **Reference A/B 亮面板mask均0**，全图maxRGB仅
  0.394287/0.433350Lo（实时8Lo），同样未通过可见发光预声明检查。Reference实际bound camera已核对；
  不将面板变黑误写成正确参考，也不改mask追求通过。失败图/原始PFM见T009 visible-audit。
- `MTL_DEBUG_LAYER=1` 的本轮验证在首个 raster draw、事件前触发 **`inTextureResources_1` texture index0 unset**
  assertion，native exit−6/无 PFM；**变更前二进制运行原房间和新副本也复现相同失败**。普通回归绿不代表 API
  validation 绿；没有关闭检查、填假 descriptor 或在 T009 顺便修改 backend。完整三组失败与 shader-validation 未测范围见 verification。
- 本轮失败不停止任务链：T008/T009 保持未勾选并保留数值，下一轮 T010 做分项阶段取证；不自动把失败当通过。
