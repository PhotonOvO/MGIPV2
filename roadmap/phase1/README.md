# Phase 1 运行时提取

本次只覆盖 macOS Metal Release 的 Demo 隐藏窗口路径。完整工程使用 Ninja Multi-Config 的 `all` 目标，未调用独立 Harness。现有工作树以 `533d55d` 为基底，包含未提交改动。源码及 CMake 缓存摘要见 `out/p01/source.json`，不能把本次结果记到基底提交或 Pilot 上。

| 编号 | 实现与证据 | 待验收 |
| --- | --- | --- |
| A101 | RenderDevice 通过 GPURuntime 初始化并持有 Device 及其队列。注入的事务设备使用 adoptDevice。先取得设备，再由显示路径协商帧槽数。 | 事务注入与多后端运行 |
| A102–104 | FrameScheduler 保留按 token 等待、重置、提交、放弃与回收的顺序。显示失败不清除已提交 token。 | 本版尚未注入 Present 失败或设备丢失，不能用正常退出替代 |
| A105–106 | UploadManager 和每槽 TransientAllocator 沿用共享运行时。先排空上传和帧槽，再释放外部 Surface，最后销毁 Device。 | 扩容、跨队列与压力复验 |
| A107 | Presentation 负责初始化 Surface、创建和重建 Swapchain，重置 acquire/signal 和图像状态。Surface 仍由宿主管理。 | 交互 resize、最小化及重建失败 |
| A108 | FrameContext 仅承载 GPU 对象、槽与提交身份。 | Legacy 消费方逐步接入 |
| A109–110 | Runtime 直接依赖检查已启用。 | RenderDevice 仍有管线资源及 ImGui，按 Phase 3/6 收尾，尚无独立链接验收 |
| A111–112 | 无窗口执行转为可选专项。当前验收使用 Demo 隐藏窗口。 | 专项生命周期和其他后端仍需独立证据 |

`architecture.runtime_boundary` 检查 GPURuntime、FrameContext、FrameScheduler、UploadManager 和 TransientAllocator 的直接 include，以及显示层引用和 waitIdle。它不检查传递链接。RHI 检查保留原有 baseline 缺失警告。Pass 检查结果为 binding_getter 0、renderer_deref 338、renderer_include 30。

见 [Phase 0 样本](../phase0/A002-A003-sponza.md)。当前图像通过，性能观察与跨平台证据仍开放。
