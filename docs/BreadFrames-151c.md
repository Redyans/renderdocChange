# Bread 1.46.151 · Android 151c 与帧分析

在 [新版目录](../dist/RenderDocBread-1.46.151-151c-Frames/) 中运行 [RenderDocBread.exe](../dist/RenderDocBread-1.46.151-151c-Frames/RenderDocBread.exe)，在“工具”菜单选择“帧对比与性能分析”。也可以直接运行 [BreadFrames.exe](../dist/RenderDocBread-1.46.151-151c-Frames/BreadFrames.exe)。详见 [操作与数据口径](../util/frame_analysis/README.md)。保留原 151b 目录和旧捕获。此版本仅在本机交付，未提交、未发布。

## 2026-12-19 本机结果

- 八个原生工程编译通过，静态审核通过，两个 ABI 的助手 APK 签名 v1、v2、v3 通过。Android 151c 修订强制区分旧助手。同签名覆盖更新保留已有许可。独立窗口调用分析工作进程生成报告的隐藏自检通过，主 GUI 需要 UAC 提升，未手动验证完整菜单流程。
- Sony XQ-FE72、Android 16、ARM64、4 KB 页、游戏 b1766。通过交付目录的 Python 接口启动，进入大厅 [抓取 32458 帧](../output/android-capture-repair/device-verification/sony-20261218T195504/sony-1.46.151c.rdc)，108 次绘制、16 次计算调度、98 张纹理。断开后 [第二次连接并抓取 101482 帧](../output/android-capture-repair/device-verification/sony-20261218T205450/sony-1.46.151c.rdc)，助手 PID 9242、游戏 PID 9541 保持不变。两帧均回放成功，会话记录的设置恢复并回读一致。助手保留在设备，未清游戏数据。手工拔线、首次权限申请和旧进程偶发崩溃尚未完成复测。
- [交付版批量报告](../output/android-capture-repair/151c-report/index.html) 包括新 Sony 大厅帧、菜单收起的 Sony 旧帧、Pixel 10 b1770 有菜单旧帧。三帧均在 Sony 回放。Sony 有无菜单两帧变化 54.86%，超过 1% 阈值，作为有差异的样本，不能据此推断版本回归。Pixel 分辨率、画质档及版本不同，报告要求人工复核。Pixel 有资源名编码警告，保留可读的反射数据。顺序配对只作为线索。
- [重复回放对照](../output/android-capture-repair/151c-repeat/index.html) 两次使用同一个 Sony RDC，2527200 个像素的 RGB 误差峰值为 0，事件明细差异 0。对两份 Sony 捕获独立修改最终 Blit 的绿色通道，均产生可见差异，取消修改并重新导出的文件与原图逐字节相同。报告滑块逻辑通过脚本检查，未做浏览器手动验收。示例 Unity 源码的 8 种组合来自合成测试，未读取 Unity 构建剥离清单。
- 新 Sony 帧的 GPU 计时覆盖 124 个绘制及调度事件，总和为 31.039 ms。最终后处理 6.865 ms，占 22.12%。其中 EID 1258 的绘制为 4.922 ms，占 15.86%，其片元 GLSL 重新编译后有 1642 条函数体 SPIR-V 操作。75 个阶段着色器中 73 个可计数。两个 GLSL ES 3.00 无法在不修改代码的情况下转成 SPIR-V。指令数不能换算硬件耗时，计时来自回放，不能代表实际游戏 FPS。
- [CPU 微基准](../output/native-rdc-perf/probe-results.txt) 使用 341000 个合成 API 事件，校验中位数由 143.646 ms 降为 3.797 ms，2000 次 EID 查询由 421.110 ms 降为 0.342 ms，另需建索引约 1.681 ms。校验工作集峰值增量降低，未测整体 GUI 峰值。Sony 104 MB 旧帧在 151c 重复打开约 99 和 100 秒，远程切换事件平均约 1.57 秒，仍与旧测量同量级。网络传输、GPU 重放、初始化及大文件整体体验未证明改善。

## 兼容性与后续验证

修正外部采样器单元保存、EGLImage 引用跟踪和 Vulkan AHB 分配与绑定。未重建受外部生产者控制的视频内容，涉及外部存储时检查 `[BREAD_EGLIMAGE_UNRESOLVED]`。旧捕获没有标记也可能丢失内容。尚需 Pixel 在线重测、Vulkan AHB 和 AVPro 视频场景、ARM32、16 KB 页及大型 RDC 端到端验收。原始黑屏本次没有复现。
