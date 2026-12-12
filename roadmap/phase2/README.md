# Phase 2 · GPU Scene 与渲染资源解耦

## 当前验收范围

| 任务 | 已有证据 | 尚未覆盖 |
| --- | --- | --- |
| A201 | Scene、Visibility、帧目标已拆分，Sponza 回归通过 | resize 和其他后端 |
| A202–A203 | Metal 双缓冲扩容、内容读回、按令牌退休、双槽参数表更新 | 强制重叠执行、在途写入拒绝和材质采样 |
| A204–A206 | CPU 模型和 Metal 7 组 GPU 读回，含删除、扩容和放弃录制后重试 | 提交失败注入、在途扩容 |
| A207 | 运行时 Delta 已独立，变换数据读回和编辑事务分别通过 | 连续动态变换的端到端画面 |
| A208–A209 | 统一句柄键，记录共享数据、版本和专用布局映射 | RT 与移动端运行验证 |
| A210 | **Metal Sponza 统计验收通过**，逻辑数量、GPU 可见量和 GBuffer 绘制量分开报告 | 真实间接绘制分支和其他后端 |

各批次记录按实施顺序保留。A210 的统计验收范围独立于 Phase 2 整体 Gate。

## A201 第一批

`render/RenderTypes.h` 中的 GPUDrivenSceneView 保留对象地址、Mesh 映射、阴影几何与场景边界。GPUDrivenVisibilityInputs 单独提供剔除缓冲、对象数和间接绘制信息。可见性输出继续由 VisibilityFrameData 和 VisibilityResources 维护。GPUDrivenFrameTargets 分为 SurfaceTargets 和 TemporalTargets。PostProcessTargets 只保留绑定使用的 Bloom 和 LUT 视图。Hi-Z 继续使用 HiZDepthPyramid，删除无消费者的镜像。

GPUDrivenRenderer 在同一条件下发布三个借用指针。暂停场景或使用非持久路径时保持原来的空指针行为。外部构造 RenderParams 的代码若需要剔除或帧目标，也要分别设置 visibilityInputs 和 frameTargets。槽就绪后仍按本帧历史读写索引更新纹理。清空场景时同步清空所有视图。资源销毁、队列、Shader ABI 和 Pass 顺序不变。

### 验证

macOS arm64 Metal Release，工作树基底 533d55d 加未提交修改。使用 `cmake --build build-macos-xcode26 --config Release --target all --parallel 8`。从 `out/p02/rebuild.log` 和 `out/p02/sponza/summary.json` 复核 Demo 构建及采样。Sponza 隐藏窗口 1920×1080，TAA 开，DDGI 关，固定平移，8/24/8，第 39 帧。三次 PNG 均与 Phase 1 样本一致，逐像素比较见 `out/p02/compare/metrics.json`。另三次无截图运行的平均提交间隔中位数 14.94 ms。未批准性能或画质基线。

GPU 核心合同 22 项、Agent 33 项、RT 静态合同 5 项及 RHI、Pass、Runtime 检查通过。RHI baseline 缺失警告保留。尚缺动态场景、Meshlet、RT、resize、其他后端和移动端运行证据。Bistro 阻塞沿用 Phase 0 记录。

## A204–A206 静态审计与下一批验证

- GPUSceneRegistry 用 generation 和 denseIndex 维护对象。markDirtyDenseIndex 去重，buildDirtyRanges 排序并合并相邻下标。syncToGpu 上传 GPUSceneObject 和 GPUCullObject 两份数据。应对照静态帧、单项更新、非连续更新、删除换位和扩容检查范围及上传字节。
- 每个 registry 只有一块 m_updateBufferMapped。UploadManager::execute 以非阻塞 graphics 提交，复用的是上传命令槽。场景事务也会在帧录制时调用 syncToGpu。命令槽的完成并不能单独证明共享 staging 的最后一次读取已结束。需要核对调用方的完成证据并用连续更新复测。
- syncToGpu 在录制完成时清除脏标志。要覆盖录制放弃后的重试，以及提交成功但 Present 失败时保留上传结果。当前截图不能证明这两条路径，尚未确认实际覆盖或丢失事件。

A202/A203 的进展见第三批。A207–A210 的进展见第四批。第一批没有修改 Registry 的同步或资源生命周期。

## A204–A206 第二批 · 上传与提交

上面的单 staging 描述保留为改造前审计。当前 GPUSceneRegistry 分离私有场景初始上传与每槽增量上传。事务在封存资源清单前按实际帧槽数分配并登记所有 staging。普通图形上传通过 UploadManager 已等待的命令槽选择存储，首次使用或增长时按需分配。每个槽独立映射，显式刷新写入范围。代价是事务场景多预留每帧槽一份完整上传容量。当前没有加入额外 waitIdle。

- 私有场景首批复制记录在 submissionIndex 0，收到同队列有效 token 后确认。
- 事务帧在物理槽完成后记录更新。未提交时保留脏范围，提交成功后即使 Present 抛错也按该帧的 token 确认。
- Legacy 和 Android 批量上传须通过 GPUDrivenRenderer::executeUploadCommand 调用。任意外部命令缓冲没有已退休槽证明，会被拒绝。单次录制仅接受一次 Registry 写入。上传函数返回后才确认脏范围。
- lastSceneUpload 显示最近一次已确认上传的字节、合并范围数及全量标志。它不表示当帧上传量。初始场景与更新采用不同的存储，slot 数在本次 registry 生命周期内固定。

### 验证

macOS Metal Release，完整工程 `cmake --build build-macos-xcode26 --config Release --target all --parallel 8`。最终 Demo SHA-256 为 `f342ed575a8842453773a98b82c8a6600108ac46b28de11795aa648861f47ee1`。本机证据在 `out/p206/`。

| 证据 | 结果 |
| --- | --- |
| fourth.log、core.log、agent.log | 构建通过，25 个 GPU 源码合同、34 个 Agent 测试通过 |
| runtime.log、rhi.log、pass.log、rt.log | Runtime、RHI、Pass 及 5 项 RT 静态检查通过，RHI baseline 缺失警告保留 |
| final-static、final-edit | 隐藏窗口 40 帧，退出码 0；重命名、撤销、重做分别在帧 1、2、3 发布，Save As 重载语义一致 |
| compare-static、compare-edit | 第 39 帧对 A201 的改变像素比例均为零 |
| trace/runtime.log | 较早诊断构建记录 393 对象、1 段、69168 字节。FrameTrace 物理帧号 40 触发验证器拒绝，未计入通过结果 |

早期 transaction 和 transaction2 分别在相机未启动和同帧提前发布时失败。现将事务驱动放在相机初始化及 UI 最后一次发布之后，次帧边界接受变更。未修改验收帧号或图像门限。

重命名不保证触发物体数据增量复制。尚需实际 GPU 连续变换、删除换位、扩容、放弃重试、失败注入及多后端运行验证。A204–A206 保持部分完成。

## A202/A203 第三批 · 公共网格与材质资源

- A202 将借用的 `MeshRecord` 移至 `render/scene/`。加速结构和几何材质数据库直接依赖记录。Legacy MeshPool 与私有场景事务仍各自持有资源。glTF 和 SceneMeshData 共用几何分配逻辑，预留容量后再取句柄。扩容或场景发布后，消费者须重新解析记录。
- UploadManager 返回提交令牌。RenderDevice 只给本次录制新增的网格暂存缓冲和扩容前的旧缓冲关联令牌。MeshPool 非阻塞清理要求同一图形队列确认提交完成。无有效令牌的资源保留至停机等待完成后释放。统计使用登记的字节数，不能据此推算物理显存占用。
- A203 将 `MaterialResources` 从 RenderDevice 内部类型移至 `render/scene/`。初始化和更新共用材质绑定写入逻辑，按帧槽追踪版本。私有场景发布后保持其独立绑定。通用参数表和布局仍由 RenderDevice 管理。未改动 Shader ABI 或后端接口。

### 验证

macOS arm64 Metal Release，执行 `cmake --build build-macos-xcode26 --config Release --target all --parallel 8`。Demo SHA-256 为 `d6fdb7b2ed6d3d88059a5623765e621d586ce26f88282f55ce97e95add9e5d71`。证据位于 `out/p203/`。

| 证据 | 结果 |
| --- | --- |
| retirement.log、core.log、agent.log | 全工程构建通过，29 项 GPU 源码合同和 34 项 Agent 测试通过 |
| runtime.log、rhi.log、pass.log、rt.log | Runtime、RHI、Pass 和 5 项 RT 静态检查通过，RHI baseline 缺失警告保留 |
| final-static、final-edit | Sponza 隐藏窗口，退出码均为 0，退出耗时分别为 51 ms 和 61 ms。重命名、撤销、重做在帧 1、2、3 发布，另存后重载语义一致 |
| compare-static、compare-edit | 第 39 帧 1920×1080 PNG 与 A204–A206 对应用例逐像素一致，容差为零 |

事务用例使用私有场景资源。尚未在 GPU 上强制触发 Legacy 网格池扩容或材质槽连续更新，也未验证 Vulkan 和 D3D12。A202/A203 保持部分完成。

## A207–A210 第四批 · 运行时增量与场景统计

A207 的编辑器桥接层将候选对象投影成 GPUSceneDelta，只包含 generation handle、变换、包围球、可见性、材质索引和标志。Document、Undo、结构变更和发布仍由外层处理。发布时仍扫描候选对象，Registry 只对不同的数据重新打包一次。动画和单项更新走同一入口。脏标记按 dense 下标去重，删除时保留换入位置的标记并丢弃旧尾部。相同值不会清掉此前尚未提交的更新。

### A208/A209 数据映射

| 数据 | 逻辑来源 | 专用表示与有效期 |
| --- | --- | --- |
| Raster | 场景内 MeshHandle 的 generation 和 index | MeshRecord 的源顶点及索引范围。共享 arena 扩容后重新解析 |
| Meshlet | 同一 packMeshHandleKey，实例用 GPUSceneObjectHandle | 保留各自的簇范围和局部包围球。dense 下标会随删除换位 |
| RT | 同一个网格键，按 drawRecords 顺序解析实例 | BLAS 和几何材质库各自在一次重建内去重。保留连续打包的几何副本和实例着色表 |

网格键只在所属场景内有效。跨发布需确认场景所有者和拓扑版本，不可用键单独跨场景缓存地址。sceneTopologyVersion 是既有失效序号，编辑器重新发布也可能递增，不表示内容哈希。此次没有合并 GPU 物理布局。

### A210 统计口径

Registry 仅在结构或材质索引改变后重算逻辑总量。按有效网格键去重，三角形按每实例源 indexCount / 3 累计，包含隐藏实例，材质统计引用过的非 UINT32_MAX 索引。自动化结束时输出 [SceneStats]。active_meshlets 是当前路径的 Meshlet 数。indirect_valid 为 0 时忽略 indirect_draws，不能推断可见量为零。

### 一次构建与验证

macOS arm64 Metal Release，使用以下命令合并全工程构建和模型测试目标。BUILD_TESTING 关闭时该测试仅显式构建，无需配置缺源的完整 CTest 套件。

```sh
cmake --build build-macos-xcode26 --config Release --target all gpu_scene_registry_model_tests --parallel 8
build-macos-xcode26/Release/gpu_scene_registry_model_tests
```

证据在 `out/p210/`，Demo SHA-256 为 `816f595aa9b4d262aa6984a914c7edd50a441061fcadba5fa88389010bbca9bf`。

- build.log、model.log 记录构建与 CPU 模型。静态零上传，4 个对象全量计划 704 字节，非连续两项 352 字节，删除换位 176 字节。覆盖连续合并、放弃计划再算、容量不足、陈旧句柄、复用及统计失效。
- core.log、agent.log 分别通过 31 和 35 项。Runtime、RHI、Pass 和 5 项 RT 源码检查通过。RHI baseline 缺失警告保留。
- static、edit 的 Sponza 隐藏窗口均记录 393 实例、393 网格、262204 三角形、26 材质、3749 活跃 Meshlet。静态间接绘制读回无效，编辑事务有效且为 3749。另存重载语义一致。退出码均为 0，退出耗时约 45 和 77 ms。
- compare-static、compare-edit 的第 39 帧 PNG 与 A202/A203 对应用例逐像素一致，零容差。

阶段 Gate 仍部分通过。CPU 上传计划不证明真实 GPU 扩容、放弃录制或换位复制的正确性。待验证连续动画、删除及扩容前后的 GPU 数据，Legacy 网格扩容与连续材质更新，以及 RT 和其他后端运行路径。

## A204–A207 第五批 · Metal GPU 读回

隐藏窗口捕获新增可选参数 `--registry-check`，可与 `--editor-transaction` 同用。复用第四批的完整工程构建命令，以同一个 Demo 的 SHA-256 绑定两组运行，输出目录须为新目录。

```sh
exe=build-macos-xcode26/Release/Demo
sha=$(shasum -a 256 "$exe" | cut -d' ' -f1)
python3 -B -m tools.validation.capture --backend metal --exe "$exe" --expected "$sha" --registry-check --output out/registry-static
python3 -B -m tools.validation.capture --backend metal --exe "$exe" --expected "$sha" --registry-check --editor-transaction --output out/registry-edit
```

在固定窗口计时和截图结束后，Demo 使用同一设备、图形队列和独立 Registry。每次提交将两个 GPU 缓冲的活跃区间复制到不同的读回区。按真实令牌复用两个上传槽，扩容、丢弃命令和最终映射前显式等候诊断提交。检查每个实例的矩阵、包围球、材质、网格索引、标志、可见性对应的绘制范围和 LOD 层数。末尾 verified 标记仅在全量核对通过后输出。缺失、乱序或字节数错误均令捕获失败。普通帧无新增等待。默认超时保持总计 180 秒、退出 30 秒。

| 场景 | 活跃实例 | 实际上传字节 | 区间数 |
| --- | ---: | ---: | ---: |
| 初始化 | 4 | 704 | 1 |
| 静态 | 4 | 0 | 0 |
| 变换 | 4 | 176 | 1 |
| 连续变换并更新非相邻对象 | 4 | 352 | 2 |
| 删除换位 | 3 | 176 | 1 |
| 跨过 64 个槽扩容 | 65 | 11440 | 1 |
| 放弃录制后追加材质和可见性变更并重试 | 65 | 352 | 1 |

证据在 `out/p2gpu/`。macOS arm64 Metal Release，Demo SHA-256 为 `d43c103a16f75215c6a4455bc4ea141c2f67751dc6bf030246a298f652da8fee`。build.log 和 model.log 记录一次全工程构建及模型测试。static、edit 均通过 7 项读回，退出码 0，退出约 73 和 84 ms。另存重载语义一致。compare-static、compare-edit 对第四批对应截图零容差差异为零。31 项核心源码合同、36 项 Agent 测试、RHI、Runtime、Pass 和 5 项 RT 源码检查通过。RHI baseline 缺失警告仍在。

此证据覆盖独立测试数据在 Metal 上的真实上传和读回。Sponza 画面仍是原有静态与编辑事务回归。尚未覆盖动态场景绘制、GPU 在途扩容、提交失败注入、Legacy MeshPool 扩容、材质槽连续更新或其他后端。

## A202/A203 第六批 · 网格扩容与材质表更新

继续使用第五批的两条隐藏窗口命令。当前 `--registry-check` 还要求两条 SceneResources 日志，旧版 Demo 不能满足新增检查。

- MeshPool 在扩容搬移前加入 transfer 写入到 transfer 读取的显式依赖。测试在同一图形队列连续提交首次上传和双缓冲扩容，中间无 CPU 等待。确认原 MeshHandle 解析到新缓冲，第二个网格的首索引包含第一个网格的派生 LOD 长度。GPU 读回两份顶点和索引共 336 字节，逐字节一致。未绑定提交令牌的资源在清理中保留，完成后 4 个暂存缓冲和 2 个旧缓冲全部回收。
- MaterialResources 统一创建和扩展帧槽时的布局。测试创建两张独立 RHI 参数表和两个真实纹理视图，完成 7 次写入，检查每槽版本、跳过中间版本、失效占位及恢复。诊断表无绘制消费者。未验证着色器采样与在途更新拒绝。
- macOS arm64 Metal Release，Demo SHA-256 为 `b639dce02c4cc12bc2b414c405ce4bac583fbcad2d9b8312ddeb2b9c67fd4ce7`。证据位于 `out/p2resources/`。完整工程与模型测试同一次构建通过，31 项核心源码合同、36 项 Agent 测试、RHI、Runtime、Pass 和 5 项 RT 源码检查通过。RHI baseline 缺失警告保留。
- static 和 edit 均通过 7 项 Registry 读回和新增资源检查，退出码均为 0，退出约 40 和 113 ms。编辑事务另存重载语义一致。compare-static、compare-edit 对第五批第 39 帧 PNG 零容差差异均为零。

同队列连续提交不能证明两次执行在时间上重叠。尚缺动态场景实际绘制、强制在途资源压力、提交失败注入以及 Vulkan 和 D3D12 运行证据。

## A210 第七批 · 最终提交帧统计

复用第五批的两条隐藏窗口命令。使用 `--registry-check` 时，`result.json` 的 `scene_statistics.logical` 来自当前 Registry 和 Meshlet 路径。只在本次录制确实复制了剔除计数、帧序号和物理槽匹配、对应提交令牌有效时，才在截图后等候该令牌并读取两块 staging，输出 `scene_statistics.submitted`。普通渲染仍非阻塞。旧日志 SceneStats 的 indirect_draws 来自异步缓存，可能无效或滞后，不进入本次提交统计。

- inputs 和 tested 分别为剔除输入和 GPU 实际测试数。visible 必须与 compacted 及 opaque、alpha、transparent 三类之和一致。可见表示通过当前剔除规则，不能推断像素贡献。
- gbuffer_direct 在实际编码 drawIndexed 时计数。gbuffer_indirect 根据已编码的两条间接绘制指令，分别对 opaque 和 alpha 数量应用 maxDrawCount 再相加。统计仅覆盖 GBuffer，不含阴影、透明和后处理。
- 验证场景为非空 Sponza。自动化第 39 帧对应本次运行的渲染序号 41、槽 1。两组均为 393 实例、393 网格、262204 三角形、26 种引用材质、3749 活跃 Meshlet。GPU 测试并判定可见 3749 个，GBuffer 直接绘制 393 次、间接绘制 0 次。静态和编辑事务的拓扑序号分别为 2 和 5，比较场景数量时排除该失效序号。

macOS arm64 Metal Release，完整工程及模型测试一次构建。Demo SHA-256 为 `1260bfdb7373bc163a331ab320616b4341734121d94b9e259f832dd4c878186c`。本机证据在 `out/a210/`。repeatability.json 记录两组相同计数，static、edit 的 result.json 和 runtime.log 保留原值。两组均通过资源与 Registry 检查，退出码 0，退出耗时约 50 和 52 ms。compare-static、compare-edit 对第六批 PNG 逐像素一致。31 项核心源码合同、37 项 Agent 测试、RHI、Runtime、Pass 和 5 项 RT 源码检查通过。RHI baseline 缺失警告保留。
