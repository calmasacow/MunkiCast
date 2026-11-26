# SPDX-FileCopyrightText: MunkiCast contributors
# SPDX-License-Identifier: GPL-3.0-or-later
[CmdletBinding()]
param()
$ErrorActionPreference = 'Stop'
$repoDirectory = (Resolve-Path -LiteralPath "$PSScriptRoot/..").Path
Set-Location -LiteralPath $repoDirectory
$vswhere = "${env:ProgramFiles(x86)}/Microsoft Visual Studio/Installer/vswhere.exe"
$visualStudio = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$visualStudio) { throw 'Install Visual Studio 2022 C++ Build Tools and the Windows SDK on the runner' }
& "$visualStudio/Common7/Tools/Launch-VsDevShell.ps1" -Arch amd64 -HostArch amd64 -SkipAutomaticLocation
if (!$env:QT_ROOT) {
    $env:QT_ROOT = @('C:/Qt/6.8.3/msvc2022_64', 'E:/Development/Qt/6.8.3/msvc2022_64') |
        Where-Object { Test-Path -LiteralPath "$_/bin/windeployqt.exe" } | Select-Object -First 1
}
if (!$env:QT_ROOT -or !(Test-Path -LiteralPath "$env:QT_ROOT/bin/windeployqt.exe")) {
    throw 'Set QT_ROOT to Qt 6.8.3 msvc2022_64 with Multimedia, WebEngine, Positioning, WebChannel, WebSockets and Quick3D/QuickTimeline'
}
if (!$env:VULKAN_SDK) {
    $env:VULKAN_SDK = Get-ChildItem C:/VulkanSDK -Directory -ErrorAction SilentlyContinue |
        Sort-Object Name -Descending | Select-Object -First 1 -ExpandProperty FullName
}
if (!$env:VULKAN_SDK -or !(Test-Path -LiteralPath "$env:VULKAN_SDK/Bin/glslc.exe")) {
    throw 'Set VULKAN_SDK to a Vulkan SDK with glslc (validated: 1.4.363.0)'
}
$env:PATH = "$env:QT_ROOT/bin;$env:VULKAN_SDK/Bin;$env:PATH"
$env:QT_QPA_PLATFORM = 'offscreen'
cmake --preset windows-x64
if ($LASTEXITCODE) { throw "Configure failed: $LASTEXITCODE" }
cmake --build --preset windows-x64 --parallel 4
if ($LASTEXITCODE) { throw "Build failed: $LASTEXITCODE" }
ctest --preset windows-x64 --output-junit build/windows-x64/ctest.xml
if ($LASTEXITCODE) { throw "Tests failed: $LASTEXITCODE" }
# Hardware-only capture/projector/soak checks remain separate from this service-session job.
$stagePath = "$repoDirectory/build/windows-x64/package-ci-$env:CI_JOB_ID"
& "$PSScriptRoot/package-windows.ps1" -QtDirectory $env:QT_ROOT -Destination $stagePath -Installer
$env:PATH = "$env:WINDIR/System32;$env:WINDIR;$env:WINDIR/System32/Wbem"
& "$stagePath/munkicast-ui.exe" --check *> build/windows-x64/portable-ui.log
if ($LASTEXITCODE) { throw "SDK-free portable UI check failed: $LASTEXITCODE" }
