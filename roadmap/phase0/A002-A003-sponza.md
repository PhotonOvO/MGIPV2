# AR-M00 · Sponza 基线候选

状态为 UNAPPROVED。复用 H01 的 macOS Metal Release 隐藏窗口构建。1920×1080，平移停止，固定 dt，8/24/8 帧，TAA 开、DDGI 关。第 39 帧与 H01 参考 PNG 的 RGBA 像素比较三次，差异像素均为零。该结果只说明同配置可重复，不代表画质正确，尚无 Bistro 覆盖。

另三次不截图，每次 32 个样本。CPU Pass 总和的单次均值范围 2.232–3.103 ms，中位数 2.618 ms。GPU 对应范围 8.945–10.281 ms，中位数 9.331 ms。不能作为整帧关键路径或回归阈值。待补整帧时间、内存、更多重复采样及审批。

- H01 参考 PNG SHA-256 `76dc0c2412c14e991d77b7a739cf9ac0f2c60039a4af81fc030f8d072616e4b3`
- 本机证据 `out/ar-m00/sponza-01/summary.json`，SHA-256 `c970b91f72395058d19e694c36305fd19835f25940dd6a73b4ae9ac0dbfbd5cb`
- sample-0 至 2 为截图，sample-3 至 5 为计时。六次均正常析构退出。

复现时使用新目录。

```sh
python3 -B -m tools.validation.baseline --build out/h01/integration --sha 768be341f6cdc2ebd72665c70c14133bee6af675 --expected 6addfe3b73b93b96cdee80d4ea56c352f3d39f344417e50bfc8c2bddda98124e --output out/ar-m00/sponza-02
```

## Phase 0/1 隐藏窗口复测

本地候选，未经参考图审批。基底 `533d55d` 加工作树，macOS 27.3 arm64，Metal Release。使用 Demo 的 csm-translate-stop、固定 dt 0.0166666667、8/24/8 帧、1920×1080、TAA 开、DDGI 关、无 UI。第 39 帧位置 (8,1.5,1)，yaw/pitch (180,0)。保留默认 overlay。每组 3 次截图，另 3 次不截图，每次 32 个间隔。未主动开启 Metal 调试层、Shader Validation 或捕获。

| 候选 | CPU Pass 和 ms | GPU Pass 和 ms | 提交间隔 ms | 进程峰值 RSS 字节 |
| --- | ---: | ---: | ---: | ---: |
| 提取前 `out/p01/sponza` | 2.566 | 9.025 | 10.318 | 1540734976 |
| 最终 `out/p01/final-sponza` | 2.169 | 11.671 | 14.064 | 1533657088 |

耗时为三次运行均值的中位数。提交间隔为相邻两次 submitSceneFrame 返回的墙钟间隔，含等待和调度。RSS 为进程启动至写指标时的峰值。尚缺 GPU 整帧时间戳及显存峰值。提交间隔由 10.02–10.90 ms 增至 11.99–15.97 ms，有回归风险，需交错复跑并检查 GBuffer 和 CSM，不能据此归因或批准性能基线。

两组截图 SHA-256 均与上面的 H01 候选一致。最终可执行文件 SHA-256 为 `d6170dad577cf66693ef7dd6df8502e8a78ff0f7d4c86244de6e6f5f2de99f25`。见各组 summary.json、timing-*/metrics.json、最终 assets.json 及 `out/p01/compare/metrics.json`。本次未生成 PFM。

原始 Bistro 的 Mesh_568.003 法线 accessor 2907 顶点 4608 含 NaN，见 `out/p01/bistro-check/capture-0/runtime.log`。仅在输出目录将该法线替换为相邻顶点法线 (0,1,0) 后，场景快照为 3381509486 字节，超过 268435456 字节上限。见 `out/p01/derived/patch.json` 和 `out/p01/bistro-final/capture-0/runtime.log`。没有更改原始资源、放宽限制或把副本当参考图。

复现时从同次完整构建记录取得可信 Demo 摘要，使用新目录。

```sh
python3 -B -m tools.validation.window_baseline --scene sponza --exe build-macos-xcode26/Release/Demo --expected <Demo_SHA256> --output <新目录>
```
