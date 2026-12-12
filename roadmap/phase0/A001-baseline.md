# A001 — Legacy Renderer 基线（本次实际记录）

## HEADLESS 接入后的复核

以下初次审计记录保留作历史对照。当前本机已初始化 resources 子模块，Sponza 可用。[H00](../headless/README.md) 已取得 macOS Metal 隐藏窗口运行样本。H01 已在隔离候选 768be34 验证构建与运行绑定。尚缺受保护的 A002 参考图、API Validation 和 A003 可比性能证据。历史命令只列出 Demo，今后 H01 要求构建完整默认目标图。

## 源码

| 项 | 值 |
| --- | --- |
| 仓库 | `PhotonOvO/MGIP`（本地 `Projects/MGIP`） |
| worktree | `.worktrees/dev_hybridRT` |
| 分支 | `dev_hybridRT` |
| commit | `533d55de5aa628a540705ed795174011fe642655` |
| 工作区状态 | 有未提交改动（`AGENT.md`、`tools/agent/*`、`tools/validation/*`、`validation/*`、`tests/agent/*`、`roadmap/*`、`docs/*` 为本次 Phase 0 与 agent 框架内容；`resources` 为未初始化 submodule） |

`git status --short` 的未提交内容属于本次 Phase 0 / agent 框架工作，不是渲染器改动。
后续授权任务必须固定在已提交 SHA 上（编排器拒绝 `HEAD` 作为授权 base）。

## 构建环境

| 项 | 值 |
| --- | --- |
| OS | macOS 27.3（build 26C5056a），Apple Silicon（arm64） |
| Xcode | 27.2（27B52） |
| CMake / Ninja | 4.5.1 / 1.13.2 |
| Python | 3.14.6（`/opt/homebrew/opt/python@3.14`） |
| GPU / API | Metal 4（`DEMO_ENABLE_METAL4=ON`） |

## 实际可用的构建配置

```sh
cmake -S . -B <out>/build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DUSE_SLANG=ON \
  -DDEMO_RHI_CONTRACT_ONLY=OFF -DDEMO_EDITOR_CORE_ONLY=OFF -DDEMO_SKIP_BOUNDARY_CHECK=OFF \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=26.0 \
  -DDEMO_ENABLE_METAL4=ON -DDEMO_ENABLE_VULKAN=OFF \
  -DFETCHCONTENT_FULLY_DISCONNECTED=ON
cmake --build <out>/build --parallel 8 --target Demo
```

依赖不重新下载：`FetchContent` 需要既有 `_deps` 缓存。本机已验证的缓存是
`build-macos-vulkan/_deps`（765 MB，含 `Slang-macos-aarch64-2026.3.1`），通过
`MGIP_DEPENDENCY_CACHE` 交给 `tools/validation/project.py`，或直接用
`build-macos-vulkan` 增量构建。

- 全量 `Demo` 构建：609 步，本机 ~7 分钟，链接 `Demo`（14.4 MB）成功。
- 增量构建：无源码改动时 8 步内完成。

## 可运行后端

| 后端 | 状态 | 说明 |
| --- | --- | --- |
| Metal 4（macOS） | 可构建 | `build-macos-vulkan` / `build-macos-xcode26`；尚未做运行期画面/验证层记录 |
| Vulkan（macOS，MoltenVK 路径） | 未验证 | 本 checkout 未配置 `DEMO_ENABLE_VULKAN=ON` 构建 |
| Vulkan（Windows） | 未验证 | 当前设备不可用，`smoke.windows.vulkan` 在 policy 中为 `BLOCKED` |
| D3D12（Windows） | 未验证 | 同上 |

## CLI 入口（`app/MinimalLatestApp.cpp`）

支持的自动化相关参数（节选，实际以 `--help` 为准）：

```text
[--no-ui] [--hidden-window] [--auto-exit] [--frames=N] [--scene=PATH]
[--no-post|--taa] [--ssr] [--no-ddgi|--ddgi-smoke]
[--metrics-output=PATH] [--capture-sync-dir=PATH] [--capture-control-frame]
```

**注意**：`--no-ui` 只停止 UI 录制；`--hidden-window` 仍创建 GLFW 窗口、Swapchain 并初始化
ImGui。两者都不是真正 headless（对应架构路线图 A111/A612）。真正 headless 目前不存在。

## 初次审计时未验证 / 阻塞

- 运行期画面与 GPU Validation：缺 `resources/` 资产（submodule 未初始化），且没有批准的
  固定相机/参考图配置（A002）。
- Windows DX12/Vulkan：本机无 Windows worker。
- 性能基线（A003）：未做 Release 采集；`tools/validation` 目前没有 GPU/CPU 时序采集用例。
