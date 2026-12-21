# Android 抓帧修复移植说明

## 151c 当前入口

2026-12-19 后续开发版见 [帧分析与真机结果](BreadFrames-151c.md)。下文记录 151b 版本，保留用于回退和复盘。

本次将此前 RenderDoc 1.24 案例中的通用修复移植到本仓库的 RenderDoc 1.46 / Bread 1.46.151。旧版二进制、APK、诊断探针和临时启动脚本均未作为新版运行组件复用。

## 本地使用

1. 从 [RenderDocBread.exe](../dist/RenderDocBread-1.46.151-Android-151b-Fixed/RenderDocBread.exe) 打开本次 Development/x64 版本。完整目录为 `G:\renderdocChange\dist\RenderDocBread-1.46.151-Android-151b-Fixed`。启动器调用同目录的 `RdcBread.exe`，两者都要求 Windows 管理员权限。保留整个目录，尤其是 `plugins/android` 和 `pymodules`。
2. 手机解锁并允许 USB 调试，在桌面端选对应的 Android 设备。当前机器的用户 PATH 里有 Unity 2022.3.62f3 的 ADB。其他机器若找不到设备，可以在 Android 设置中指定含 `platform-tools` 的 SDK 根目录。
3. 新设备首次连接时，助手可能会打开系统的“所有文件访问权限”页。确认是本版助手并允许后，返回再连接一次。Sony 首轮握手被该页面中断，授权后重新连接成功。两台测试设备均已处理，未手工替换 APK。
4. 从新版启动可调试的游戏，在 OpenGLES 正常出帧、目标场景已经显示时抓 1 帧。若要查大厅 UI，触碰空白处唤出菜单后立即抓取。打开下方 RDC 时优先连接原手机做远程回放。

## 修复范围

| 位置 | 处理 |
| --- | --- |
| `renderdoc/driver/gl/gl_hooks.cpp` | unsupported 函数已取得下一层地址后，避免被后续平台分发入口覆盖 |
| `renderdoc/driver/gl/egl_hooks.cpp` | 支持 configless EGL context，从当前 surface 解析配置，检查查询结果并初始化参数，销毁 context 时清理记录 |
| `renderdoc/driver/gl/gl_driver.cpp` | 将捕获能力状态归到实际 GLES driver |
| `renderdoc/driver/gl/gl_common.cpp`、`gl_driver.h`、`gl_resources.cpp` | 为 external OES texture 增加独立索引、槽位和 binding/target 映射 |
| `renderdoccmd/CMakeLists.txt` | 从 `globalconfig.h` 读取 Android package base 和助手修订，统一 APK、Manifest、Java package 与输出路径 |
| `renderdoccmd/android/AndroidManifest.xml` | helper 的 target SDK 默认升级到 34，可通过 CMake 参数配置 |
| `renderdoc/android/android.cpp` | API 30 及以上安装重试保留 `--force-queryable`，版本检查包含助手修订，ADB 转发名称与 Android 实际监听名称一致 |
| `renderdoccmd/renderdoccmd_android.cpp` | 优先读取桌面发送的 `breadultracmd` Intent 参数，同时兼容旧 `renderdoccmd`，修复服务启动后立即退出 |
| `renderdoc/serialise/serialiser.cpp` | 补齐原基线 `EndChunk` 显式模板特化声明，修复 Android Clang 编译错误 |
| `renderdoc/driver/vulkan/vk_layer_android.cpp` | Android 转发函数使用本仓库已有导出符号，修复原基线链接错误 |
| `renderdoc/driver/vulkan/vk_replay.cpp` | 使用显式空句柄比较，兼容 ARM32 的 Vulkan 非分派句柄类型 |
| `CMakeLists.txt` | ARM64 共享库使用 16 KB ELF 页对齐，兼容采用 16 KB 页的 Android 设备 |

保留本仓库原有 EGLImage wrapper、标准功能和 ARM32 支持。未修改已有隐藏、反检测等功能。

## 桌面与助手配对

Android 助手身份如下。

- ARM64 包名为 `org.breadultra.launch.arm64`。
- ARM32 包名为 `org.breadultra.launch.arm32`。
- `versionCode` 沿用核心版本 `146`。
- `versionName` 为基线 Git hash 加 `-android-capture-151b`。
- `RENDERDOC_ANDROID_PACKAGE_REVISION` 是额外的助手修订标识，保留 Git hash 的真实基线含义。
- 两份 APK 放在桌面核心库旁的 `plugins/android/`。

本次额外区分助手修订，是为了避免同一个 Git 基线的未修复助手被判定为最新。后续修改助手行为时，应同时更新该标识并重编桌面核心与 APK。

设备验证发现原分支桌面已发送 `breadultracmd`，Android helper 却仍只读取 `renderdoccmd`。因此安装成功后，helper 没有收到服务命令并退出，桌面连接被拒绝。151b 同时保留新旧参数兼容，并更新助手修订，使刚安装过早期诊断版的手机也会自动更新。

进一步检查发现，桌面 ADB 转发目标使用 `breadultra_` 前缀，而 Android 服务实际绑定和目标进程发现均使用 `renderdoc_`。现已将桌面转发统一到实际监听名称，同时覆盖远程服务和目标控制连接。此项只影响桌面编译产物，151b APK 保持配对。

## 构建要点

Android 分别配置 `arm64-v8a` 和 `armeabi-v7a`，使用 Release、原生 API 23、`c++_static`、SDK platform 34、build-tools 34.0.0 和 target SDK 34。构建保留 GLES 与 Vulkan。

Windows 交叉编译需要在本机执行的 `include-bin.exe` 生成器。`HOST_NATIVE_CPP_COMPILER` 包装脚本接收 `source.cpp -o output.exe`，调用 MSVC 时将第三个参数原样交给 `/Fe`，避免重复添加 `.exe`。这是构建辅助程序，不能由 Android 编译器生成。

Windows 使用 Development/x64、`ReplayOptimizeDevelopment=true`、`/m:2` 和明确的 `SolutionDir`。核心、捕获库、命令行助手、shim、GUI、launcher 以及两个 Python binding 均从本次源码编译。AI/MCP hosts 使用封存依赖重新冻结，UEX 使用固定 .NET SDK 自包含发布。

本地交付保留标准依赖清单，使用独立输出目录，不覆盖已安装或正在运行的程序。正式发布继续使用仓库原有发布流程与门禁。

## 2026-12-18 至 19 日真机结果

测试使用上述目录的 `pymodules/renderdoc.pyd` 和配套 APK，调用设备枚举、远程服务、启动游戏、TargetControl、复制、同机远程 OpenCapture 和纹理导出接口。游戏为 `com.xverse.projectacg` 的可调试版本。两个设备均为 ARM64、4 KB 页。Pixel 10 为 Android 17、游戏 b1770，Sony XQ-FE72 为 Android 16、游戏 b1766，两者不能作为同包机型对照。

| 手机与大厅状态 | 帧号 | RDC 字节数 | 动作 / 绘制 / 纹理 | 回放图与记录 |
| --- | ---: | ---: | ---: | --- |
| [Pixel 10 菜单显示](../output/android-capture-repair/device-verification/pixel10-20261218T161756/pixel10-1.46.151b.rdc) | 175525 | 227085802 | 452 / 129 / 104 | [输出](../output/android-capture-repair/device-verification/pixel10-20261218T161756/replay-output.png) · [记录](../output/android-capture-repair/device-verification/pixel10-20261218T161756/session.json) |
| [Pixel 10 菜单收起](../output/android-capture-repair/device-verification/pixel10-20261218T144445/pixel10-1.46.151b.rdc) | 4775 | 145377185 | 285 / 74 / 83 | [输出](../output/android-capture-repair/device-verification/pixel10-20261218T144445/replay-output.png) · [记录](../output/android-capture-repair/device-verification/pixel10-20261218T144445/session.json) |
| [Sony XQ-FE72 大厅](../output/android-capture-repair/device-verification/sony-20261218T155235/sony-1.46.151b.rdc) | 12575 | 103867945 | 253 / 51 / 77 | [输出](../output/android-capture-repair/device-verification/sony-20261218T155235/replay-output.png) · [记录](../output/android-capture-repair/device-verification/sony-20261218T155235/session.json) |

三份 RDC 均通过报送长度、复制后 SHA-256 复核、重新打开和缩略图读取，且同机回放能看到人物及环境。Pixel 首次抓取前截图有菜单，实际抓帧已相隔 1294 帧，RDC 缩略图和回放中菜单均已收起。再次连接原游戏进程，在唤出菜单后抓到第 175525 帧，缩略图和回放输出都能看见菜单。第二次使用系统 PATH 找到 ADB，复用了原远程服务。导出的 PNG 取自最后一个有颜色输出的动作，未校验最终系统合成画面的逐像素一致性。

在 Sony 上，首次等候场景超过测试脚本的 30 分钟期限。重连旧进程后没有收到新帧。另一次启动即抓到约 324 KB 黑底帧，仅可用于说明启动阶段输出。重启游戏时两次记录到旧进程 RenderThread 的 SIGABRT，其中一次调用栈为系统 `libhwui` 中的 `VulkanManager::initialize` 和 `Readback::copySurfaceInto`。原因尚未确定。最终大厅帧来自新启动的进程，抓帧和回放均成功。Pixel 登录时曾出现 GL 纹理类型相关诊断，未阻止本次抓帧。

所有记录均为本机文件，保存在 `output/android-capture-repair/device-verification`。交付目录旁的 [静态审核](../dist/RenderDocBread-1.46.151-Android-151b-Fixed.static-audit.json) 仅覆盖构建阶段，共 8725 个文件。运行证据以表中各次会话为准。

## 验证边界

当前命令环境无管理员权限，直接启动 GUI 时 Windows 要求提升权限。已验证交付目录的实际核心和手机端，尚未验收 GUI 点击流程。ARM32 和 ARM64 16 KB 页设备未做实机验证。当前游戏内结果限于 OpenGLES，大厅可见时已完成抓取，未复现原先的游戏黑屏，未确定其根因。

1.46 分支已有的 `glEGLImageTarget*` wrapper 仍以透传为主。本次 external texture 跟踪修复没有补齐外部图像内容获取、同步、序列化与回放重建。存在视频、相机等外部图像资源的帧，仍可能缺少对应资源内容。

本地构建未做正式发布验收。其他手机、场景或 Vulkan 游戏仍需单独核对。

## 设备与主机状态

- 保留游戏数据及原有其他助手，两个设备均保留 151b 助手和已授予的所有文件访问权限。可在系统特殊应用权限页按需收回。测试结束断开控制连接，已经运行的游戏进程可能继续显示抓帧提示。
- 两机最终会话的 `settingsRestored` 均为真，已记录的 GPU 调试设置和属性回读一致。Pixel 原本就启用了旧实验层，恢复后仍指向旧实验包，后续应由新版启动游戏。Pixel 早期未记录助手专属属性和 `debug.rdoc.RENDERDOC_CAPOPTS` 的初始值，无法确认这些项与任务开始时完全一致。
- 早期测试曾写入用户目录 `%APPDATA%\BreadUltra\BreadUltra.conf`，未留原始备份。交付时查到 `SDKDirPath` 为空，未猜测或覆盖原值。后续测试使用独立配置目录。构建时 .NET 首次运行生成了用户级 ASP.NET Core HTTPS 开发证书，未执行信任操作。

## 回退

本次源码修改保留在本地任务分支，未提交或推送。旧版桌面安装和游戏数据保持原样。桌面可通过原有完整目录继续使用旧版。手机端恢复需要另行核对实际安装的助手和 GPU 调试设置，切换桌面目录不会自动恢复设备状态。
