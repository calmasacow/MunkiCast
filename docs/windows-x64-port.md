<!--
SPDX-FileCopyrightText: MunkiCast contributors
SPDX-License-Identifier: GPL-3.0-or-later
-->
# Native Windows x64 MVP

Branch: `feat/windows-x64-port`, based on
`16158603e233d7880a15a3d16ba99b2bd8d395af` (verified against origin/main).
Work stays on the feature branch; no merge, tags or release. Linux remains the primary platform
under ADR-0001. This is an SDR, CPU-composited, video-only Windows MVP, not Linux feature parity.

## End-to-end scope and implementation

The existing QML workspace launches with a real supervised `munkicast-render.exe` process.
Native projects save/reopen, including Unicode paths. Colours, PNG/JPEG/WebP images, source
clones, groups and nested scenes use the shared scene plan and CPU compositor. Media Foundation
encodes video-only H.264 MP4. Encoder availability is negotiated at recording start; no GPU
encoder capability is assumed. A Windows Desktop Duplication screen backend is implemented,
but hardware capture acceptance remains a separate gate.

The original plan proposed MKV and later fragmented MP4. The implemented output uses the
system Media Foundation MP4 sink, avoiding a separately downloaded FFmpeg distribution.
Successful stop/finalization is required for a playable file; crash/power-loss recovery of
an unfinished MP4 is not qualified. Existing recording files are never overwritten. Rejected
start requests preserve an already running recording. Encoder, sink and finalize failures
are reported; partial files remain available for diagnosis.

| Area | Windows MVP implementation / limits |
| --- | --- |
| Build | Native MSVC/Ninja product graph in `cmake/WindowsProduct.cmake`; original Linux graph/presets retained |
| Documents | Shared ldoc/lsession; LockFileEx project lock; native journal append/truncate/flush/rotation; staged generation recovery |
| Atomic files | Win32 exclusive sibling temporary, destination DACL preservation, FlushFileBuffers, handle rename with POSIX replacement semantics |
| IPC | Overlapped message-mode local named pipes, owner/system ACL, remote clients rejected; authenticated peer PID, bounded queues, receiver-side DuplicateHandle and sender retention until ACK |
| Shared frames | Real HANDLE ownership, fixed-size file mappings, checked map bounds; Linux Resource remains its original Fd/memfd with original sealing and prefault behavior |
| Supervision | CreateProcessW, explicit inherited handle allowlist, suspended creation, kill-on-close Job Object, bounded shutdown |
| Render | Shared CPU compositor in separate process; Qt displays previews; Linux Vulkan/DRM backend untouched |
| Screen | D3D11/DXGI Desktop Duplication; exact chosen SDR/unrotated display, explicit source capture consent; cursor composition unavailable; retries after device loss without choosing another display |
| Recording | System H.264 encoder, MP4, Rec.709 limited-range NV12 input; CBR/VBR and GOP parameters; even canvas size, no rescale, default preset, no extra encoder options; decoder checks actual frames/timestamps |
| UI services | Qt native file chooser; GetProcessTimes/GetSystemTimes/GetProcessMemoryInfo/QStorageInfo telemetry; native UTF-8/long-path application manifest |
| Unavailable | Audio capture/mix/monitoring/encoding, camera/media/text/browser/game/window sources, VST, streaming, replay, projectors, GPU telemetry, hardware encode selection, HDR, stinger media |
| Integrations | Existing MCP bridge retained; OBS WebSocket explicitly unavailable; Linux secret-tool integration not a Windows credential store |

Unavailable source types remain visibly disabled; backend creation refuses them. Existing
unsupported project settings are retained. Audio mixer, streaming/replay controls and projector
menus disclose their limits. The title/status bar identifies the Windows MVP and video-only
output. Imported encodes must explicitly select Media Foundation and supported settings.
An imported screen requires consent and an exact display choice; no automatic display fallback.
Applying Windows screen settings explicitly turns off cursor composition and enables stopping
capture while hidden, as disclosed in the dialog. Loading a project preserves its original values.

Desktop capture uses CPU readback, not a GPU zero-copy pipeline. Software composition and
RGBA-to-NV12 conversion may miss deadlines at large canvas sizes; existing missed-frame counters
remain authoritative. Do not infer 4K/60 or gaming performance from the small deterministic tests.

## Dependencies and reproducible build

Validated baseline on Windows 11 x64: CMake 4.4.4, Ninja 1.13.2, MSVC toolset 14.44.35207
(compiler 19.44.35230.0), Qt 6.8.3 `msvc2022_64`. Windows SDK supplies D3D11, DXGI and Media
Foundation. Qt requires Core, Gui, Network, Qml, Quick, QuickControls2, Widgets, Multimedia,
WebEngineQuick and WebEngine's Positioning dependency. Include Qt ImageFormats for WebP.
Qt 6.8 exposes Shapes through its QML plugin; its C++ QuickShapes target is private in this version.

`cmake/WindowsDependencies.cmake` downloads source-only archives, verified by SHA256:

| Dependency | Version | SHA256 |
| --- | --- | --- |
| jsoncpp | 1.9.6 | `f93b6dd7ce796b13d02c108bc9f79812245a82e577581c4c9aabe57075c90ea2` |
| tomlplusplus | 3.4.0 | `8517f65938a4faae9ccf8ebb36631a38c1cadfb5efa85d9a72e15b9e97d25155` |

No downloaded binaries are committed. Qt's Multimedia deployment may include Qt's own FFmpeg
backend; MunkiCast's Windows recorder uses Media Foundation. Linux retains its existing FFmpeg
selection and dependencies. WebP decoding has a narrow Qt 6.8 workaround: its scanner demands
40 header bytes even for a valid smaller RIFF file. Only the in-memory decoder view is padded;
the original file and RIFF length remain unchanged. The existing tiny-WebP regression verifies it.

From the repository root, PowerShell:

```powershell
& 'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\Tools\Launch-VsDevShell.ps1' -Arch amd64 -HostArch amd64 -SkipAutomaticLocation
$env:QT_ROOT='E:\Development\Qt\6.8.3\msvc2022_64'
$env:PATH="$env:QT_ROOT\bin;$env:PATH"
cmake --preset windows-x64
cmake --build --preset windows-x64 -j 8
ctest --preset windows-x64 --output-on-failure -j 8
./build/windows-x64/bin/munkicast-ui.exe --check
./build/windows-x64/bin/munkicast-ui.exe --check --check-shot E:/Development/munkicast/build/windows-x64/workspace.png
./build/windows-x64/bin/munkicast-ui.exe --check-native --check-shot E:/Development/munkicast/build/windows-x64/workspace-native.png
./build/windows-x64/bin/munkicast-ui.exe
```

The Windows preset enables `/W4 /WX`. One warning suppression is scoped to generated Qt 6.8
QML cache sources (unreachable Qt conversion branches); authored code keeps warnings as errors.
Standard CRT functions retain their standard semantics. Builds stay outside source directories.
The standalone `tests/platform` harness remains available for the shared foundation only;
it is not a substitute for the root product build.

## Validation evidence

Raw local logs are retained under ignored `build/windows-x64/`: `configure.log`, `build.log`,
`ctest.log`, `focused.log`, `ui-check.log`, `native-ui-check.log`, `packaged-check.log`, `package-final.log` and CTest's
`Testing/Temporary/LastTest.log`. Earlier failed iterations remain diagnostic history;
the final configure/build/ctest logs are the acceptance record.

```text
100% tests passed out of 21
```

The root Windows suite includes 16 shared document/layout/session/core/theme executables,
28 compositor cases, fuzz/property checks, native transport/process checks and the two
application integration gates:

- `test_windows_pipeline`: real shared mappings and child-rendered pixels; retained/unread
  handle cleanup; backpressure/recovery; malformed packets; supervised child termination.
- `test_windows_product`: save/reopen Unicode project; render its real colour pixels in the
  product renderer; record H.264 MP4; reject duplicate start without stopping; preserve an
  existing file; decode at least ten NV12 frames with expected colour and increasing timestamps.
- `windows_shell_self_check`: load the actual QML workspace, export/reopen a Unicode native
  collection through Document, activate its scene and verify actual renderer pixels; preserve
  imported capture settings on load and apply the disclosed Windows limits only on Apply.

Atomic tests cover concurrent readers, restricted DACL retention, existing-file preservation,
Unicode, embedded NUL and sharing violations. Project/session tests cover locks, journal recovery,
interrupted staged saves and read-only failures. Golden JSON checkouts use LF for byte invariants.

## Portable staging and remaining release gates

```powershell
./tools/package-windows.ps1 -QtDirectory E:/Development/Qt/6.8.3/msvc2022_64
```

This creates `build/windows-x64/package` using windeployqt, with both product executables,
Qt/QML/plugins/resources, the MSVC redistributable installer and dependency license notices.
An existing staging directory is refused rather than deleted. The unused serial NMEA position
plugin is excluded because it requires QtSerialPort, which the product does not use.
The validated current stage is `build/windows-x64/package-final`. The UI resolves its renderer beside its own executable; deployment never depends on a baked-in
build-tree path. This is an unsigned local portable stage, not an installer or a signed release.

| Gate | Result / remaining acceptance |
| --- | --- |
| Native configure and full product build | Passed, MSVC warnings as errors |
| Root Windows CTest | 21/21 passed |
| Real QML app / project save-reopen / renderer pixels | Passed headless integration |
| Native recorded output / decode / collision preservation | Passed |
| Portable dependency staging | Passed windeployqt |
| Staged app with SDK removed from PATH | Passed native Windows launch/save-reopen/render; `packaged-check.log` |
| Desktop capture / permissions / hotplug / HDR / rotation | Backend compiled; interactive hardware acceptance outstanding |
| Native Windows window/graphics screenshot | Passed local `--check-native`; `workspace-native.png`, `package-workspace.png` |
| Long live-output / driver performance soak | Outstanding |
| Clean Windows machine / N edition Media Feature Pack / driver matrix | Outstanding |
| Installer, signing, redistribution review | Outstanding; no release performed |
| Linux runtime/sanitizers | No Linux runner/WSL available locally; original graph/presets retained, source review only |

Windows atomic rename requires Windows 10 1709+ and a supporting local filesystem; validated on
this machine's Windows 11 local volume. Power-loss transactions, alternate data streams and
network filesystems remain unqualified. Windows has no general unprivileged POSIX directory
fsync equivalent; native project directory flushing is explicitly best effort.

Follow-up phases: WASAPI audio, camera/media/source workers, D3D compositor and hardware encoding,
projectors, recording crash recovery, longer device/performance qualification, then installer and
signing. These require independent feature work and acceptance tests, not empty success stubs.
