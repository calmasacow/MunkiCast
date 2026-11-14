# SPDX-FileCopyrightText: MunkiCast contributors
# SPDX-License-Identifier: GPL-3.0-or-later
[CmdletBinding()]
param(
    [string]$BuildDirectory = "$PSScriptRoot/../build/windows-x64",
    [Parameter(Mandatory)][string]$QtDirectory,
    [string]$Destination = ""
)
$ErrorActionPreference = 'Stop'
$repoDirectory = (Resolve-Path -LiteralPath "$PSScriptRoot/..").Path
$buildPath = (Resolve-Path -LiteralPath $BuildDirectory).Path
if (!$Destination) { $Destination = Join-Path $buildPath 'package' }
if (Test-Path -LiteralPath $Destination) { throw "Destination already exists: $Destination" }
$deployTool = Join-Path $QtDirectory 'bin/windeployqt.exe'
if (!(Test-Path -LiteralPath $deployTool)) { throw "Missing windeployqt: $deployTool" }
$applications = @('munkicast-ui.exe', 'munkicast-render.exe', 'munkicast-source.exe', 'munkicast-vst.exe')
foreach ($application in $applications) {
    if (!(Test-Path -LiteralPath "$buildPath/bin/$application")) { throw "Build $application first" }
}
$stagePath = (New-Item -ItemType Directory -Path $Destination).FullName
$binaries = $applications | ForEach-Object { "$buildPath/bin/$_" }
Copy-Item -LiteralPath $binaries -Destination $stagePath
$stagedBinaries = $applications | ForEach-Object { "$stagePath/$_" }
& $deployTool --release --compiler-runtime --include-plugins qoffscreen --exclude-plugins qtposition_nmea --qmldir "$repoDirectory/apps/munkicast-ui/qml" --dir $stagePath @stagedBinaries
if ($LASTEXITCODE) { throw "windeployqt failed: $LASTEXITCODE; incomplete stage retained at $stagePath" }
Copy-Item -LiteralPath "$repoDirectory/LICENSE", "$repoDirectory/docs/windows-x64-port.md" -Destination $stagePath
$licensePath = (New-Item -ItemType Directory -Path "$stagePath/licenses").FullName
Copy-Item -LiteralPath "$buildPath/_deps/jsoncpp-src/LICENSE" -Destination "$licensePath/jsoncpp.txt"
Copy-Item -LiteralPath "$buildPath/_deps/tomlplusplus-src/LICENSE" -Destination "$licensePath/tomlplusplus.txt"
Copy-Item -LiteralPath "$buildPath/_deps/windows_rnnoise-src/COPYING" -Destination "$licensePath/rnnoise.txt"
Copy-Item -LiteralPath "$buildPath/_deps/windows_speexdsp-src/COPYING" -Destination "$licensePath/speexdsp.txt"
Copy-Item -LiteralPath "$buildPath/_deps/windows_msgpack-src/COPYING", "$buildPath/_deps/windows_msgpack-src/LICENSE_1_0.txt", "$buildPath/_deps/windows_msgpack-src/NOTICE" -Destination $licensePath
Copy-Item -LiteralPath "$buildPath/_deps/windows_ffmpeg_headers-src/COPYING.LGPLv2.1" -Destination "$licensePath/ffmpeg-lgpl-2.1.txt"
foreach ($library in @('avcodec-61', 'avformat-61', 'avutil-59', 'swscale-8', 'swresample-5')) {
    Copy-Item -LiteralPath "$buildPath/bin/$library.dll" -Destination $stagePath
}
# ponytail: unsigned local portable stage; qualify redistribution and clean machines before release.
Write-Output "Unsigned portable stage: $stagePath"
