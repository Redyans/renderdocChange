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
Get-ChildItem -LiteralPath $PSScriptRoot -File | Where-Object { $_.Extension -in '.py','.html','.qm','.md' } | Copy-Item -Destination $target -Force
