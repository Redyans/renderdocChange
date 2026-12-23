<?xml version="1.0" encoding="utf-8"?>
<TS version="2.1" language="zh_CN"><context><name>FrameAnalysis</name>
<message><source>Bread | Frame comparison and profiling</source><translation>Bread | 帧对比与性能分析</translation></message>
<message><source>Compare frames  /  GPU cost  /  Shader variants</source><translation>帧对比  /  GPU 耗时  /  着色器变体</translation></message>
<message><source>Drop RDC or Unity files here, or paste with Ctrl+V. Choose a replay target before adding RDC files.</source><translation>拖入 RDC、.shader、.compute 或按 Ctrl+V 粘贴。添加 RDC 前先选回放设备，第一个 RDC 为基准。</translation></message>
<message><source>Unity shader analysis</source><translation>Unity 着色器分析</translation></message>
<message><source>Compile Unity sources for Android and analyze offline</source><translation>编译 Unity 源码并离线分析 Android 着色器</translation></message>
<message><source>BreadFrames finds the project from each source path. The first Unity run may take a minute.</source><translation>按每个源码文件的路径自动查找 Unity 工程。首次启动 Unity 可能需要约一分钟。</translation></message>
<message><source>Browse…</source><translation>浏览…</translation></message>
<message><source>Unity editor</source><translation>Unity 编辑器</translation></message>
<message><source>Auto-detect a matching Unity 2022.3 editor</source><translation>自动查找匹配的 Unity 2022.3 编辑器</translation></message>
<message><source>Graphics API</source><translation>图形 API</translation></message>
<message><source>Standalone .compute files always use Vulkan.</source><translation>独立 .compute 文件始终使用 Vulkan。</translation></message>
<message><source>Analyze each source independently</source><translation>逐个分析各源码文件</translation></message>
<message><source>Compare other sources with the first .shader or .compute file</source><translation>以第一个 .shader 或 .compute 为基准，对比后续文件</translation></message>
<message><source>Compare with a previous results.json</source><translation>与历史报告 results.json 对比</translation></message>
<message><source>Comparison</source><translation>对比方式</translation></message>
<message><source>Previous report</source><translation>历史报告</translation></message>
<message><source>Select the results.json from a previous analysis</source><translation>请选择上次分析生成的 results.json</translation></message>
<message><source>All LODs, or enter 100, 300</source><translation>留空表示全部，例如 100, 300</translation></message>
<message><source>All passes, or enter comma-separated pass names</source><translation>留空表示全部，多个 Pass 名称用逗号分隔</translation></message>
<message><source>Vertex</source><translation>顶点</translation></message>
<message><source>Fragment</source><translation>片元</translation></message>
<message><source>Compute</source><translation>计算</translation></message>
<message><source>Stages</source><translation>阶段</translation></message>
<message><source>One set per line, separated by spaces. The empty set is always included.</source><translation>每行一组，关键词用空格分隔。始终包含空组合。</translation></message>
<message><source>Keyword sets</source><translation>关键词组合</translation></message>
<message><source>1 disables automatic pragma expansion. Maximum 256 per pass.</source><translation>1 表示不自动展开 pragma。每个 Pass 最多 256 种。</translation></message>
<message><source>Variant limit</source><translation>自动变体上限</translation></message>
<message><source>Use the core from Settings (%1)</source><translation>沿用“设置”中的核心（%1）</translation></message>
<message><source>Mali targets</source><translation>Mali 目标</translation></message>
<message><source>Apply</source><translation>应用</translation></message>
<message><source>Choose a valid Unity.exe or clear the path for automatic detection.</source><translation>请选择有效的 Unity.exe，或清空路径以自动查找。</translation></message>
<message><source>Enter comma-separated nonnegative LOD numbers.</source><translation>LOD 请输入非负整数，多个数值用逗号分隔。</translation></message>
<message><source>Select at least one shader stage.</source><translation>请至少选择一个着色器阶段。</translation></message>
<message><source>Select at least one Mali core.</source><translation>请至少选择一个 Mali 核心。</translation></message>
<message><source>Unity compilation is off. Only pragma estimates will be collected.</source><translation>Unity 编译已关闭，仅统计 pragma 变体估算。</translation></message>
<message><source>Unity · %1 sources · %2 · %3</source><translation>Unity · %1 个源码文件 · %2 · %3</translation></message>
<message><source>Mali core from Settings</source><translation>默认 Mali 核心</translation></message>
<message><source>Baseline: %1</source><translation>基准文件 %1</translation></message>
<message><source>Add a second Unity source or select a previous report as the baseline.</source><translation>请添加第二个 Unity 源文件，或选择历史报告作为基准。</translation></message>
<message><source>Local GPU</source><translation>本机 GPU</translation></message>
<message><source>Settings</source><translation>设置</translation></message>
<message><source>Executable</source><translation>工具路径</translation></message>
<message><source>Mali GPU core</source><translation>Mali 核心</translation></message>
<message><source>AMD ASIC</source><translation>AMD ASIC</translation></message>
<message><source>Cancel</source><translation>取消</translation></message>
<message><source>Save</source><translation>保存</translation></message>
<message><source>Vulkan shaders only (offline)</source><translation>Vulkan 着色器离线分析</translation></message>
<message><source>Local Vulkan replay is unavailable. Open the static shader report, or select the capture device and apply it to the row for GPU timing.</source><translation>本机无法回放这份 Vulkan 抓帧。可点“打开 MD 报告”查看着色器静态分析。需要 GPU 计时请选中该行，选择原手机，点“更新选中行”后重新分析。</translation></message>
<message><source>Thumbnails only</source><translation>仅缩略图</translation></message>
<message><source>ADB unavailable</source><translation>ADB 不可用</translation></message>
<message><source>Refresh devices</source><translation>刷新设备</translation></message>
<message><source>Build / test group (for regression checks)</source><translation>构建版本 / 测试组（回归检查用）</translation></message>
<message><source>Select captures and Unity sources</source><translation>选择抓帧文件与 Unity 源码</translation></message>
<message><source>Add files</source><translation>添加文件</translation></message>
<message><source>Apply to row</source><translation>更新选中行</translation></message>
<message><source>Remove</source><translation>移除</translation></message>
<message><source>GPU timing</source><translation>GPU 计时</translation></message>
<message><source>Only UnityPerMaterial and globals</source><translation>仅 UnityPerMaterial 和全局量</translation></message>
<message><source>RGB tolerance</source><translation>RGB 容差</translation></message>
<message><source>Allowed change (%)</source><translation>允许变化 (%)</translation></message>
<message><source>Optional: choose the exported original, then an edited GLSL copy.</source><translation>可选，先选择导出原件，再选修改后的 GLSL 副本。</translation></message>
<message><source>Original exported shader</source><translation>导出的原始着色器</translation></message>
<message><source>Modified GLSL source</source><translation>修改后的 GLSL 源码</translation></message>
<message><source>Add shader edit</source><translation>添加着色器修改</translation></message>
<message><source>Clear edits</source><translation>清空修改</translation></message>
<message><source>Output directory</source><translation>输出目录</translation></message>
<message><source>Exit status: </source><translation>退出状态：</translation></message>
<message><source>Run analysis</source><translation>开始分析</translation></message>
<message><source>Open Markdown</source><translation>打开 MD 报告</translation></message>
<message><source>Open HTML</source><translation>打开 HTML</translation></message>
<message><source>Mali Offline Compiler</source><translation>Mali 离线编译器</translation></message>
<message><source>Path to malioc.exe</source><translation>malioc.exe 路径</translation></message>
<message><source>List Mali cores</source><translation>读取 Mali 核心列表</translation></message>
<message><source>Find malioc.exe</source><translation>选择 malioc.exe</translation></message>
<message><source>Select Mali Offline Compiler</source><translation>选择 Mali 离线编译器</translation></message>
<message><source>No Mali cores were listed by the compiler</source><translation>编译器未返回 Mali 核心列表</translation></message>
<message><source>Mali core list unavailable</source><translation>无法读取 Mali 核心列表</translation></message>
<message><source>Choose malioc.exe and a Mali GPU core before starting.</source><translation>开始前请选择 malioc.exe 和 Mali GPU 核心。</translation></message>
<message><source>Mali configuration unavailable</source><translation>无法保存 Mali 配置</translation></message>
<message><source>Radeon GPU Analyzer</source><translation>Radeon GPU Analyzer</translation></message>
<message><source>Path to rga.exe</source><translation>rga.exe 路径</translation></message>
<message><source>List AMD ASICs</source><translation>读取 AMD ASIC 列表</translation></message>
<message><source>Find rga.exe</source><translation>选择 rga.exe</translation></message>
<message><source>Select Radeon GPU Analyzer</source><translation>选择 Radeon GPU Analyzer</translation></message>
<message><source>No AMD ASICs were listed by RGA</source><translation>RGA 未返回 AMD ASIC 列表</translation></message>
<message><source>RGA ASIC list unavailable</source><translation>无法读取 RGA ASIC 列表</translation></message>
<message><source>RGA configuration unavailable</source><translation>无法保存 RGA 配置</translation></message>
<message><source>Choose rga.exe and an AMD ASIC before starting.</source><translation>开始前请选择 rga.exe 和 AMD ASIC。</translation></message>
</context></TS>
