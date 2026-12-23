# Bread 帧对比与性能分析

Windows 本地 Development 版本 1.46.151 / Android 助手 151c。双击同目录上一级的 `BreadFrames.exe`，或在 RdcBread 的“工具 → 帧对比与性能分析”打开。无需另装 Python。主窗口要求管理员权限，独立分析窗口使用当前用户权限。

先选回放设备，从资源管理器将一个或多个 `.rdc` 直接拖到文件列表。也可以复制文件，点一下列表后按 Ctrl+V。文件按传入顺序追加，支持混入 `.shader`、`.hlsl` 和 `.cginc`。要指定基准，先单独拖入基准 RDC。拖入只添加任务，点“开始分析”才会执行。若从管理员权限的主窗口打开面板时 Windows 禁止拖放，请直接双击 `BreadFrames.exe` 以普通权限运行，或使用复制粘贴。

1. 先选本机 GPU 或已授权的 USB 设备，再添加 RDC。Android 远程服务一次仅接收一个客户端，在主窗口结束回放并断开设备后再运行独立分析。需要 ADB 在 PATH 中，手机解锁。分析会把 RDC 发往选定的回放设备。只使用可信文件和获准的设备。只看缩略图不触发回放。
2. 首个 RDC 为基准。可切换设备后再加文件，也可以选择一行再点“更新选中行”。同构建、同场景、同视角回归请填相同的构建标识。动画、分辨率和质量档差异均可能影响结果。未提供标识、不同标识、输出尺寸不同、参数采集不完整或含外部图像告警时需要人工复核。
3. 可同时添加 Unity Shader 源码。静态统计显式 pragma 组合和 skip_variants，不展开 include、宏条件、内置组合、平台、收集和剥离。捕获仅给出该帧出现的阶段源码或字节码指纹与绑定组合，不等于 Unity 项目的变体总量。
4. 点“开始分析”，完成后打开本地报告。点击列头可排序，展开查看材质值、资源规格、事件和静态指令出处。参数覆盖已反射的常量块与全局变量，每事件最多 4096 项。跨帧配对依据 Pass 路径、阶段指纹及几何计数，顺序配对和更换渲染器的配对须复核；不推断材质资产 GUID 或纹理像素一致性。
5. 先导出 Shader，另存修改后的 GLSL 文件，再点“添加着色器修改”，依次选原件和修改件。每个方案独立回放，按原件哈希、阶段和入口匹配，默认入口 main。输出是最后一个提供颜色附件的事件，不包含系统合成层。观察滑块、变化率与还原哈希，比较的是最终可见影响，不能单凭无变化判定编译失败。
6. 结果保存在所选目录的新子目录。每帧含 frame.json、图像和 shaders 目录。批量可用 `BreadFrames.exe --batch 计划.json`，计划格式参考窗口自动保存的同名 JSON。更换 out 为新目录再运行。退出码 0 表示任务完成，1 为文件或回放错误，2 为 Shader 修改失败，3 为图像超阈值，4 为需要复核。项目中的回放计时和资源指标仅作观察，不设性能合格线。

GPU 占比基于回放中有效的 Draw 和 Dispatch 计时之和。单个着色器显示使用它的调用占比，不是 GPU 硬件单阶段占用率。GLSL 使用 glslang -G 重新编译计数，SPIR-V 按指令长度遍历。函数体统计排除函数头尾、形参、标签、空操作和行号。数据不代表移动 GPU 原生 ISA、运行时执行次数或时钟周期。无数据时显示不可用。

## 从整帧排行定位 Shader 代码

1. 在 HTML 报告中选择一帧，查看“Shader 排行与着色器指令”。有回放计时时按关联占比降序排列，离线分析按函数体指令数排列。点击列头切换升序和降序。关联 GPU ms 汇总绑定该阶段且有计时的绘制或调度。一次绘制可能同时使用 VS 和 FS，两行都会计入它的完整用时。
2. 点击某行的“指令明细”，可同时筛选该入口的“Shader 指令类别”和“Shader 源码行明细”。点击“显示全部”恢复整帧列表。类别涵盖浮点、半精度、整数、布尔、复杂运算、输入、采样、读写、控制流和其他指令。分类无法给出硬件等待周期。
3. 静态占比按每个入口对应的模块函数体指令数计算，多入口模块会按入口重复计入。类别占比以该模块的分类总数为分母。行占比以整个模块的函数体指令数为分母，行内百分比以该行指令数为分母。例如一行对应 4 条指令，其中 3 条为采样，模块函数体共 20 条，则行占比为 20%，行内采样占比为 75%。
4. 源码位置来自 SPIR-V 中的调试行号，可能对应编译器生成的代码。缺失位置的指令仍计入分母，故所有行占比之和可能低于 100%。没有映射时只显示模块级数据。报告不会读取行号记录中的本地文件，也无法将静态指令占比换算为手机单行耗时。

Markdown 报告保留排行、指令类别和可用的源码行位置。可通过指纹、阶段和入口对应同一条记录，完整指纹见 JSON。旧报告需重新分析才能生成新增字段。

## RdcBread 主程序的 Shader 面板

本轮 ShaderOverview 本地开发版可直接运行同目录 `RdcBread.exe`，采用普通用户权限，支持资源管理器拖入 RDC。保留的 `RenderDocBread.exe` 是原有启动器，其权限行为未调整。其他发行目录的权限设置不受影响。

打开 RDC 后，在流水线状态中打开顶点、片元或计算 Shader，使用右侧“Shader 性能”面板。点击“扫描整帧”汇总绘制和调度中的 Shader 绑定，可取消扫描，并在当前事件和整帧之间切换。顶部支持按 Shader、阶段或入口筛选，点击列头按数字排序，双击行定位其首个事件并打开 Shader。扫描不覆盖光追调用。

关联 GPU 占比和关联 ms 使用事件浏览器的回放设备计时，按 Ctrl+T 采集。同一事件多个阶段共享整次事件时间，行间存在重叠。缺少所需事件计时时显示不可用。静态占比按每个阶段、资源和入口绑定对应的 SPIR-V 模块函数体指令计数，并非按运行次数加权。只有整个列表的静态计数完整时才显示分母。GLES 整帧扫描当前仅提供关联事件信息，单 Shader 分析后可补全当前 Shader 计数，其余 GLSL Shader 的批量指令统计请使用 BreadFrames 报告。

下方显示指令类别和源码行表。存在可靠源码映射时，源码左侧新增百分比侧栏，较高占比使用更深背景。点击侧栏或行表查看该行的类别数量和行内占比，双击行表跳转源码。缺少调试行号时显示不可用，不推测行位置。GLSL 行号属于抓帧导出的生成代码。静态行占比不能表示每行的实际 GPU 执行时间，当前没有硬件 Wait 采样数据。

## Unity Shader 源码分析

在文件列表中添加 `.shader` 或 `.compute` 后，打开 Unity 分析选项并指定与项目匹配的 Unity 2022.3 编辑器。图形 Shader 可选择 Android Vulkan 或 OpenGL ES 3，Compute Shader 使用 Vulkan。工具会从每个源文件定位 Unity 工程、解析工程和 Package Cache 中的 include 依赖，在独立临时工程中编译所选 LOD、Pass、阶段和关键字组合，再按阶段解析编译产物。首轮编译需要 Unity Editor，可能耗时较长。工程需能由当前机器上的 Unity 和 Android Build Support 正常编译。

Unity 分析支持将多个源文件逐个编译，也支持以列表首个 Shader 为基准比较其他源文件，或与历史 `results.json` 比较。可选生成顶点、片元和计算阶段结果，并对接已配置的 Mali Offline Compiler 与 RGA。每个源文件、LOD、Pass、变体、阶段和目标核心均作为独立条目写入 `report.md`、HTML 报告与 `results.json`。缺少对应阶段、依赖、目标工具或解析失败时，会显示明确的不可用状态和诊断，不会将缺失数据当作零。

“Unity Shader 静态排行”按后端、阶段、入口和完整产物指纹去重。相同产物在多个 Mali 核心上分析只计一次。通过“编译编号”查回原始文件、LOD、Pass 和关键词。复制产物指纹到类别或源码行表的筛选框，可查看对应的静态细分。

该流程分析的是 Unity 对指定配置重新编译得到的静态 Shader。它可以比较源码修改前后的静态指令统计和 Mali/RGA 静态编译结果，不能替代 RDC 回放，也不会得到实机单 Shader 阶段耗时或证明捕获中的材质实际使用了相同变体。Compute Bundle 当前仅支持 Unity 2022.3 Android Vulkan 生成的未压缩格式；其他 Unity 版本和压缩 Bundle 会明确报告不支持。SMOL-V 解码器以随工具编译的 `smolv` 辅助程序处理 RenderDoc 导出的 Vulkan Shader 数据。

开发集成使用 `install.ps1 -Application <完整的开发目录>`，需要 VS 2022 C++ 工具。修改中文翻译后在本目录运行 `lrelease frames_zh_CN.ts -qm frames_zh_CN.qm`，面板只加载编译好的 QM。报告为中文离线 HTML。旧目录和原始 RDC 均可保留。

## 报告位置

面板默认将报告写入 `BreadFrames.exe` 同级的 `BreadFrames/<应用名>/<任务编号>/`。选择“打开 MD 报告”阅读 `report.md`，选择“打开 HTML”筛选事件、查看参数和对比画面。分享时保留整个任务目录，确保图片和原始数据的相对链接可用。

自动归档以第一份 RDC 为准。优先使用 `BreadFrames/applications.json` 中完整路径对应的应用名，其次读取同目录中与抓帧路径和大小匹配的 `session.json`，最后使用文件名去掉常见抓帧后缀。可手动修改输出目录。命令行批量任务仍按计划中的 `out` 输出。

## Android Vulkan 抓帧

需要 GPU 计时和材质参数时，连接原手机，点“刷新设备”，选择对应的手机再拖入 RDC。如果文件已在列表里，先选中该行，选择手机后点“更新选中行”。确认行首显示手机型号，再点“开始分析”。

仅看着色器可选“Vulkan 着色器离线分析”（批量任务的 `target` 值为 `vulkan-static`）。此模式读取 RDC 内的 `vkCreateShaderModule`，按阶段、SPIR-V 哈希和入口去重。支持可选的 Mali 和 RGA 静态分析。模块可能未被绘制调用，离线统计不还原特化常量和实际执行路径。没有 GPU 耗时、逐事件材质、着色器替换或画面回归结果。

“本机 GPU”遇到 Vulkan 硬件不兼容时会尝试生成上述离线报告，保留原始诊断并返回 4（需要复核）。仍可点“打开报告”。不会自动上传 RDC 到手机。

## Mali Offline Compiler

可选启用 Arm Mali Offline Compiler (MOC)，按所选 Mali 核心对 RDC 实际使用的 Shader 做离线静态分析。主窗口右上角点“设置”，可选 `malioc.exe` 并从该版本读取核心列表。每个被识别的 Shader 会保存 Arm JSON 原报告到帧目录 `mali/`，报告页按变体显示 Mali 核心、算术/纹理/Load-Store/Varying 流水线的最长路径、最短路径和总周期估算，以及 MOC 提供的寄存器和 Shader 属性。导出的 Vulkan SPIR-V 以 `--vulkan --spirv` 编译。OpenGL ES GLSL 用 `--opengles` 编译。

MOC 只适用于可识别的 Vulkan SPIR-V 和 OpenGL ES Shader，且选择的 core 必须与真实目标兼容。D3D、Metal、无法识别的字节码和不匹配 API 会在结果中明确标记为不支持。对 GLSL 的报告只反映抓帧导出的 Shader 源码。抓帧时未记录或丢失的宏、特化常量和变体输入不会自动还原。MOC 周期表示目标 core 上的编译器静态模型估算。RenderDoc 事件 GPU ms 是回放计时中的独立指标，报告会分开呈现，且不会把事件耗时分摊到单个 Shader 阶段。

## Radeon GPU Analyzer

可选启用 Radeon GPU Analyzer (RGA)，针对 RDC 中捕获到的 Vulkan SPIR-V，选择 RGA 支持的 AMD ASIC 后生成 ISA 反汇编和资源统计 CSV。报告同时附上对应 Shader 阶段、哈希、按 AMD 反汇编指令地址标记统计的 ISA 指令数，以及可下载的原始产物。可在右上角“设置”中选取 `rga.exe`，并点“读取 AMD ASIC 列表”。工具路径与 ASIC 名称保存在便携目录 `frame_analysis/rga.json`。工具版本或 Shader 输入不兼容时会明确报告。

RGA 当前接入范围限于 Vulkan SPIR-V。RDC 的 OpenGL ES、D3D 和其他厂商字节码不会送进 RGA。RGA 生成的是所选 AMD 目标 ASIC 的静态编译结果，不是手机实测耗时。Sony Adreno、Mali 和 PowerVR 手机上都不能用它代表当前设备的原生 ISA 或 Shader 单阶段性能。RGA 官方 CLI 也提示要贴近实际 Vulkan 驱动行为需使用 live-driver 模式，BreadFrames 当前用的是离线模式。

RGA 官方项目采用 MIT 许可，不过 Windows 下载包包含第三方依赖和通知文件。可从 [GPUOpen 官方 RGA Releases](https://github.com/GPUOpen-Tools/radeon_gpu_analyzer/releases) 获取发行包，或在配置界面直接选择安装位置。随 BreadFrames 的本地便携候选保留 `LICENSE.txt` 和 `RGA_NOTICES.txt`，仅使用 Vulkan 离线 CLI，并排除了官方包中仅供 live Vulkan / D3D12 模式使用的 AMD Vulkan driver 与 Microsoft `D3D12Core.dll`。因此这不是完整 RGA GUI/驱动发行。官方参数参考：[RGA README](https://github.com/GPUOpen-Tools/RGA/blob/master/README.md) 和 [CLI 参数源码](https://github.com/GPUOpen-Tools/RGA/blob/master/source/radeon_gpu_analyzer_cli/kc_parse_cmd_line.cpp)。

Arm 官方下载、CLI 参考和 EULA 分别见 [Arm Performance Studio](https://developer.arm.com/tools-and-software/arm-performance-studio)、[Mali Offline Compiler 教程](https://learn.arm.com/learning-paths/mobile-graphics-and-gaming/ams/malioc/) 和 [Arm Development Tools EULA](https://developer.arm.com/documentation/109779/latest/)。Arm 要求下载前接受 EULA。BreadFrames 不把 MOC 可执行文件复制进仓库，也不随项目的标准发布包分发该专有工具。安装后可从 Arm 安装目录选择工具。需要将个人便携副本与 Bread 放在同一目录时，可在不超出已接受 EULA 范围的前提下，把同一 MOC 安装中的 `mali_offline_compiler` 整个目录放在 `frame_analysis/mali_offline_compiler/`，重启面板后会自动发现。单独拷贝 `malioc.exe` 不足以确保 DLL 和其他依赖完整。Arm 工具的第三方再分发须另行确认具体授权。

在“设置”中读取核心或 ASIC 列表、选择目标并点“保存”。主界面的勾选框控制本次分析使用的工具。MOC 配置保存在 `frame_analysis/malioc.json`，RGA 配置保存在 `frame_analysis/rga.json`。两者都可选择外部安装路径，配置文件路径支持相对便携目录保存。单元测试：`python util/frame_analysis/tests/test_mali.py` 和 `python util/frame_analysis/tests/test_rga.py`。接入真实 MOC 或 RGA 后还需选定工具支持的目标，并用实际抓帧 Shader 检查产物。静态结果不证明连接手机使用相应 GPU。
