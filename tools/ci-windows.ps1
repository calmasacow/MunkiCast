# SPDX-FileCopyrightText: MunkiCast contributors
# SPDX-License-Identifier: GPL-3.0-or-later
[CmdletBinding()]
param([switch]$Bootstrap)
$ErrorActionPreference = 'Stop'
$repoDirectory = (Resolve-Path -LiteralPath "$PSScriptRoot/..").Path
Set-Location -LiteralPath $repoDirectory
$vswhere = "${env:ProgramFiles(x86)}/Microsoft Visual Studio/Installer/vswhere.exe"
$visualStudio = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$visualStudio) { throw 'Install Visual Studio 2022 C++ Build Tools and the Windows SDK on the runner' }
& "$visualStudio/Common7/Tools/Launch-VsDevShell.ps1" -Arch amd64 -HostArch amd64 -SkipAutomaticLocation
$toolchain = "$repoDirectory/build/windows-x64/toolchain"
if ($Bootstrap) {
    $ProgressPreference = 'SilentlyContinue'
    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
    if (!(Test-Path -LiteralPath "$toolchain/python/Scripts/python.exe")) {
        $pythonCommand = Get-Command python.exe -ErrorAction SilentlyContinue
        if ($pythonCommand) { $pythonBase = $pythonCommand.Source }
        else {
            [void](New-Item -ItemType Directory -Force -Path $toolchain)
            $pythonInstaller = "$toolchain/python-installer.exe"
            Invoke-WebRequest -UseBasicParsing -Uri 'https://www.python.org/ftp/python/3.12.10/python-3.12.10-amd64.exe' -OutFile $pythonInstaller
            if ((Get-FileHash -LiteralPath $pythonInstaller -Algorithm SHA256).Hash -ne '67B5635E80EA51072B87941312D00EC8927C4DB9BA18938F7AD2D27B328B95FB') { throw 'Python checksum mismatch' }
            $install = Start-Process -FilePath $pythonInstaller -ArgumentList @('/quiet', 'InstallAllUsers=0', "TargetDir=`"$toolchain/python-base`"", 'Include_launcher=0', 'Include_test=0', 'PrependPath=0') -WindowStyle Hidden -Wait -PassThru
            if ($install.ExitCode) { throw "Python installation failed: $($install.ExitCode)" }
            $pythonBase = "$toolchain/python-base/python.exe"
        }
        & $pythonBase -m venv "$toolchain/python"
        if ($LASTEXITCODE) { throw 'Cannot create CI Python environment' }
    }
    $python = "$toolchain/python/Scripts/python.exe"
    & $python -m pip --disable-pip-version-check install cmake==3.31.6 ninja==1.11.1.4 aqtinstall==3.3.0
    if ($LASTEXITCODE) { throw 'CI build-tool installation failed' }
    $env:PATH = "$toolchain/python/Scripts;$env:PATH"
}
if (!$env:QT_ROOT) {
    $env:QT_ROOT = @('C:/Qt/6.8.3/msvc2022_64', 'E:/Development/Qt/6.8.3/msvc2022_64') |
        Where-Object { Test-Path -LiteralPath "$_/bin/windeployqt.exe" } | Select-Object -First 1
}
if (!$env:QT_ROOT -or !(Test-Path -LiteralPath "$env:QT_ROOT/bin/windeployqt.exe")) {
    if (!$Bootstrap) { throw 'Set QT_ROOT to Qt 6.8.3 msvc2022_64 or use -Bootstrap' }
    $env:QT_ROOT = "$toolchain/Qt/6.8.3/msvc2022_64"
    if (!(Test-Path -LiteralPath "$env:QT_ROOT/bin/windeployqt.exe")) {
        & $python -m aqt install-qt windows desktop 6.8.3 win64_msvc2022_64 --outputdir "$toolchain/Qt" `
            --modules qtmultimedia qtwebengine qtpositioning qtwebchannel qtwebsockets qtshadertools qtquick3d qtquicktimeline
        if ($LASTEXITCODE) { throw 'Qt SDK installation failed' }
    }
}
if (!$env:VULKAN_SDK) {
    $env:VULKAN_SDK = Get-ChildItem C:/VulkanSDK -Directory -ErrorAction SilentlyContinue |
        Sort-Object Name -Descending | Select-Object -First 1 -ExpandProperty FullName
}
if (!$env:VULKAN_SDK -or !(Test-Path -LiteralPath "$env:VULKAN_SDK/Bin/glslc.exe")) {
    if (!$Bootstrap) { throw 'Set VULKAN_SDK to a Vulkan SDK with glslc or use -Bootstrap' }
    $env:VULKAN_SDK = "$toolchain/VulkanSDK/1.4.363.0"
    if (!(Test-Path -LiteralPath "$env:VULKAN_SDK/Bin/glslc.exe")) {
        $sdkInstaller = "$toolchain/vulkansdk.exe"
        Invoke-WebRequest -UseBasicParsing -Uri 'https://sdk.lunarg.com/sdk/download/1.4.363.0/windows/vulkansdk-windows-X64-1.4.363.0.exe' -OutFile $sdkInstaller
        if ((Get-FileHash -LiteralPath $sdkInstaller -Algorithm SHA256).Hash -ne '94A82D378F7A5E3E54C9DB7D2FB7016AF136E14AC0A18DBF0F2F67A36352D141') { throw 'Vulkan SDK checksum mismatch' }
        $install = Start-Process -FilePath $sdkInstaller -ArgumentList @('--root', "`"$env:VULKAN_SDK`"", '--accept-licenses', '--default-answer', '--confirm-command', 'install') -WindowStyle Hidden -Wait -PassThru
        if ($install.ExitCode) { throw "Vulkan SDK installation failed: $($install.ExitCode)" }
    }
}
if ($Bootstrap -and !(Test-Path -LiteralPath "$env:LOCALAPPDATA/Programs/Inno Setup 6/ISCC.exe") -and
    !(Test-Path -LiteralPath "${env:ProgramFiles(x86)}/Inno Setup 6/ISCC.exe")) {
    $innoInstaller = "$toolchain/innosetup.exe"
    Invoke-WebRequest -UseBasicParsing -Uri 'https://github.com/jrsoftware/issrc/releases/download/is-6_7_3/innosetup-6.7.3.exe' -OutFile $innoInstaller
    if ((Get-FileHash -LiteralPath $innoInstaller -Algorithm SHA256).Hash -ne '9C73C3BAE7ED48D44112A0F48E66742C00090BDB5BEF71D9D3C056C66E97B732') { throw 'Inno Setup checksum mismatch' }
    $install = Start-Process -FilePath $innoInstaller -ArgumentList @('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', '/CURRENTUSER') -WindowStyle Hidden -Wait -PassThru
    if ($install.ExitCode) { throw "Inno Setup installation failed: $($install.ExitCode)" }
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
