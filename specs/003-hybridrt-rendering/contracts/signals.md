# 信号与验收契约

## 单位、通道与消费者

`E` 表示辐照度，`Lo` 表示出射辐亮度；沿用 renderer 的线性光照标度，不宣称绝对 SI 标定。
不得仅因纹理都是 RGB/FP16 就相加或比较“能量占比”。特别是**间接漫反射 E 与直接 demodulated E/π 不同**。

|信号|RGB / 标量的含义|alpha / 有效性|生产者 → 消费者|
|---|---|---|---|
|G-buffer 0|RGB 线性 baseColor；a 为过滤后的 perceptual roughness|不是透明度|`shader.gbuffer.slang` → RT/direct/reconstruction/lighting/debug|
|G-buffer 1|rg 为世界空间法线的 oct 编码；b 为 metallic；a 为 material AO|不是历史长度|同上；所有通道须属于同一表面|
|G-buffer 2|RGB 为 emissive Lo|当前 RGB 格式不提供可用 alpha 契约|G-buffer → live lighting combine|
|scene depth|reverse-Z device depth，不是米；背景 clear=0|RT、重建和 live lighting 以 `depth > 1e-4` 作为表面输入条件|当前可见 G-buffer depth → 原始信号及重投影|
|velocity|framebuffer UV 单位，当前位置减前帧位置，不是像素数|当前 full-screen velocity 路径是 camera reprojection；不能据此宣称动态几何 motion 正确|velocity pass → temporal reconstruction|
|间接 diffuse raw|RGB 为 E，主表面材质尚未相乘|split `rtgi_trace`：a 为平均 hit distance（炉模式为 1）；统一 `intro_indirect_pt`：a 为 1/0 表面标记，**不是物理距离**|追踪 → diffuse temporal/spatial；live combine 使用 `kD_ind * baseColor * E / π * materialAO`|
|间接 specular raw|RGB 为已含主表面每样本 BRDF 权重的 Lo|a 为 hit distance；负值为未追踪/背景，不等于黑色反射|追踪 → reflection reconstruction；traced 像素在 combine 中以单位权重相加|
|直接 diffuse raw|RGB 为 demodulated direct E/π，估计时已有 `1/π`|a 为 occluder-distance guide；背景路径写常量 1，不能当历史/表面 mask|direct MC/RIS/ReSTIR → direct reconstruction；combine 使用 `kD_dir * baseColor * signal`，不能再除一次 π|
|直接 specular raw|RGB 为主表面 BRDF 加权的直接 Lo|同直接 diffuse 的 guide 规则|direct → reconstruction → 单位权重合成|
|重建后的信号|RGB 保留各自输入单位；filter 不负责 E↔Lo 的单位变换|temporal 开启时 a 为 history length；反射保留负的 untraced sentinel。temporal 关闭而直接 copy 时 a 仍可能是 raw guide，不能一律解释成帧数|`SignalReconstruction` → live lighting/debug|
|SHaRC|缓存值为顶点出射 Lo，不是主表面 E|query 命中、深度、支撑区域和版本决定是否可替代尾项|update → resolve → trace；需要 E 的消费者显式换算，specular radiance 消费者不能重复乘 π|
|scene HDR（实时默认路径）|RGB 仍在线性 Lo 色彩空间，但材质合成后经过 `Q32` log2 stability 离散化，不是未量化估计量|a 是 shadow guide，不是 history 计数|live combine → `Q32` → HDR PFM / FinalColor|
|Reference accumulator|RGB 为 PT 线性 Lo；晚于实时合成复制到 scene HDR，不经过实时 `Q32`|alpha 不是 realtime history 计数|独立 PT → scene HDR / HDR PFM / FinalColor|
|FinalColor / debug atlas|FinalColor 按曝光/后处理配置输出，基础变换为 ACES + gamma 2.2；debug atlas 的 HDR 模式为 Reinhard + sRGB|均为显示纹理；debug PNG 导出没有 raw alpha/HDR 精度保证|FinalColor → output/present/编辑器视口；PTDebugQuad → 编辑器选择的诊断纹理|

`kD_ind` 采用 live combine 的 roughness-aware Schlick complement，`kD_dir` 采用其 F0 complement。
本契约说明当前分项约定，不把这些近似宣称为同估计量的完整 BSDF parity；T013/T014 独立验算。
`Q32(x) = exp2(floor(log2(max(x, 2^-24)) * 32 + 0.375) / 32)` 按 RGB 通道执行；相邻档约差 2.19%。
这不是 tone mapping，但**不满足加法线性**。现有 `MGIP_RTGI_DEBUG=9/10` 分项也各自经过 Q32，不能直接相加后
用“仅 FP16 ULP 误差”验证合成。

T003 保留默认和旧 9/10 行为，增加只读诊断 `MGIP_RTGI_DEBUG=11/12/13`：分别读回 **Q32 前**的 full Lo、
direct+emission、indirect；仅适用于 RTGI active 路径，不增加绑定或资源。这些是 lighting debug 编号，**不是**
`--pt-debug-mode` 的 atlas 编号。相同输入下合成守恒应在 Q32 前验证；若跨运行，须同时固定实际帧、场景与采样条件。

缓存与追踪尾项只在**同一顶点、方向/估计量及深度预算可比**时作 Lo 对照；缓存替代尾项不能再叠加一次。

## 尺寸、寻址与有效区域

- G-buffer/depth/velocity、direct raw/history/resolved 使用 scene extent；间接 raw/history/resolved 使用
  `rtgiExtent = sceneExtent * rtgiResolutionScale`。当前默认 1.0，显式 0.5 时各边减半。
- SHaRC training 宽高各下采样 4 倍，是 1/16 像素，不是所有间接信号的分辨率。重建 scratch 可以保留 full scene
  allocation，但只写请求的 dispatch extent；不能把 scratch 分配尺寸当作全部有效区域。
- 统一 trace 通过自己的像素中心 UV 选择一个 full-resolution G-buffer 像素，再以该表面的 UV 重建世界位置。
  重建 guide 同样从 request extent 映射到 full scene extent。跨分辨率样本不能凭相同整数坐标直接对齐。
- PTDebugQuad atlas 使用 display extent；Split/Quad 会把同一 camera UV 重新映射到 pane，不是简单裁剪原图。
  每个输入的 `GetDimensions` 决定加载坐标。图集大小、输入分辨率和 pane 分辨率必须分别记录。CPU mask 复算也要
  匹配 shader 的 FP32 UV/reciprocal 运算；用 double 或精确整数缩放替代，可能在点采样边界选中相邻 texel。
- active-signal mask 只表示当前路径/资源可供诊断，不证明参考已收敛、revision 仍匹配或每个像素有效。
  未启用信号须显示 inactive 条纹，不能解释 fallback 绑定的 G-buffer 为光照。
- Debug modes 0/1/2/3/8 等 guide 视图目前以 `depth > 1e-5` 判非背景；RT 的有效阈值是 `1e-4`。
  `1e-5 < depth <= 1e-4` 属于“可显示 guide、RT 不追踪”的范围，不能引用 guide 图宣称那里有有效 RT 信号。
- Modes 4/6 等使用 bilinear，而 14/15 等 raw 视图使用 point load；边缘差异先核对重采样与 mask，不能直接归因给历史。
- Mode 24 自 T003 起比较 **post-material indirect Lo**：diffuse 先乘 live combine 的 `kD_ind * baseColor / π *
  materialAO`，specular 不再乘主 BRDF。它只覆盖 `depth > 1e-4` 的 traced 像素；负 alpha 的 untraced 分支显示深灰，
  不包含 live combine 的粗糙反射 fallback。Turbo：0=蓝/indigo（diffuse），1=红（specular）。旧的 E 与 Lo 原始幅值比
  不能作为能量比例或镜面过量证据。该视图也不是直接/间接光总量拆分。

## 历史与测量

- 光源、遮挡与相机变化分别覆盖直接光历史、间接缓存、降噪历史与 ReferencePT 修订号；每项依据实际依赖失效并记录
  触发帧。实现是否覆盖所有变更由 T006/T007/T009 等专项验证，不从静态视图推断。
- 每项数值须能从原始 PFM、连续帧或明确格式的读回重算；记录相机、场景/参考哈希、frame、extent、曝光与采样/顶点预算。
  PNG debug atlas 是显示数据，不可代替 raw HDR/alpha 读回。Debug Reinhard/sRGB 与回归 ACES/gamma 指标不可混用。
- 参考未收敛、缺帧、视角不匹配均为验收失败；硬件缺失单列未验证。各 spec 阈值保持不变。
- 源码级单位/绑定/诊断 scope guard：`python3 tools/check_rt_signal_contract.py --root .`。它不替代 GPU 绑定、
  分辨率、有效区域与原始数值的运行验证；T003 的 readback、逐像素误差与日志见 verification.md。

## Reference 样本 epoch 与 T007 失效证据

- `ReferenceAccumulatorState` 是 CPU 状态机，不自行证明 GPU dispatch 或输出像素。普通参考每个 dispatch
  合并 **32 spp**，本次测试目标 **128 spp**：有效 epoch 为 32→64→96→128，此后不再 dispatch，但每帧仍把
  accumulator 复制到 scene HDR。达到请求样本数不等于重新证明统计收敛或生成新的 canonical reference。
- 已测的材质提交、节点平移、相机位置/朝向改变、解析灯 A→B→off 必须开始新 epoch。首次实际编码的
  `first_sample=0, overwrite=1`，不是继续以旧 128 spp 做权重合并。材质/几何走正常内存编辑器 publication，
  不保存或改写输入文件；相机以传给参考 pass 的实际 uniforms 为准，不只看 setter 请求或帧首 `SeqState`。
- Reference 的修订输入除既有 camera pose、extent、sun、step、SceneLight 字段和场景 publication generation 外，
  自 T007 起还包括 **实际上传的 light-content 64-bit key**。只比较灯数量或源 SceneLight 字段不能检测同数量
  的脚本灯位移；不能把 key 转为 float 丢失内容位。该 key 复用已有灯光资源计算，不增加锁、分配或同步。
- `MGIP_REF_REVISION_TRACE` 的 `RefAccum` 在成功编码/合成后记录实际 revision、light key、generation、样本数、
  first-sample/overwrite 常量以及 bound camera。它本身仍是 CPU 命令证据。T007 另以原始 HDR 对照验证
  **128-spp 最终图 6/6**、重启首块与新状态 **32-spp 控制图 5/5** 逐字节一致；不拿 RGB PNG 或日志代替像素证据。
- T007 覆盖上述代表性 mutation 和固定 128-spp 的停止/重启；不据此宣称所有 FOV/投影、纹理异步就绪、
  诊断开关、采样目标或其他配置变更已穷举验证，也不建立实时 denoiser 的逐像素历史或其他后端结论。

## T009 · emissive 实例与世界空间控制

- 解析灯的 position/intensity 更新不等于 emissive mesh 运动。真正用例须通过正常场景 publication 同时核对
  发光实例的 triangle/instance index、几何 world transform、材质 emission 与 Reference epoch；off 改为 emission0，
  不能用删除解析灯替代。材质 lease 和 CPU instance-list 日志是 CPU/命令证据，不宣称直接读回了 GPU 表字节。
- `tools/rtgi_emissive_mesh_fixture.py` 只生成 `/tmp` 双节点场景副本；原房间和发光 panel 分为两个 mesh/node，
  A→B 只平移 panel 节点 +2mX，off 只把 panel 材质 RGB 发光因子改0。另有 B-baked：只烘焙 panel 顶点平移，
  world-space 三角形与节点平移 B 相同，房间不动。CPU 顶点等价不是运行证据，还须比较两种表示的独立 PT。
- T009 实测同一 receiver 机位、512spp/8vertices 下，**node-B vs baked-B 全图线性均值 +22.79933%**，三带
  **+22.92295/+23.31333/+22.08684%**，未过预先声明的 ±1% 表示等价检查；6,220,800 RGB channels 均不同。
  该1%只是新 fixture 的几何表示数值检查，不替代/放宽任何 spec gate。故 node-B 不能作为物理移动发光体真值，
  即使动态 epoch 的512spp最终图与 fresh node-B 逐字节相同，也只证明相同表示下重启正确。
- 原 canonical automation 机位为接收表面/照明控制视角，不证明发光面板在主视图可见。可见面板的独立相机协议、
  首块与稳定图、失败控制和所有帧坐标见 quickstart/verification；不能丢弃 receiver 视角的失败换取有利机位。
- 正视面板的独立机位 (9,6.2,-4.2)/yaw−90/pitch0：实时 A/B 各 **425,104** 个 `minRGB>2Lo` 像素，
  质心移动 **(652,0)px**，off 后0，证明真实可见几何事件。相同实际 bound camera 下 Reference 的 A/B
  该 mask 都是0、全图 maxRGB 仅 **0.394287/0.433350Lo**（实时8Lo），预声明可见发光检查也失败。
  不降低 mask 阈值、不把黑面板说成正确 PT；这是输出失败证据，尚非 shader/缓存/降噪根因结论。
- 真实 mesh 的物理起亮/熄灭基线在世界空间控制失败时保持未验收，不将 scene-edit 曲线冒充 SC-02 结果。
  不从静态 PT 等价失败推断缓存训练、直接光历史或 denoiser 的滞留阶段；T010 再做分离取证。
