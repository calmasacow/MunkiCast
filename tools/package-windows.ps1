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
foreach ($application in @('munkicast-ui.exe', 'munkicast-render.exe', 'munkicast-source.exe')) {
    if (!(Test-Path -LiteralPath "$buildPath/bin/$application")) { throw "Build $application first" }
}
$stagePath = (New-Item -ItemType Directory -Path $Destination).FullName
Copy-Item -LiteralPath "$buildPath/bin/munkicast-ui.exe", "$buildPath/bin/munkicast-render.exe", "$buildPath/bin/munkicast-source.exe" -Destination $stagePath
& $deployTool --release --compiler-runtime --include-plugins qoffscreen --exclude-plugins qtposition_nmea --qmldir "$repoDirectory/apps/munkicast-ui/qml" --dir $stagePath "$stagePath/munkicast-ui.exe" "$stagePath/munkicast-render.exe" "$stagePath/munkicast-source.exe"
if ($LASTEXITCODE) { throw "windeployqt failed: $LASTEXITCODE; incomplete stage retained at $stagePath" }
Copy-Item -LiteralPath "$repoDirectory/LICENSE", "$repoDirectory/docs/windows-x64-port.md" -Destination $stagePath
$licensePath = (New-Item -ItemType Directory -Path "$stagePath/licenses").FullName
Copy-Item -LiteralPath "$buildPath/_deps/jsoncpp-src/LICENSE" -Destination "$licensePath/jsoncpp.txt"
Copy-Item -LiteralPath "$buildPath/_deps/tomlplusplus-src/LICENSE" -Destination "$licensePath/tomlplusplus.txt"
# ponytail: unsigned local portable stage; qualify redistribution and clean machines before release.
Write-Output "Unsigned portable stage: $stagePath"
