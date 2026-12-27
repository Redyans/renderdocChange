# RenderDoc Bread · MuMu 12

## 使用

1. 启动 MuMu 模拟器，等安卓桌面加载完成，保持本地 ADB 调试开启。
2. 打开本目录的 RdcBread.exe。等几秒，在左下角「重放上下文」中选择 MuMu #0。名称可能是 MuMu #0 - OPPO PJJ110。已经打开 RDC 时，可通过「工具 → 管理远程服务器」刷新列表。
3. 选择设备后会启动 x64 远程服务。首次使用若 Android 要求授予助手文件访问权限，请核对助手名称并自行选择。完成授权后可再连接一次。
4. 在「启动应用程序」中选择可调试的游戏包名，例如 com.example.game。进入目标画面后再触发抓帧。MuMuNxMain.exe 仅管理 Windows 端模拟器窗口。
5. 切换真机时，保存当前抓帧，连接 USB 并允许调试，在同一菜单选择手机即可。若此前已有抓帧目标正在运行，请先检查目标列表，避免重复启动游戏。

## 设备发现

Windows 版从 MuMuPlayer 安装信息和各实例配置读取 ADB 端口。仅连接当前 MuMu 实例在本机回环地址监听的端口。若 ADB 已经用 emulator-5554 等名称识别同一实例，直接复用。默认只发现已启动的模拟器，不自动启动模拟器或游戏。此机使用 Unity SDK 的 platform-tools。若换电脑，需安装 Android SDK 并在设置中选择包含 platform-tools 的 SDK 根目录。

## 本机验证记录

MuMu 12 实例 #0，Android API 32，x86_64 系统运行 ARM64 版 Unity 游戏。通过 Android 的指令集映射选择 x64 图形层，验证了 OpenGLES 启动、抓取、重连及同一模拟器上的回放。第 4070 帧为 2560 × 1440 登录界面，包含 27 次绘制和 44 张纹理。首次捕获可能仍处于黑色启动帧。该结果不代表战斗场景、Vulkan、32 位游戏、其他模拟器或真机性能。

本地开发版保留原有 Bread AI、Shader 分段检查、BreadFrames 和 ARM 助手。旧安装目录保持独立。旧的 Android-Capture-Repair.md 记录的是早期真机版本，启动新版时请使用本目录的 RdcBread.exe。
