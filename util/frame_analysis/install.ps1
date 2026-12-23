param([Parameter(Mandatory)][string]$Application)
$ErrorActionPreference = 'Stop'
$dest = (Resolve-Path -LiteralPath $Application).Path
foreach ($file in @('python36.dll', 'pymodules\renderdoc.pyd', 'PySide2\QtWidgets.pyd')) {
    if (-not (Test-Path -LiteralPath (Join-Path $dest $file))) { throw "Missing $file in $dest" }
}
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
$vc = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
$obj = Join-Path ([IO.Path]::GetTempPath()) ("BreadFrames-" + [guid]::NewGuid() + ".obj")
try {
    & "$PSScriptRoot\build.cmd" $vc $obj $dest
    if ($LASTEXITCODE) { throw 'BreadFrames build failed' }
} finally {
    if (Test-Path -LiteralPath $obj) { Remove-Item -LiteralPath $obj }
}
$target = Join-Path $dest 'frame_analysis'
if (-not (Test-Path -LiteralPath (Join-Path $dest 'qt.conf'))) {
    [IO.File]::WriteAllText((Join-Path $dest 'qt.conf'), "[Paths]`nPlugins=qtplugins`n")
}
New-Item -ItemType Directory -Force -Path $target | Out-Null
Get-ChildItem -LiteralPath $PSScriptRoot -File | Where-Object { $_.Extension -in '.py','.html','.qm','.ts','.md','.cs' } | Copy-Item -Destination $target -Force
$maliTarget = Join-Path $target 'mali_offline_compiler'
New-Item -ItemType Directory -Force -Path $maliTarget | Out-Null
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'mali_offline_compiler\README.txt') -Destination $maliTarget -Force
$rgaTarget = Join-Path $target 'rga_tool'
New-Item -ItemType Directory -Force -Path $rgaTarget | Out-Null
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'rga_tool\README.txt') -Destination $rgaTarget -Force
$smolvSource = Join-Path $PSScriptRoot 'smolv'
$smolvTarget = Join-Path $target 'smolv'
New-Item -ItemType Directory -Force -Path $smolvTarget | Out-Null
$buildDir = Join-Path ([IO.Path]::GetTempPath()) ("BreadSmolv-" + [guid]::NewGuid())
New-Item -ItemType Directory -Path $buildDir | Out-Null
try {
    & "$smolvSource\build.cmd" $vc $buildDir $smolvTarget
    if ($LASTEXITCODE) { throw 'BreadSmolv build failed' }
    Copy-Item -LiteralPath "$smolvSource\LICENSE.txt" -Destination $smolvTarget -Force
} finally {
    foreach ($name in @('decode.obj','smolv.obj')) {
        $object = Join-Path $buildDir $name
        if (Test-Path -LiteralPath $object) { Remove-Item -LiteralPath $object }
    }
    [IO.Directory]::Delete($buildDir)
}
