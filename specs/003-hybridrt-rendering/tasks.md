# Tasks — HybridRT 完整交付

以下复选框记录 003 的交付状态。已有实现只做接入和复验。

执行与验收分开：按用户最新的任务链规则，**已执行但未验收的任务保留未勾选和失败数值，不阻断后继调查**；
不能把单项失败写成 `NEXT: BLOCKED`。T008/T009 已分别留证但未验收，当前下一项是 **T010**，不是重选 T008 或把失败勾为通过。

## Phase 1 · 基线

- [x] T001 对照 render/rt/intro/IntroStepPresets.h、IntroHybridPipeline.cpp 与实际帧事件，在 plan.md 校准各步骤、信号替代关系与证据版本。（2026-12-09：Metal 0–8 + Reference 的 source/runtime shape 与关键 kernel 集合均 10/10；逻辑位与实际 dispatch 的差异已单列，旧机位误差结论已撤回。effect PASS、furnace 4 PASS、boundary 3/3、Release/Xcode Debug 编译成功；见 verification.md 的 T001 与 `/tmp/hybridrt003/T001_20261209_232102/`。）
- [x] T002 用 tools/rt_effect_regression.sh 冻结当前 Metal Release 基线，归档 run.txt、captures.txt、metrics.json 及参考哈希。（2026-12-09 UTC：effect `VERDICT: PASS`，12/12 图像 gate、9/9 新捕获、6/6 参考哈希；独立 furnace 4 PASS、boundary 3/3、contract 126/0、Release/Xcode Debug 编译成功。冻结目录 `/tmp/hybridrt003/T002_20261209_234616/`，115 文件校验清单 SHA-256 `f99e435b6d1f218d6cf99d4c01bfad95b838636302eeb4edfea1a72371b90a59`；完整参数和数值见 verification.md 的 T002。）

## Phase 2 · 共用验证

- [x] T003 对照 contracts/signals.md 从 G-buffer、直接与间接原始信号一路检查到最终视口；用 shaders/pt_debug_quad.slang 核对单位、分辨率与有效区域。（2026-12-09 UTC：Metal full/half 绑定与 extent 已核对；mode24 修正 E/Lo 混比，534,110 金属 interior 像素误差 0 code；新增 Q32 前 11/12/13 诊断，6,220,800 RGB channels 合成误差 ≤1 FP16 ULP。旧 post-Q 失败及辅助假设失败均保留/撤回，不放宽准则。source guard 5/5，最终 effect PASS、furnace 4 PASS、boundary 3/3、contract 126/0、双构建成功，9/9 默认 PFM 与 T002 相同；见 verification.md 的 T003 与 `/tmp/hybridrt003/T003_20261210_000849/`。动态/alpha 物理真值及其他后端不据此验收。）
- [x] T004 通过 tools/rt_effect_regression.sh 复验缺参考或参考错配路径，确认独立证据目录、失败图和非零退出码。（2026-12-09 UTC：缺参考 1/3→3/3 产物、exit1；真实 Metal 错参考 mean+12.506%、三带+82.555/−66.218/+19.507% 触发不变 ±12% gate、exit1，失败图匹配自有捕获；正常新目录运行后 37/37 失败产物哈希不变。正常12/12、CPU-only13/13、必需 gate/build 全绿，9/9 PFM 与 T002 相同；见 verification.md 的 T004 与 `/tmp/hybridrt003/T004_20261210_014030/`。）

## Phase 3 · US1 静态与切换（MVP）

- [x] T005 [US1] 按 docs/pt-reference-views.md 重跑回廊、暗侧廊、阳台和房间，复算全图及区域误差；通过 SC-01 的静态部分。（2026-12-09 UTC：新 Metal 捕获9/9，独立复算12/12原有行、32/32判据；回廊ROI+3.610/+3.369/−0.784%，阳台/侧廊mean−5.594/−0.289%且三带均过不变±12%。房间四个显示域gate通过，额外区域保持诊断；RT8 vs历史PT4不称同预算。必需gate/build全绿，9/9 PFM与T002/T004相同；旧参考统计表已撤回/修正文档，参考字节未改。见 verification.md 的 T005 与 `/tmp/hybridrt003/T005_20261210_022855/`。仅静态SC-01；编辑器/切换/resize留T006。）
- [x] T006 [US1] 使用 tools/rtgi_switch_stability.py 并实测默认编辑器两次切换、相机切换和 resize；核对最终视口、历史重置帧和稳定段。（2026-12-09 UTC，`T006_20261210_024847`：真实可见编辑器0→8→0→8，390 HDR+390最终PNG，exit0；显示域实际判稳带1.201091%，lag2/2/2、恢复10/1/2帧、位移0px；相机/OS resize恢复19/17帧，resize1103×1061→463×701且TAA/surface失效帧已记。旧boolean-only与false-zero取证保证已撤回；模式间亮度差+355/−77/+308%明确保留，不宣称绝对亮度parity；CPU reset日志不冒充GPU逐像素alpha。10/10新CPU合同，完整前后gate/build全绿，默认9/9 PFM不变；decider两次超时/无答复，有限范围完成决策与局限见 verification.md。T007保持开放。）
- [x] T007 [US1] 在 render/rt/intro/ReferencePathTracer.cpp 路径验证材质、相机、灯光和几何变更时参考积累重启；固定状态确认达到目标 spp。（2026-12-09 UTC，`T007_20261210_032922`：真实Metal四类变更4/4，128→32→64→96→128后停止dispatch；128spp新状态控制6/6、重启首块32spp控制5/5逐字节相同，CPU状态机166/0。已修正同数量A→B灯光实际上传key变化却Reference保持旧128spp的缺口；before稳定B图仍为A、相对B控制mean+81.222%失败证据保留。帧0相机控制/SeqState不当作bound-uniform证明，旧初始getter解读已撤回。完整前后gate/build全绿，默认9/9 PFM不变，资源/参考未改；只验请求样本完成，不宣称新统计收敛/其他后端。见 verification.md 的 T007。）

## Phase 4 · US2 动态响应

- [ ] T008 [US2] 用 tools/rtgi_light_events.py 复核点灯 A→B→off 的 147 帧基线、稳态偏差和起亮延迟，保存逐帧数据。（2026-12-09 UTC，`T008_20261210_041131`：当前原口径146帧进入1.00%带，双侧±1%并保持至末尾同为146；73帧检查点残留+8.76881%，**146>73，保持开放**。实际dump帧较名义f偏−1，校正后145仍超限；不称147→146优化。稳态A/B/off最大区域线性偏差8.15310/14.89456/0.31009%，replay逐字节相同；原onset0在移动前已满足，独立PT差分ROI/mask未建立RT上升段，起亮延迟N/A。完整逐帧PFM/日志、88前缀+3晚期检查点验证的真实GPU读回复用来源均归档；原工具PASS仅parity/replay，不是SC-02PASS。前后普通gate/build全绿，未改renderer/工具/资源；阻塞详情与旧指标解读撤回见 verification.md 的T008，未提前归因/修复或推进T009。）
- [ ] T009 [US2] 通过 render/RenderDevice.cpp 和场景事务增加真正的 emissive mesh 移动、熄灭用例；核对实例列表、变换和 A/B/off 独立 PT。（2026-12-10，`T009_20261210_100023`：已实现正常 inspector/publication 的独立 panel +2mX→emission0，用例与CPU生成器不改原资产；实例始终2、emitter1→1→0，same-encoding动态PT512spp稳定图A/B/off与独立控制3/3逐字节相同。但世界三角形等价的node-B vs baked-B **mean+22.79933%，三带+22.92295/+23.31333/+22.08684%**，预声明±1%表示检查失败，不能当物理移动发光体基线/onset，故保持开放。正视机位实时panel亮像素425,104、移动(652,0)px且off清零，但Reference相同相机亮面板mask0（maxRGB0.394/0.433vs实时8），可见发光检查也失败。另有Metal API validation首draw texture0未绑定exit−6，变更前二进制/原房间亦复现；不冒充validation绿、不做阶段归因或shaderABI修复。可见面板独立视角、首块/逐帧PFM、全部命令/哈希、普通gate/build与保留检查见 verification.md 的T009。按失败继续规则下一项T010，不是链阻塞。）
- [ ] T010 [US2] 用 tools/rt_sharc_pairs.py 和逐帧分项图区分缓存训练延迟、直接光历史与降噪滞留；记录首个异常阶段。
- [ ] T011 [US2] 根据 T010 在 render/rt/intro/SHaRCRenderer.cpp 或已定位的历史生产者实施最小修复；同序列检验 SC-02，再跑 T005 防止静态回退。

## Phase 5 · US3 镜面传输

- [ ] T012 [US3] 在 tools/rt_effect_regression.sh 扩充受控粗糙度和金属度样本，对照同预算 PT；覆盖低粗糙度、掠射角及二次反射。
- [ ] T013 [US3] 对 shaders/intro/intro_indirect_pt.slang 和 shaders/shader.light.slang 做等单位的镜面分项核算，验证 1.45 倍线索能否复现以及是否存在重复合成。
- [ ] T014 [US3] 若确认偏差，修复首个偏离项并重跑白炉、128 灯与多机位；若未复现，记录匹配条件和误差范围。按 SC-03 验收。

## Phase 6 · US4 后端与交付

- [ ] T015 [US4] 在 rhi/vulkan 与构建配置中隔离平台 shader 产物；以支持 ray query 的 Vulkan 设备运行 validation 与同机位 smoke，另测缺能力报告。
- [ ] T016 [US4] 在 Windows 以 D3D12 Debug Layer 核查 ray query、shader 绑定及历史资源；按实际支持步骤出具图片、日志和缺项。
- [ ] T017 汇总 SC-01 至 SC-04 的证据索引、已通过范围、未验证平台及阻塞原因；重跑相关 contract 和 RHI boundary 后更新本清单。

## Dependencies & Execution Order

T001–T004 为共同基础。T005–T007 形成可独立交付的 Metal MVP。US2 按 T008/T009 → T010 → T011，US3 按 T012 → T013 → T014，二者可在基线冻结后独立推进。T015 与 T016 可在各自设备准备好后独立执行；T017 汇总实际结果。缺后端证据时可交付 Metal 范围，跨后端任务保持开放。
