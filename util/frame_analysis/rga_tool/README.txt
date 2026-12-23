Radeon GPU Analyzer portable offline-analysis files

This folder contains the official Windows x64 Radeon GPU Analyzer CLI package for
offline Vulkan SPIR-V analysis, with its original licenses and notices preserved.
The optional AMD Vulkan live driver and Microsoft D3D12Core.dll are omitted because
BreadFrames uses RGA's offline Vulkan mode only. Other RGA GUI/live-driver features
may require the original unmodified official package.

BreadFrames looks for rga.exe in this folder or its bin subfolder. You can also
select rga.exe from another location in the Frame comparison and profiling panel.
RGA is an AMD-target offline analyzer. It does not measure an Android phone's GPU.

Official project and releases:
https://github.com/GPUOpen-Tools/radeon_gpu_analyzer
