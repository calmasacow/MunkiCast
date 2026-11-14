<!--
SPDX-FileCopyrightText: MunkiCast contributors
SPDX-License-Identifier: GPL-3.0-or-later
-->
# Native Windows x64 sources

Branch: `feat/windows-x64-port`, based on
`16158603e233d7880a15a3d16ba99b2bd8d395af` (verified against origin/main).
Work stays on the feature branch; no merge, tags or release. Linux remains the primary platform
under ADR-0001. This is an SDR, CPU-composited Windows port with H.264/AAC recording; full Linux feature parity remains outside this phase.

## End-to-end scope and implementation

The existing QML workspace launches with a real supervised `munkicast-render.exe` process.
Native projects save/reopen, including Unicode paths. Colours, PNG/JPEG/WebP images, source
clones, groups and nested scenes use the shared scene plan and CPU compositor. Media Foundation
encodes H.264/AAC MP4, or video-only MP4 when audio is disconnected. Encoder availability is negotiated at recording start; no GPU
encoder capability is assumed. Screen capture uses Windows Desktop Duplication. A shared, supervised Qt source worker now
handles text/countdowns, media, playlists, slideshows, browsers, cameras/capture cards and
Windows Graphics Capture windows. Game Capture uses that same window path; it does not inject
into an exclusive-fullscreen game. Blackmagic sources use a device exposed by its Windows
capture driver, not the Linux DeckLink SDK backend; Blackmagic hardware is not available here.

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
| Screen | D3D11/DXGI Desktop Duplication; exact chosen SDR/unrotated display, explicit source capture consent; cursor composition unavailable; retries without display fallback; actual fixture pixels verified |
| Window/game | Qt Windows Graphics Capture; exact HWND/process identity checked before matching a unique public Qt window title; duplicate titles refused, closed windows require reselection; actual pixels verified |
| Camera/card | Qt camera driver; exact symbolic-link identity, runtime format enumeration, driver-preferred Auto mode or strict supported explicit mode; stalled capture restarts its worker; Elgato 4K60 Pro MK.2 tested |
| Worker sources | Existing shared text/countdown, slideshow, media, playlist and WebEngine rendering; real frame/PCM transport; hidden lifecycle controls retained |
| Audio | WASAPI input/output loopback and monitoring; DirectShow card audio available even in RDP; exact hardware/name pairing, never microphone fallback; existing shared routing/mixer and supported DSP |
| Browser audio | Windows process-tree loopback (build 20348+), verified non-silent PCM; browser playback also uses the system output, so avoid monitoring it twice |
| Recording | System H.264/AAC encoder, MP4, mixed 48 kHz stereo bus audio or video only; Rec.709 limited-range NV12 video; CBR/VBR and GOP parameters; even canvas size, no rescale, default preset, no extra encoder options; decoder checks actual frames/timestamps |
| UI services | Qt native file chooser; GetProcessTimes/GetSystemTimes/GetProcessMemoryInfo/QStorageInfo telemetry; native UTF-8/long-path application manifest |
| Unavailable | VST/noise suppression, streaming, replay, projectors, GPU telemetry, hardware encode selection, HDR, stinger media, transparent WebM alpha with the installed Qt decoder |
| Integrations | Existing MCP bridge retained; OBS WebSocket explicitly unavailable; Linux secret-tool integration not a Windows credential store |

All existing source kinds are offered on Windows; hardware sources require their installed
Windows driver. Device identities and user settings are retained across project save/reopen.
Unsupported output/filter features still disclose their limits. New Windows projects include
a Program AAC encode connected to their Recording output. Imported encodes must explicitly
select Media Foundation and supported settings. Audio inputs, mixer controls and monitoring
are active; a missing exact audio device produces an error rather than choosing a microphone.
An imported screen requires consent and an exact display choice; no automatic display fallback.
Applying Windows screen settings explicitly turns off cursor composition and enables stopping
capture while hidden, as disclosed in the dialog. Loading a project preserves its original values.

Desktop capture uses CPU readback, not a GPU zero-copy pipeline. Software composition and
RGBA-to-NV12 conversion may miss deadlines at large canvas sizes; existing missed-frame counters
remain authoritative. The Elgato driver preferred 3840x2160 at 60 fps on this machine. The bounded
CPU conversion/transport path delivered roughly 18 fps at that mode during acceptance; this is
not full-rate 4K/60 support. Its event queue drops excess input before conversion instead of
starving transport and restarting. Choose a lower supported mode for higher throughput; GPU
conversion/transport remains follow-up work. No 4K/60 or gaming performance claim is made.

## Dependencies and reproducible build

Validated baseline on Windows 11 x64: CMake 4.4.4, Ninja 1.13.2, MSVC toolset 14.44.35207
(compiler 19.44.35230.0), Qt 6.8.3 `msvc2022_64`. Windows SDK supplies D3D11, DXGI and Media
Foundation. Qt requires Core, Gui, Network, Qml, Quick, QuickControls2, Widgets, Multimedia,
WebEngineQuick, WebEngineWidgets and WebEngine's Positioning dependency. Include Qt ImageFormats for WebP.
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
`ctest.log`, `sources-configure.log`, `sources-build.log`, `sources-ctest.log`, `focused.log`, `ui-check.log`, `native-ui-check.log`, `packaged-check.log`, `package-final.log` and CTest's
`Testing/Temporary/LastTest.log`. Earlier failed iterations remain diagnostic history;
the latest `sources-build.log` and `sources-ctest.log` are the expanded-source acceptance record.

```text
100% tests passed out of 22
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
  imported capture settings on load and apply the disclosed Windows limits only on Apply;
  click Add Source, select/create all 15 source types and verify their settings dialogs;
  apply a generated slideshow fixture and verify its first worker frame appears in the QML
  settings preview (including the initially empty-frame binding); confirm the AAC-connected
  Recording destination remains selectable, then start/stop a real
  recording through Preview using that destination and verify its finalized file.
- `test_windows_sources`: text transparency, slideshow changes, decoded media/playlist changes,
  browser pixels, and non-silent browser process/media audio over real worker transport.
- `test_windows_product` additionally verifies worker pixels through the actual renderer,
  AAC encoding/decoding with a known tone and timestamps, and disconnecting the recording tap.

Atomic tests cover concurrent readers, restricted DACL retention, existing-file preservation,
Unicode, embedded NUL and sharing violations. Project/session tests cover locks, journal recovery,
interrupted staged saves and read-only failures. Golden JSON checkouts use LF for byte invariants.

## Hardware acceptance on this machine

The connected Game Capture 4K60 Pro MK.2 had live HDMI. Commands and raw results:

```powershell
./build/windows-x64/bin/test_windows_sources.exe --list-devices
./build/windows-x64/bin/test_windows_sources.exe --capture-card
./build/windows-x64/bin/test_windows_product.exe E:/Development/munkicast/build/windows-x64/bin/munkicast-render.exe --capture-card
./build/windows-x64/bin/test_windows_sources.exe --window-check
./build/windows-x64/bin/test_windows_sources.exe --audio-loopback
```

`elgato-check.log`: 60 real 3840x2160 worker frames, negotiated 60 fps, about 18 delivered fps;
965760 stereo PCM samples, non-silent peak 0.50229. HDMI audio was captured concurrently with
video through the card's exact DirectShow audio input. RDP exposes only Remote Audio through
WASAPI on this session; DirectShow exposes the physical card audio independently.

`elgato-product-check.log`: actual renderer/mixer produced a 91-frame, three-second H.264/AAC
recording. System decoders read 32148480 video bytes and 1171456 float PCM bytes, audio peak
0.425191. The generated recording and `elgato.png` remain local under ignored build output.
`window-check.log` verifies real window/game-window pixels and the known fixture in an actual
1920x1080 desktop frame. `audio-loopback-check.log` verifies WASAPI monitoring/output capture
with a 0.02-amplitude tone. These are explicit hardware/desktop gates, not unconditional CI tests.

## Portable staging and remaining release gates

```powershell
./tools/package-windows.ps1 -QtDirectory E:/Development/Qt/6.8.3/msvc2022_64
```

This creates `build/windows-x64/package` using windeployqt, with UI, renderer and source-worker executables,
Qt/QML/plugins/resources, the MSVC redistributable installer and dependency license notices.
An existing staging directory is refused rather than deleted. The unused serial NMEA position
plugin is excluded because it requires QtSerialPort, which the product does not use.
The offscreen platform plugin is explicitly included because isolated source workers use it.
The stable local launch is `build/windows-x64/package-final/munkicast-ui.exe`. All three existing
stages (`package`, `package-final`, `package-sources`) were refreshed with matching product
executables and worker dependencies after the source expansion; the earlier `package` and
`package-final` executables had retained the MVP's disabled-source list. The UI resolves its
renderer beside its own executable; deployment never depends on a baked-in
build-tree path. This is an unsigned local portable stage, not an installer or a signed release.

| Gate | Result / remaining acceptance |
| --- | --- |
| Native configure and full product build | Passed, MSVC warnings as errors |
| Root Windows CTest | 22/22 passed |
| Real QML app / project save-reopen / renderer pixels | Passed headless integration |
| Native recorded output / decode / collision preservation | Passed H.264 and AAC, known-tone decode and real HDMI recording |
| Portable dependency staging | Passed windeployqt |
| Staged app with SDK removed from PATH | Passed native launch/save-reopen/render, worker pixels/audio, AAC encode/decode and actual Elgato recording; `packaged-sources-ui-check.log`, `packaged-sources-check.log`, `packaged-product-check.log`, `packaged-elgato-check.log` |
| Elgato video + HDMI audio | Passed simultaneous worker capture and real renderer/mixer/recording/decode |
| Native text/media/playlist/slideshow/browser | Passed real worker pixels; browser process audio passed |
| Desktop/window/game capture | Passed native known-fixture pixels with consent |
| Hotplug / HDR / rotation / driver matrix | Not qualified; HDR/rotated desktop capture remains unavailable |
| Blackmagic hardware | Windows capture-driver path implemented; no Blackmagic device available to qualify |
| Source dialog selection/creation | All 15 source types passed real pointer clicks and settings opening in the delivered package; `delivered-source-check.log` |
| Settings first-frame refresh | Fixed the QML binding's missing initial generation dependency; generated slideshow regression passes without hardware |
| Elgato through actual UI | Passed `package-final/munkicast-ui.exe --check-native --check-capture-card`; exact card selection, Apply, reopen, live settings picture, detected mode; `delivered-source-dialog.png-capture.png` |
| Native Windows window/graphics screenshot | Passed packaged `--check-native`; `delivered-source-dialog.png` |
| Long live-output / driver performance soak | Outstanding |
| Clean Windows machine / N edition Media Feature Pack / driver matrix | Outstanding |
| Installer, signing, redistribution review | Outstanding; no release performed |
| Linux runtime/sanitizers | No Linux runner/WSL available locally; original graph/presets retained, source review only |

Windows atomic rename requires Windows 10 1709+ and a supporting local filesystem; validated on
this machine's Windows 11 local volume. Power-loss transactions, alternate data streams and
network filesystems remain unqualified. Windows has no general unprivileged POSIX directory
fsync equivalent; native project directory flushing is explicitly best effort.

Follow-up phases: GPU compositor/conversion/transport and hardware encoding, transparent WebM alpha,
projectors, recording crash recovery, longer device/performance qualification, then installer and
signing. These require independent feature work and acceptance tests, not empty success stubs.
