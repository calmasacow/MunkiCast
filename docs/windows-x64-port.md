<!--
SPDX-FileCopyrightText: MunkiCast contributors
SPDX-License-Identifier: GPL-3.0-or-later
-->
# Native Windows x64 sources

Branch: `feat/windows-x64-port`, synchronized with `origin/main` at
`d7f8786e68b7dfd858fbb892780c20921d1b5622`.
Work stays on the feature branch; no merge into main, tags or release. Linux remains the primary platform
under ADR-0001. Native Windows source/output parity is implemented below; release qualification and the remaining GPU transport/HDR work are tracked separately.

## End-to-end scope and implementation

The existing QML workspace launches with a real supervised `munkicast-render.exe` process.
Native projects save/reopen, including Unicode paths. Colours, PNG/JPEG/WebP images, source
clones, groups and nested scenes use the shared scene plan with a native Vulkan compositor and CPU fallback. The shared FFmpeg output backend uses Media Foundation H.264 and native AAC for recording, RTMP streaming and replay, or video only when audio is disconnected. Encoder availability is negotiated at recording start; no GPU
encoder capability is assumed. Screen capture uses Windows Desktop Duplication. A shared, supervised Qt source worker now
handles text/countdowns, media, playlists, slideshows, browsers, cameras/capture cards and
Windows Graphics Capture windows. Game Capture uses that same window path; it does not inject
into an exclusive-fullscreen game. Blackmagic sources use a device exposed by its Windows
capture driver, not the Linux DeckLink SDK backend; Blackmagic hardware is not available here.

Output now reuses the existing shared recorder/encoder with Qt's installed FFmpeg 7.1 DLLs.
Runtime negotiation tries the hardware H.264 MFT, then software; an explicit hardware option
remains strict. This machine selected the NVIDIA H.264 Encoder MFT at 1080p60. Fragmented MP4
and saved MKV replay clips decode after forcibly terminating the renderer. That proves process
interruption recovery, not power-loss durability. Existing files are never overwritten.
Rejected starts preserve active output; errors retain partial files for diagnosis.

| Area | Windows MVP implementation / limits |
| --- | --- |
| Build | Native MSVC/Ninja product graph in `cmake/WindowsProduct.cmake`; original Linux graph/presets retained |
| Documents | Shared ldoc/lsession; LockFileEx project lock; native journal append/truncate/flush/rotation; staged generation recovery |
| Atomic files | Win32 exclusive sibling temporary, destination DACL preservation, FlushFileBuffers, handle rename with POSIX replacement semantics |
| IPC | Overlapped message-mode local named pipes, owner/system ACL, remote clients rejected; authenticated peer PID, bounded queues, receiver-side DuplicateHandle and sender retention until ACK |
| Shared frames | Real HANDLE ownership, fixed-size file mappings, checked map bounds; Linux Resource remains its original Fd/memfd with original sealing and prefault behavior |
| Supervision | CreateProcessW, explicit inherited handle allowlist, suspended creation, kill-on-close Job Object, bounded shutdown |
| Render | Shared Vulkan shaders/compositor through native Vulkan 1.3; CPU fallback when unavailable; exact runtime device name/UUID selection |
| Screen | D3D11/DXGI Desktop Duplication; exact chosen SDR display, rotation handling, cursor composition including RDP; explicit consent; retries without display fallback; real cursor/fixture pixels verified |
| Window/game | Qt Windows Graphics Capture; exact HWND/process identity checked before matching a unique public Qt window title; duplicate titles refused, closed windows require reselection; actual pixels verified |
| Camera/card | Qt camera driver; exact symbolic-link identity, runtime format enumeration, driver-preferred Auto mode or strict supported explicit mode; stalled capture restarts its worker; Elgato 4K60 Pro MK.2 tested |
| Worker sources | Existing shared text/countdown, slideshow, media, playlist and WebEngine rendering; real frame/PCM transport; hidden lifecycle controls retained |
| Audio | WASAPI input/output loopback and monitoring; DirectShow card audio available even in RDP; exact hardware/name pairing, never microphone fallback; existing shared routing/mixer and supported DSP |
| Browser audio | Windows process-tree loopback (build 20348+), verified non-silent PCM; browser playback also uses the system output, so avoid monitoring it twice |
| Recording/output | Shared fragmented MP4/MKV recorder, RTMP, bounded replay; H.264 MFT hardware negotiation and software fallback, AAC, mixed stereo audio; Unicode exclusive files and forced-process recovery tested |
| UI services | Qt native file chooser; native CPU/memory/disk statistics plus runtime NVIDIA GPU/encoder/VRAM telemetry; native UTF-8/long-path application manifest |
| Effects/transitions | Native isolated VST2 DLL worker, RNNoise/SpeexDSP, shared fades/stingers, auxiliary VP8/VP9 WebM alpha decoder |
| Projectors | Renderer-owned Win32/Vulkan swapchains, fullscreen/windowed, resize, Escape, backpressure; visible GPU pixels tested |
| Remaining implementation | HDR desktop color handling and shared GPU capture/encoder surfaces; this machine targets 1080p60 |
| Integrations | Existing MCP bridge; shared OBS/native WebSocket request/auth/event/batch handlers over Qt JSON/MessagePack; per-user Windows Credential Manager stream keys |

All existing source kinds are offered on Windows; hardware sources require their installed
Windows driver. Device identities and user settings are retained across project save/reopen.
Unavailable codecs and hardware report their runtime errors. New Windows projects include
a Program AAC encode connected to their Recording output. Imported encodes must explicitly
select Media Foundation and supported settings. Audio inputs, mixer controls and monitoring
are active; a missing exact audio device produces an error rather than choosing a microphone.
An imported screen requires consent and an exact display choice; no automatic display fallback.
Applying Windows screen settings preserves the cursor choice and enables stopping
capture while hidden, as disclosed in the dialog. Loading a project preserves its original values.

Desktop capture uses CPU readback, not a GPU zero-copy pipeline. Software composition and
RGBA-to-NV12 conversion may miss deadlines at large canvas sizes; existing missed-frame counters
remain authoritative. The Elgato driver preferred 3840x2160 at 60 fps on this machine. The bounded
CPU conversion/transport path initially delivered roughly 18 fps, now roughly 33 fps after parallel conversion; this is
not full-rate 4K/60 support. Its event queue drops excess input before conversion instead of
starving transport and restarting. Choose a lower supported mode for higher throughput; GPU
conversion/transport remains follow-up work. No 4K/60 or gaming performance claim is made.

## Dependencies and reproducible build

Validated baseline on Windows 11 x64: CMake 4.4.4, Ninja 1.13.2, MSVC toolset 14.44.35207
(compiler 19.44.35230.0), Qt 6.8.3 `msvc2022_64`. Windows SDK supplies D3D11, DXGI and Media
Foundation. Qt requires Core, Gui, Network, Qml, Quick, QuickControls2, Widgets, Multimedia,
WebEngineQuick, WebEngineWidgets, WebSockets and WebEngine's Positioning dependency. Include Qt ImageFormats for WebP.
Qt 6.8 exposes Shapes through its QML plugin; its C++ QuickShapes target is private in this version.

`cmake/WindowsDependencies.cmake` downloads source-only archives, verified by SHA256:

| Dependency | Version | SHA256 |
| --- | --- | --- |
| jsoncpp | 1.9.6 | `f93b6dd7ce796b13d02c108bc9f79812245a82e577581c4c9aabe57075c90ea2` |
| tomlplusplus | 3.4.0 | `8517f65938a4faae9ccf8ebb36631a38c1cadfb5efa85d9a72e15b9e97d25155` |

No downloaded binaries are committed. Qt's Multimedia deployment may include Qt's own FFmpeg
backend; MunkiCast now also links its public libraries for the shared recorder and uses Media Foundation for H.264. Linux retains its existing FFmpeg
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

This creates `build/windows-x64/package` using windeployqt, with UI, renderer, source-worker and VST-worker executables,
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
| Root Windows CTest | 26/26 passed after SDR telemetry/recovery follow-up; includes native telemetry and worker restart checks |
| Real QML app / project save-reopen / renderer pixels | Passed headless integration |
| Native recorded output / decode / collision preservation | Passed H.264 and AAC, known-tone decode and real HDMI recording |
| Portable dependency staging | Passed windeployqt |
| Staged app with SDK removed from PATH | Passed native launch/save-reopen/render, worker pixels/audio, AAC encode/decode and actual Elgato recording; `packaged-sources-ui-check.log`, `packaged-sources-check.log`, `packaged-product-check.log`, `packaged-elgato-check.log` |
| Elgato video + HDMI audio | Passed simultaneous worker capture and real renderer/mixer/recording/decode |
| Native text/media/playlist/slideshow/browser | Passed real worker pixels; browser process audio passed |
| Desktop/window/game capture | Passed native known-fixture pixels with consent |
| Hotplug / HDR / rotation / driver matrix | Rotation implemented; physical rotated/HDR displays and driver matrix not qualified; HDR capture remains unavailable |
| Blackmagic hardware | Windows capture-driver path implemented; no Blackmagic device available to qualify |
| Source dialog selection/creation | All 15 source types passed real pointer clicks and settings opening in the delivered package; `delivered-source-check.log` |
| Settings first-frame refresh | Fixed the QML binding's missing initial generation dependency; generated slideshow regression passes without hardware |
| Elgato through actual UI | Passed `package-final/munkicast-ui.exe --check-native --check-capture-card`; exact card selection, Apply, reopen, live settings picture, detected mode; `delivered-source-dialog.png-capture.png` |
| Native Windows window/graphics screenshot | Passed packaged `--check-native`; `delivered-source-dialog.png` |
| 1080p60 live-output soak | Passed 120 seconds with active previews on Elgato/Quadro P1000: 7099 frames, 59.16 fps, 102 missed; full H.264/AAC decode; longer physical reconnect/hotplug/driver qualification remains open |
| Clean Windows machine / N edition Media Feature Pack / driver matrix | Outstanding |
| Installer, signing, redistribution review | Outstanding; no release performed |
| Linux runtime/sanitizers | No Linux runner/WSL available locally; original graph/presets retained, source review only |

Windows atomic rename requires Windows 10 1709+ and a supporting local filesystem; validated on
this machine's Windows 11 local volume. Power-loss transactions, alternate data streams and
network filesystems remain unqualified. Windows has no general unprivileged POSIX directory
fsync equivalent; native project directory flushing is explicitly best effort.

## Expanded parity acceptance

Native Vulkan composition on the Quadro P1000 matches shared CPU pixels within two channel
values for alpha/opacity fixtures. `MUNKICAST_RENDER_BACKEND=cpu` forces CPU; `gpu` requires
Vulkan rather than silently falling back; `MUNKICAST_RENDER_DEVICE` selects an exact name/UUID.
The optional system Vulkan loader is delayed, so a missing loader does not prevent CPU startup.
Capture still uploads CPU frames and recording still reads back; this is not zero-copy.

Additional checks:

```powershell
ctest --preset windows-x64 --output-on-failure -j 8
$env:MUNKICAST_RENDER_BACKEND='gpu'
./build/windows-x64/bin/test_windows_product.exe E:/Development/munkicast/build/windows-x64/bin/munkicast-render.exe --projector
./build/windows-x64/bin/test_windows_sources.exe --cursor-check
./build/windows-x64/bin/test_windows_sources.exe --camera-benchmark
./build/windows-x64/bin/test_windows_sources.exe --conversion-benchmark
```

`parity-ctest.log` records 25/25 passing tests. SDK-free-path portable acceptance passed UI
save/reopen/render/recording, all ten product cases, five filter cases and the visible projector:
`parity-portable-ui.log`, `parity-portable-product.log`, `parity-portable-filters.log`,
`parity-portable-projector.log`. All existing `package`, `package-final`, `package-sources`
folders were refreshed and executable hashes verified. `parity-delivered-native.log` records
the actual stable launch folder's native desktop/QML checks.

`parity-elgato-soak.log` records two minutes of live 4K input feeding the GPU compositor and a
640x360/30 H.264/AAC recording: 3601 encoded frames, 1272161280 decoded video bytes,
46039040 decoded float PCM bytes, audio peak 0.567145. This is a bounded local stability test;
this historical low-resolution run does not qualify 1080p60. The current soak explicitly requests
1920x1080 at 60 fps for both capture and output. Run it with:

```powershell
./build/windows-x64/bin/test_windows_product.exe E:/Development/munkicast/build/windows-x64/bin/munkicast-render.exe --capture-soak
```

The manual projector test reads actual red pixels from the desktop, resizes the native window
and closes it with Escape. The cursor check compares real desktop pixels with cursor off/on.
Camera-only arrival measured 57.9 fps; parallel 4K conversion averaged 10.5 ms versus 38.9 ms
initially. Historical end-to-end 4K capture measured about 33 fps despite negotiating 60 fps.
The operator's acceptance target on this machine is **1920x1080 at 60 fps**; 4K60 is outside scope. Native renderer tests exercise fades, preloaded transparent stingers,
RTMP H.264 packets, replay, and interrupted recordings. Native VST tests cover parameter
processing, state restore and deliberate worker crash. WebSocket tests cover authenticated
JSON/MessagePack requests, batching and malformed-envelope rejection, bound to loopback in tests.

Pinned source dependencies now also include FFmpeg n7.1 public headers, RNNoise v0.2 plus its
0b50c45 model archive, SpeexDSP 1.2.1 and msgpack-c 6.1.0. Their SHA256 values live in CMake;
only sources are fetched. Codec DLLs come from the installed Qt SDK. Portable staging includes
these DLLs, VST worker and added license notices. Redistribution review remains a release gate.

## Remaining port work (active)

- [x] Runtime hardware H.264 negotiation, shared native streaming/replay, Windows credential storage.
- [x] Recording recovery after forced renderer termination, with actual video decoding.
- [x] Vulkan compositor and native projectors with visible-pixel acceptance.
- [x] Native stingers/fades, OBS JSON/MessagePack, VST2, RNNoise/SpeexDSP, transparent WebM.
- [x] Desktop cursor including RDP; rotated SDR frame handling implemented.
- [x] Runtime NVIDIA GPU/encoder utilization and VRAM telemetry; generic native telemetry self-check.
- [ ] Shared GPU capture/encoder transport (optional optimization; 4K60 is outside this machine's target).
- [x] GPU conversion to host NV12 for matching SDR encoder sizes; smaller readback, no CPU color conversion.
- [ ] HDR with explicit color handling; deferred because this system has no HDR hardware. Physical rotated-display acceptance needs a suitable display setup.
- [x] Sustained 1920x1080/60 capture/recording: 120-second real HDMI acceptance, fully decoded video/audio.
- [x] Source-worker crash/restart and real Elgato reacquisition: three forced restarts at 1080p60.
- [ ] Longer reconnect and physical hotplug qualification.
- [ ] Clean Windows, additional hardware/driver qualification, Linux regressions/sanitizers.
- [ ] Installer, signing and dependency redistribution review.

External acceptance requires the relevant hardware, clean machine, Linux runner and signing certificate.
Implementation and local evidence are tracked separately from those release gates.

## 1080p60 target acceptance

This machine targets **1920x1080 at 60 fps**, including the Elgato capture request, canvas,
encoder and actual UI capture-card check. Capture-rate reporting starts at the first camera
frame, excluding device startup. The worker measured 59.848 fps with HDMI audio present.

The native output clock previously serialized Vulkan composition and Media Foundation encoding.
It now overlaps one owned frame's encode with the next composition, using two reusable readback
buffers. Recording controls join the pending task before changing outputs; pending errors remain
visible. FFmpeg 7.1 uses its initialized threaded frame scaler with borrowed source pixels.
Windows immutable mappings populate their pages on the receiving thread before publication.
Zero-time pipe polling now observes already-completed overlapped reads, keeping controls
responsive when output misses a deadline. A focused polling regression covers this case.

`1080p-recording.log` records 180 frames in three seconds with no missed frames, followed by
video/audio decoding. `1080p-soak.log` records 7169 frames over 120 seconds (59.74 fps), 32 missed
frames, 22463631360 decoded NV12 video bytes and 46088192 decoded float PCM bytes; audio peak
0.561016. This meets the explicit minimum of 59 encoded frames per second over the test; it is
not a zero-drop guarantee. These ignored build logs and generated recordings remain local.
The hardware test also verifies 1920x1080 decoded dimensions, every encoded frame and end of
stream. `MUNKICAST_RENDER_LOG` optionally redirects native worker diagnostics to a specified
file, useful when workers do not inherit a console.

Final follow-up validation: `1080p-ctest.log` records 25/25 passing tests. With PATH restricted
to Windows system directories, `1080p-portable-product.log` records all ten product cases passing;
`1080p-portable-source.log` records 180 real 1920x1080 capture frames, negotiated 60 fps,
received 59.960 fps and non-silent HDMI audio. `1080p-portable-capture.log` records 181 output
frames with zero misses, exact decoded dimensions/frame count and both streams reaching end
of stream. `1080p-portable-ui.log` records all 15 source dialog selections/creation/settings,
actual Elgato select/Apply/reopen/live picture at the requested mode, and workspace
save/reopen/render/AAC recording. `1080p-native-ui.png-capture.png` is the live settings evidence.
All existing launch folders are refreshed again for this follow-up; use
`build/windows-x64/package-final/munkicast-ui.exe`.

Removed the stale Windows MVP QML restrictions on streaming, replay, stinger setup/editing and
projector menus, plus the outdated window title. Native UI acceptance now opens/closes the real
stinger setup window, verifies configured streaming/replay buttons enable, and verifies projector
menu choices exist. Backend acceptance separately covers actual RTMP packets, replay files,
alpha stinger rendering and visible native projector pixels. This prevents a working backend
from remaining inaccessible through the delivered UI.

`1080p-delivered-controls.log` verifies these UI controls and live 1080p60 Elgato capture again
from the refreshed stable launch folder, with the SDK removed from PATH. Final Windows CTest
still passes 25/25 after the QML availability fixes.

## SDR follow-up: telemetry and recovery

HDR work is deferred on this system. The Windows telemetry placeholder is replaced by the
existing NVML implementation shared with Linux through Qt's runtime library loader. Windows
loads only the installed System32 driver DLL; no NVIDIA SDK, bundled driver or new dependency
is required. GPU and encoder availability reset on every sample, so a failed query cannot leave
stale success values visible. Missing/unsupported drivers report why statistics are unavailable.
Statistics describe the named first NVIDIA adapter; CUDA device selectors are not offered for
Media Foundation. AMD/Intel GPU statistics and per-renderer adapter selection remain future work.
Windows process CPU intervals now use the monotonic uptime clock.

```powershell
./build/windows-x64/bin/munkicast-ui.exe --check-telemetry
./build/windows-x64/bin/munkicast-ui.exe --check-gpu-telemetry
./build/windows-x64/bin/test_windows_sources.exe --capture-reconnect
```

The generic telemetry check validates CPU, memory, disk and GPU values/availability without
requiring NVIDIA hardware. It is registered in Windows CTest. The explicit GPU check requires
real GPU and encoder statistics. `sdr-loaded-telemetry.log` reported Quadro P1000 GPU load 29%,
encoder load 23%, VRAM 1148387328/4294967296 bytes while recording. An adjacent `nvidia-smi`
query reported 31% GPU and 22% encoder load; the queries sample different intervals.

`sdr-reconnect.log` records three test-owned worker terminations followed by automatic
recreation and reacquisition of real 1920x1080 video at a negotiated 60 fps. The normal source
suite exercises the same supervision with generated slideshow frames. These checks terminate
only an exact sibling worker whose parent is the test process. They do not claim physical HDMI
unplug/replug or PCI device hotplug acceptance. Malformed explicit resolution/frame-rate settings
now fail visibly instead of silently using Auto. Invalid converted frames report an error and do
not reset the valid-frame watchdog or inflate received FPS.

Hardware recording acceptance now keeps 960-pixel previews and recording-status traffic active
at approximately 30 previews/second, in addition to 1920x1080/60 encoded output. It distinguishes
asynchronous recording updates from the stop-control response. Mutable preview slots retain
their writable mappings between frames; immutable source frames release the writable view before
sealing. This avoids repeatedly faulting shared preview pages on the output clock.

`sdr-mapped-soak.log` records the strengthened 120-second live-preview test: 7099 encoded
frames (59.16 fps), 3551 preview updates, 102 missed output slots, 22244290560 decoded video
bytes and 46096384 decoded float PCM bytes; non-silent audio peak 0.021246. Every encoded
frame decoded at 1920x1080 and both streams reached end of stream. This meets the unchanged
59 fps minimum with active preview traffic, with no zero-drop guarantee. The earlier
`sdr-live-soak.log` failed that minimum before mutable preview mappings were retained.

`sdr-ctest.log` records 26/26 tests passing. Additional regressions cover mutable preview pixel
changes and resizing, malformed explicit capture settings, and three source-worker restarts.
Capture setup exceptions now survive as the actual device/mode error in CaptureState instead of
being lost when a worker exits. Source supervision still retries those failures automatically.

SDK-free PATH acceptance passed in the final portable stage: `sdr-portable-telemetry.log`,
`sdr-portable-product.log` (10 product cases), `sdr-portable-sources.log` (10 source cases),
`sdr-portable-reconnect.log` (three real Elgato worker restarts), `sdr-portable-projector.log`
(visible native GPU pixels/resize/Escape), and `sdr-portable-ui.log` (all 15 source types,
restored output/stinger/projector controls, live Elgato at 1080p60, save/reopen/AAC recording).
`sdr-native-ui.png` and its capture/source-dialog companion images remain local evidence.
The three existing launch folders were refreshed and all four product executable hashes checked.
This remains an unsigned portable stage; physical hotplug, other GPU vendors, clean machines,
Linux runtime/sanitizers and installer/signing/redistribution gates remain explicitly unqualified.

## GPU conversion and current-main review

Reviewed `origin/main` at `d7f8786`, including native NV12 capture, Metal conversion/scaling,
IOSurface sampling and VideoToolbox input. Those device APIs are macOS-specific. Windows now
uses the same principle through its existing Vulkan NV12 shader and Media Foundation encoder:
matching, even-sized SDR outputs convert on the GPU before host readback. A 1920x1080 frame
reads back 3,110,400 bytes instead of 8,294,400 (62.5% less), then enters the existing NV12 encode
API without CPU color conversion. Previews remain RGBA. Rescaled outputs, non-NV12 encoders
and CPU composition retain their existing conversion path. The two owned frame buffers and
asynchronous encoder task remain in use. This is still host transport, not shared GPU surfaces.
Main's document/schema/UI changes are now merged; synchronization evidence is recorded below.

Runtime negotiation on this run selected Intel Quick Sync H.264, exposing a delayed sequence
header problem also reproduced with the previously delivered renderer. Headers now travel with
the first encoded packet to the destination writer; MP4 delays its initialization metadata until
the first fragment, FLV emits its sequence tag, and replay copies current encoder parameters.
The recording, RTMP-header, replay and forced-termination checks pass with this encoder.

Capture-card audio now uses the actual DirectShow Null Renderer. The previous GUID named the
WaveOut playback renderer, which failed without playback hardware and could play captured audio
locally. Real HDMI audio capture/recording now works without a Windows playback endpoint.
Browser audio still needs an active playback endpoint for Chromium to produce sound; a missing
endpoint now reports an explicit source error while browser video continues. This session has
no active playback endpoints, so its source suite validates that error path. Non-silent browser
audio remains qualified by earlier runs, not requalified in this session.

`nv12-build.log` records the MSVC build; `nv12-ctest.log` records 26/26 passing tests. Added
checks cover BT.709 limited-range luma/chroma against CPU reference pixels, padded NV12 rows,
buffer reuse, odd-size RGBA fallback, invalid planes/strides and bypassed CPU conversion.
`nv12-soak.log` records the 120-second real Elgato 1080p60 run with active previews: 7,199
encoded frames (59.99 fps), 3,635 preview updates, two missed slots, 22,557,634,560 decoded video
bytes and 46,088,192 decoded float PCM bytes. Every frame decoded at 1920x1080, both streams
reached end of stream, and audio peak was 0.235205. `nv12-soak-render.log` confirms Quadro P1000
composition, Intel hardware encoding and GPU-converted NV12 input. This meets the unchanged
59 fps minimum; it is not a zero-drop guarantee. A 68.03-second steady-state renderer-only CPU
sample averaged 0.666 logical CPU cores (`nv12-soak-cpu.json`); it excludes the source worker
and UI, and is not a controlled CPU comparison with the previous build.

SDK-free PATH acceptance passed in a fresh portable stage: `nv12-portable-product.log`
(10 cases), `nv12-portable-gpu.log` (two pixel-reference cases), `nv12-portable-sources.log`
(10 cases, including the missing-playback error path), and `nv12-portable-ui.log` (all 15 source
types, actual Elgato select/apply/live picture, workspace save/reopen and AAC recording).
`nv12-native-ui.png` and its source/capture companion images are local evidence. The current
session exposes no attached desktop displays; screen-capture/projector hardware acceptance
was not repeated. The stable launch remains `build/windows-x64/package-final/munkicast-ui.exe`.

## Synchronization with main

Merged all 37 incoming main commits through `d7f8786`, preserving the native Windows build,
capture/audio backends, credential storage, GPU telemetry, projectors, source supervision and
GPU-to-NV12 encoder path. Main's macOS backend and presets remain platform-specific. Shared
changes include schema 7 and its forward migrations, fractional geometry, text sizing/anchors,
countdown fixes, scene clones, source tiles/stills and unsaved settings previews, Companion Clip,
and explicit preview pixel formats (protocol 14). All four applications must come from this
build because the preview protocol changed.

The integration retains reusable mapped previews and reallocates them when row stride changes,
including a synthetic RGBA8/RGBA16 format switch at the same dimensions. A native Windows child
process now exercises main's project-lock cleanup test without POSIX fork. Darwin's shared-memory
adapter preserves copied snapshots because that platform cannot seal writes. Cache replacement
files are retired only after the updated index is successfully written.

`main-sync-configure.log` and `main-sync-build.log` record configure and MSVC build results.
`main-sync-ctest.log` records 26/26 passing Windows tests, including old-project migrations,
golden serialization, anchor/handle agreement, scene-clone composition, mixed-format mappings,
and process-exit lock cleanup. `main-sync-native-ui.log` records the actual Windows UI checking
all 15 source types, Elgato selection/apply/live pixels, save/reopen and AAC recording.
`main-sync-native-ui.png` and its capture/source-dialog companion images remain local evidence.
Linux and macOS runtime/sanitizer acceptance still require their own runners; HDR acceptance
remains deferred on this machine.

`main-sync-soak.log` records the merged branch's 120-second live HDMI 1920x1080/60 run:
7,201 encoded frames, 3,636 preview updates and zero reported missed output slots. All video
frames decoded at the requested dimensions (22,563,901,440 bytes), audio decoded to end of
stream (46,088,192 float PCM bytes, peak 0.255455). `main-sync-soak-render.log` confirms Quadro
P1000 composition, runtime-selected NVIDIA H.264 MFT and GPU-converted NV12 input. Zero misses
describes this run; the qualification threshold remains at least 59 encoded fps.

Fresh portable-stage checks with SDK directories removed from PATH passed:
`main-sync-portable-product.log` (10 cases), `main-sync-portable-gpu.log` (two cases),
`main-sync-portable-sources.log` (10 cases, including non-silent browser audio and source-worker
restarts), `main-sync-portable-ui.log` (all source types, live Elgato and workspace recording),
and `main-sync-portable-projector.log` (native GPU pixels, resize and Escape). This session has
working desktop/playback endpoints, so those hardware paths were requalified here. The prior
missing-playback error path remains covered by the preceding run. Companion's Node checks were
not run locally because Node and its module dependencies are not installed.

## Windows GPU capture and encoding optimization

The Windows renderer now shares its Vulkan adapter with a D3D11 video device, selected by
adapter LUID and runtime external-memory/keyed-mutex capability checks. Windows Graphics Capture
supplies leased BGRA textures for screen, window and game sources, including cursor capture,
window identity checks and resize handling. Desktop Duplication and the Qt capture worker remain
fallbacks. Capture consent and SDR display checks still apply.

The compositor exports shared RGBA textures to D3D11's video processor, which converts them to
BT.709 limited-range NV12 for an asynchronous hardware H.264 MFT. Full-resolution encoder pixels
stay on the GPU. Compressed packets still use the shared FFmpeg muxers, AAC audio, independent
output writers and replay buffer. Tracked MF samples retain NV12 leases until the encoder releases
them; per-frame keyed mutexes protect capture, conversion and encoding. Surface pools and packet
queues are bounded. Unsupported codecs, options, adapters and devices retain the host input path.
Bicubic/Lanczos output resizing retains the existing CPU scaler; qualified bilinear resizing uses
the video processor.

Direct Vulkan writes to imported shared NV12 failed pixel checks on this NVIDIA driver, so that
path is not used. Shared RGBA plus the native video processor passed pixel and codec checks.
Periodic explicit keyframe requests enforce the configured interval because the driver accepted
GOP settings without reliably emitting periodic IDRs. This also preserves interrupted MP4 recovery
and replay start points. CBR and VBR use explicit native rate-control settings.

Camera workers retain mapped YUYV/I420/NV12 frames without CPU color conversion. Contiguous mapped
planes are leased directly through transport; padded planes are packed row by row. The existing
GPU YUV shader handles BT.601/709 and full/limited range. Unsupported layouts, rotation, mirroring
and transfer functions retain the CPU conversion path. Preview protocol **15** carries validated
YUV layout/range metadata on worker links; UI previews remain RGBA. All four applications must be
updated together. GPU failure recreates workers for RGBA before CPU composition.

One persistent COM-initialized encoder thread replaces per-frame `std::async` thread creation.
Frame deadlines use a reusable high-resolution waitable timer alongside overlapped pipe I/O,
with standard timer/timeout fallback. Quiet pipes no longer wake every 20 ms or spin through the
last fractional millisecond. Deadline tests also check that pending messages win over timeout.

On this machine (Quadro P1000, live Elgato 4K60 Pro MK.2 at 1920x1080/60), short instrumented runs
measured the following after discarding the first 30 Vulkan samples:

| Stage | Before median / p95 | After median / p95 |
| --- | --- | --- |
| Vulkan submission GPU time | 3.862 / 5.837 ms | 2.446 / 3.025 ms |
| CPU submission preparation | 1.111 / 1.365 ms | 0.803 / 1.275 ms |
| CPU fence wait | 3.990 / 5.946 ms | 2.641 / 3.379 ms |
| GPU upload | 0.694 / 0.763 ms | 0.553 / 0.717 ms |
| GPU output conversion/preview readback | 2.123 / 3.144 ms | 0.932 / 1.157 ms |

Camera CPU preparation fell from 2.283 ms/frame RGBA conversion to 0.013 ms/frame mapped YUV
preparation. Camera upload/transport shrank from 8.3 MB to 4.1 MB per frame (YUYV). The Vulkan
submission median improved 36.7%, p95 48.2%. These stage measurements exclude D3D11 video processing
and hardware encoding; they are not end-to-end latency measurements. Diagnostic camera loops poll
Qt events and sleep, so their roughly 54 fps is not the real renderer's output-rate qualification.
The three-second product run encoded 181 frames with zero reported misses and decoded video/audio.

Evidence under `build/windows-x64`: `opt-baseline-conversion.log`, `opt-baseline-render.log`,
`opt-final-packed.log`, `opt-final-short-product.log`, `opt-final-short-render.log`,
`opt-qualified-native-product.log`, `opt-qualified-native-render.log`, `opt-final-gpu.log`,
`opt-timer-test.log` and `opt-ctest.log`. The native encoder product checks cover host uploads,
CBR/VBR, periodic keyframes, local RTMP sequence headers, decoded red pixels, shared outputs,
AAC, replay and forced process termination. GPU checks include padded dimensions, all three
camera layouts/ranges/matrices, retained frame leases, native window pixels and resize.

HDR hardware acceptance remains deferred. Linux/macOS runtime and sanitizer checks require their
own runners. Performance numbers describe these workloads on this hardware, not every source,
driver, filter graph or encoder setting.

The 120-second live HDMI soak (`opt-final-soak.log`, `opt-final-soak-render.log`) encoded **7,201
frames**, delivered 3,636 preview updates and reported **zero missed output slots or encode lag**.
All video frames decoded at 1920x1080 (22,563,901,440 NV12 bytes); audio decoded to end of stream
(46,088,192 float PCM bytes, peak 0.238263). The render log confirms native NVIDIA D3D11 encoding.

Final MSVC build and 26/26 Windows CTest results are in `opt-delivery-build.log` and
`opt-final-ctest.log`. `opt-validation-gpu.log` records five GPU cases with Vulkan validation
explicitly enabled and no validation messages. SDK-free portable acceptance is recorded in
`opt-portable-native-product.log` (10 cases, requiring native GPU input),
`opt-portable-sources.log` (10 cases), `opt-portable-gpu.log` (five cases, including real native
window capture/resize), `opt-portable-projector.log` (GPU pixels, resize and Escape), and
`opt-portable-ui.log` (all 15 source types, actual Elgato select/apply/live pixels, save/reopen and
AAC recording). `opt-portable-ui.png` and its source/capture companion images remain local
visual evidence. Portable PATH contained only Windows system directories.

The unsigned portable stage is `build/windows-x64/package-optimized`; all four product executables
are refreshed together in `package`, `package-final` and `package-sources`, with SHA-256 verification.
The stable launch remains `build/windows-x64/package-final/munkicast-ui.exe`. Main remains included
through `d7f8786`, confirmed against a fresh fetch before delivery.

## Rendering and main-thread optimization

The follow-up rendering pass uses hardware sRGB sampling for owned RGBA8 inputs when mutable
UNORM/sRGB image views are supported. Filters keep their existing sampling/color behavior.
Opaque normal draws avoid destination reads; a guaranteed opaque first draw covering the canvas
also avoids the initial full-frame clear. Seven supported blend modes at full/half opacity,
alpha patterns and packed camera formats remain checked against CPU/reference pixels.

Native D3D11 output can submit without waiting for its fence on the render thread. Completion
is checked before command pools, descriptors, staging memory or input leases can be reused.
Capture leases remain retained until completion; encoder and projector surfaces still carry the
current frame. Preview uses the last completed readback with retained, reusable CPU storage,
avoiding another full preview-vector copy. UI receivers copy reusable transport mappings; source
workers retain their sealed immutable transport. Existing synchronous output remains the fallback.

Deferred previews add **one preview refresh of age** (about 33 ms with a 30 Hz preview).
Encoding/projector frames are not delayed by that preview history. Deferral currently requires a
single-canvas project; multiple canvases retain synchronous previews. Native projector creation,
resize and swapchain recreation can still stall during display changes. The combined recording /
projector check exercises pixels, resize and Escape, but does not claim zero misses during those
operations. HDR and other-platform runtime qualifications remain deferred as described above.

Back-to-back live Elgato 1920x1080/60 three-second runs compare the delivered `7a1a0ce` renderer
with this pass using the same test, source and 960-pixel preview requests:

| Measurement | Before | After |
| --- | --- | --- |
| Main-thread rendering wall time, average, timing trace off | 4.062 ms | 1.638 ms |
| Renderer kernel + user CPU time per encoded frame | 6.906 ms | 5.784 ms |
| Vulkan GPU submission, median / p95, timing trace on | 2.445 / 3.313 ms | 2.204 / 2.461 ms |
| Fence completion check/wait, median / p95 | 2.597 / 3.837 ms | 0.006 / 0.007 ms |

Main-thread render occupancy fell 59.7%; renderer process CPU time fell 16.2% in those short runs.
Process CPU time sums all renderer threads and is not wall latency. Vulkan timing excludes native
D3D11 processing and encoding. Scene planning measured 0.013 ms median / 0.019 ms p95, so no scene
cache was introduced. Both product runs encoded 181 frames with zero reported misses or encode
lag and decoded video/audio. These measurements describe this workload/hardware, not a general
latency guarantee.

Raw evidence is under `build/windows-x64`: `render-before-capture.log`,
`render-before-timing.log`, `render-final-capture.log`, `render-final-timing.log`,
`render-cpu-before.log`, `render-cpu-after.log`, `render-storage-gpu.log`,
`render-storage-pipeline.log`, `render-projector.log`, `render-projector-validation.log`,
`render-final-build-check.log` and `render-final-ctest.log`. Vulkan validation is clean for six GPU
cases, including deferred preview pixels, current encoder pixels, retained capture/preview
leases and a return to synchronous rendering. Transport checks cover reusable borrowed preview
storage alongside sealed worker frames. Windows CTest passed 26/26.

The follow-up 120-second live soak (`render-soak.log`, `render-soak-render.log`) encoded 7,201
frames, delivered 3,636 previews and reported zero missed output slots or encode lag. Main-thread
rendering averaged 1.611 ms during the soak. All video decoded at 1920x1080 (22,563,901,440 NV12
bytes); audio decoded to end of stream (46,088,192 float PCM bytes, peak 0.000055).

SDK-free acceptance for `package-render-optimized` passed: `render-portable-native.log` (10 native
encoder/product cases), `render-portable-sources.log` (10 source cases),
`render-portable-gpu.log` (six GPU cases), `render-portable-projector.log` (simultaneous recording,
GPU presentation, resize and Escape), and `render-portable-ui.log` (all 15 source types, actual
Elgato select/apply/live pixels and workspace recording). `render-portable-ui.png` and companion
screenshots remain local evidence. Stable launch folders `package`, `package-final` and
`package-sources` are refreshed with all four executables and verified by SHA-256 in
`render-package-hashes.log`. The launch path remains `build/windows-x64/package-final/munkicast-ui.exe`.
Main remains included through `d7f8786`, verified against a fresh fetch.

## Projector isolation from stream and recording

The earlier warning about projector creation/resize stalling the output thread is superseded by
this change. Window creation, Win32 message dispatch, swapchain allocation/recreation, acquisition,
presentation and display-device waits now run on one dedicated projector thread and its own
Vulkan logical device/queue, selected by the compositor GPU UUID. The output thread supplies
independent shared RGBA frame leases through a bounded latest-frame queue (four canvases), using
a nonblocking publish lock. A busy projector drops an update; it cannot hold the stream's or
recording's encoder surface. Surface allocation/import is warmed before output starts. Initial
GPU setup runs on the projector thread even before the first window is requested.

Projector controls report pending asynchronous work; the UI keeps polling until it completes.
Errors remain visible without stopping another output. Acquisition fences are completed before
reset/destruction during resize. Inactive projector threads wait for work instead of polling.
The additional device and shared surfaces consume GPU memory; display updates remain subject to
GPU/driver capacity. These changes isolate known display waits, not arbitrary hardware faults,
OS scheduling or overload.

`projector-isolation-product.log` exercises a 1920x1080/60 H.264/AAC RTMP stream and simultaneous
MP4 recording while creating a projector, resizing it twelve times and closing it with Escape.
The final run encoded **90 frames**, delivered **90 RTMP video packets** and retained **90 MP4
video packets**, with **zero missed output slots and zero encode lag**. Projector pixels and final
size are checked. `projector-isolation-validation.log` is clean with Vulkan validation enabled;
`projector-isolation-gpu.log` passes six GPU cases. Earlier development runs are retained locally
under `projector-thread-*`, `projector-warm-*`, `projector-stress*` and `projector-stream-*`;
the isolation files identify the final implementation. Build and full Windows validation are in
`projector-isolation-build.log` and `projector-isolation-ctest.log` (26/26 passed).

SDK-free portable projector stress (`projector-portable-stress.log`) repeated the concurrent
RTMP/MP4 test: 103 encoded frames, 103 RTMP video packets, 103 MP4 video packets, zero misses and
zero encode lag. `projector-portable-gpu.log`, `projector-portable-sources.log` and
`projector-portable-native.log` pass six, ten and ten cases respectively.
`projector-portable-ui-final.log` additionally exercises the actual UI's asynchronous projector
open/ready/close flow, all 15 source types, live Elgato pixels and workspace AAC recording.

During acceptance the card advertised 1080p59.94 rather than exact 60 Hz
(`projector-live-devices.log`). Hardware checks now choose the driver's detected rate at 1920x1080;
the output canvas stays exactly 1080p60. Production explicitly requested capture modes remain
strictly validated. The first portable UI run's unsupported exact-60 input failure is retained
as `projector-portable-ui.log`; the final run above passed with detected input timing.

A fresh hardware soak attempt (`projector-live-soak.log`) received live video but failed its
non-silent-audio gate before recording (`video=true audio=false`). It is not a successful new
soak and the audio assertion was not weakened. The earlier 120-second rendering soak remains
recorded above; the new concurrent RTMP/MP4/projector qualification uses deterministic scene
pixels and checks actual video packets in both destinations.

Final delivery validation is `projector-final-delivery-build.log` and `projector-final-ctest.log`
(26/26). The unsigned stage is `package-projector-isolated`; stable launch folders receive all
four executables together, verified in `projector-package-hashes.log`. Main remains included
through `d7f8786`, confirmed against a fresh fetch.

## Capture-card audio qualification diagnostics

`test_windows_sources --capture-audio` opens the card's paired DirectShow audio endpoint directly,
measures eight seconds of samples, and reports block count, sample count, nonzero samples, peak
and RMS. It fails for missing data or silence. The product capture/soak gate now checks the
actual source node's meter, and distinguishes missing audio buffers from available silent audio.
Neither non-silent-audio acceptance threshold was relaxed. The capture-card/reconnect diagnostics
use detected input timing; 1080p59.94 is accepted for a nominal 60 Hz capture test.

On the previously silent input, `audio-card-probe.log` records 800 blocks / 768,000 samples, every sample
zero (peak/RMS 0). `audio-with-live-video.log` confirms simultaneous 1920x1080 capture at 59.940
negotiated / 59.866 received fps and 344,640 audio samples with peak 0. The card endpoint is paired
by physical identity and opened without falling back to another input. Read-only driver probing
(`audio-driver-controls.log`) found no exposed DirectShow mute/mix control or crossbar selector.
A known 440 Hz Windows monitor/loopback signal passed (`audio-known-tone-loopback.log`): 44,092
samples, peak 0.02000.

`audio-qualification-soak.log` failed before recording with `video=true audio_buffers=true
audio_peak=0`; it was not a qualified 120-second audio soak. The operator subsequently supplied
an audio/video loop over HDMI; the successful qualification below supersedes that input-silence
limitation. No machine volume, input routing or external-source setting was changed by the agent.

Build and regression results are `audio-checks-build.log` and `audio-checks-ctest.log` (26/26).
These diagnostics distinguish input silence from capture/encoding failure; the prior simultaneous
RTMP/MP4 projector-stress qualification remains valid as recorded above.

## Live HDMI audio/video loop qualification

With the operator's audio/video loop playing, the paired capture-card audio probe passed:
`live-loop-audio-probe.log` records 800 blocks / 768,000 samples over eight seconds, 755,618
nonzero samples, peak 0.50247192 and RMS 0.10989385. The source node meter confirmed live audio
inside the renderer before recording (peak 0.151885).

The SDK-free stable launch then passed the full 120-second 1920x1080/60 recording soak:

- **7,201 encoded frames**, **zero missed output slots**, **zero encode lag**.
- 3,636 live preview updates; main-thread rendering averaged **1.866 ms**.
- Renderer kernel/user CPU time averaged 2.756 / 3.192 ms per encoded frame across all threads.
- Every video frame decoded at 1920x1080 to end of stream (22,563,901,440 NV12 bytes).
- Audio decoded to end of stream (46,088,192 float PCM bytes), peak **0.926535**.

Evidence: `live-loop-soak.log` and `live-loop-soak-render.log` under `build/windows-x64`.
Recording: `elgato-01M8ANT08RR2Y1B6CMW0B54CDX.mp4`. The render log confirms runtime-selected
NVIDIA D3D11 hardware encoding on the Quadro P1000. Input timing follows the detected card mode;
the canvas/output remains exactly 1080p60. All four stable launch executable SHA-256 hashes
match the build. No code or audio acceptance threshold changed for this successful run.
This qualifies the previously pending non-silent live-card soak; the concurrent RTMP/MP4 projector
stress results above cover projector creation, twelve resizes and close without missed frames.
These results describe the tested workloads and hardware, not a guarantee against future overload
or hardware/driver failure. HDR and other-platform runtime acceptance remain deferred.

## Windows CI and per-user installer

The GitLab `windows-x64` job targets the existing `windows` runner tag. It runs
`tools/ci-windows.ps1`: MSVC x64 configure/build with warnings as errors, the full Windows CTest
suite with a JUnit report, Inno Setup packaging, and an SDK-free portable workspace check.
Tests, logs and installer SHA-256 checksums are retained for 14 days. The job builds the installer; the server upload proxy rejects its 116 MB payload, so executable delivery uses the locally validated package.
Live capture, projector and long soak checks require an interactive hardware session and remain
explicit diagnostic modes rather than service-session CI requirements.

The runner requires Visual Studio 2022 C++ Build Tools/Windows SDK. CI uses `-Bootstrap` to
provision missing build dependencies: embedded Python 3.12.10, pip 25.1.1, CMake 3.31.6,
Ninja 1.11.1.4, aqtinstall 3.3.0, Qt 6.8.3 `msvc2022_64` (including Multimedia, WebEngine,
WebSockets and image-format plugins), Vulkan SDK 1.4.363.0 and Inno Setup 6.7.3. Downloaded
Python/pip/Vulkan/Inno installers or archives are SHA-256 checked. The ignored
`build/windows-x64/` incremental build/toolchain cache survives job cleanup; the Vulkan SDK installer requires an
account permitted to install SDKs. Existing SDKs can be selected with `QT_ROOT` and `VULKAN_SDK`.
Without `-Bootstrap`, preinstall CMake >=3.28, Ninja, those Qt/Vulkan SDKs and Inno Setup 6.
The script enters the x64 developer shell itself; hardware remains detected at runtime.

From an x64 VS developer shell:

```powershell
tools/package-windows.ps1 -QtDirectory E:/Development/Qt/6.8.3/msvc2022_64 `
  -Destination E:/Development/munkicast/build/windows-x64/package-release -Installer
```

The destination must be new. `-InstallerCompiler` can select `ISCC.exe` explicitly. The resulting
`build/windows-x64/installer/munkicast-0.0.1-windows-x64-setup.exe` installs under the current
user's LocalAppData Programs directory without elevation, creates a Start menu shortcut and
offers an optional desktop shortcut. The portable stage and installer include the app-local
MSVC runtime DLLs rather than requiring an administrator to install the runtime. Uninstall
removes installed application files; projects and preferences remain outside the installation.
Packages are unsigned local acceptance artifacts. Signing, clean-machine qualification and
redistribution/license-notice review remain release gates.

## Combined output and capture-recovery acceptance

`test_windows_product <renderer.exe> --combined-short` runs a 45-second live HDMI pilot;
`--combined-soak` runs the same workload for 1,800 seconds. Both share one H.264/AAC encode
between local RTMP and MP4, retain live preview traffic and an independently presented projector,
fade between two live scenes and resize the projector repeatedly. The harness forcibly terminates
only its own renderer's verified source-worker child, then requires a missing-picture interval
followed by recovered live frames within 15 seconds. Output must continue throughout recovery.
The long mode repeats this at five-minute intervals. Neither capture's detected input timing nor
the 1920x1080/60 output target is changed.

Acceptance requires zero missed output slots/encode lag, all encoded RTMP video packets and the
recorded video packets, monotonic A/V packet timestamps with bounded gaps, and less than 100 ms
A/V timestamp-span difference. It then decodes the entire MP4 video and audio to end of stream,
verifies frame count/resolution and requires non-silent audio. Packet-clock continuity does not
establish physical lip sync without an input timing reference.

The initial pilot (`combined-pilot.log`, `combined-pilot-render.log`) passed with **2,702 frames**
in both outputs, **zero missed slots/encode lag**, eight scene changes/projector resizes and one
successful capture recovery. Main-thread rendering averaged **1.939 ms**. Timestamp-span
difference was -20.000 ms (RTMP), -19.979 ms (MP4); independent packet inspection
(`pilot-clock-continuity.log`) found maximum video/audio steps of 16.69 / 21.33 ms. Full decode
retained every video frame and non-silent audio. Local installer acceptance
(`installer-acceptance.log`, `installer-installed-ui.log`, `installer-install.log`,
`installer-upgrade.log`, `installer-uninstall.log`) passed initial install, SDK-free workspace,
same-version reinstall and uninstall; a user-created file survived reinstall and uninstall.

The full 1,800-second run (`combined-soak.log`, `combined-soak-render.log`) passed:

- **108,001 encoded frames**, all **108,001 RTMP** and **108,001 MP4** video packets retained.
- **Zero missed output slots**, **zero encode lag**; 54,542 live preview updates.
- **59 scene changes/projector resizes**; **five forced capture-worker crashes/recoveries**.
- Main-thread rendering averaged **1.706 ms**; renderer kernel/user CPU time across all threads
  averaged 5.985 / 3.126 ms per encoded frame.
- All 108,001 video frames decoded to end of stream: **338,414,653,440 NV12 bytes**.
  Audio decoded to end of stream: **691,200,000 float PCM bytes**, peak 1.336019.
- A/V timestamp-span difference: **-16.000 ms RTMP**, **-16.625 ms MP4**.

Recording: `elgato-01M8ATRPMEA2MSQS3RBN42JBZ7.mp4`. Independent complete-file inspection
(`combined-soak-clock-continuity.log`) confirmed monotonic timestamps, maximum video/audio
steps of 16.69 / 21.33 ms, zero initial packet offset and a 16.69 ms final packet-span difference.
These are output clock measurements; physical input lip sync still needs known flash/beep markers.
Observed renderer working set stayed around 424–428 MB in the sampled latter portion of the
run (`combined-soak-process.csv`). A separate direct-card diagnostic then passed three additional
capture-worker restart cycles at detected 59.940 Hz (`combined-final-reconnect.log`).

The software-only CI worker exposed a separate FFmpeg 7.1 failure path: opening its hardware MF
encoder with no registered hardware MFT shut Media Foundation down twice, breaking subsequent
recording/reader calls with `MF_E_SHUTDOWN`. Windows now enumerates H.264 hardware MFTs before
that open attempt, balancing its own COM/MF references and falling back before entering the
broken dependency path. The regression check requires MF file creation to remain usable after
encoder cleanup. The shared native GPU encode path used by the long soak is unchanged.
`mf-fallback-build.log` and `mf-fallback-ctest.log` validate the fix locally (26/26 passed).

The final post-fix 45-second GPU pilot (`combined-after-fallback.log`) passed all packet/gap
checks with 2,701 frames in each destination, zero misses/encode lag, eight scene changes/resizes
and one recovery; both streams decoded completely. Final native SDK-free UI acceptance is
`combined-package-ui.log`: all 15 source creation/settings flows, actual Elgato selection/live
pixels, asynchronous projector controls, save/reopen and AAC recording passed from
`package-combined-qualified`. The final local Windows suite passed 26/26 after the fallback fix.

Final installer compilation and install/uninstall acceptance are recorded in
`combined-installer-build.log`, `combined-installer-acceptance.log`,
`combined-installer-install.log` and `combined-installer-uninstall.log`. All four installed
executable SHA-256 hashes matched the tested build, app-local runtime DLLs were present,
uninstall removed the application/registration and preserved a user-created file.
`combined-package-hashes.csv` confirms all four product executables match in each stable launch
folder (`package`, `package-final`, `package-sources`). The deliverable remains unsigned:
`build/windows-x64/installer/munkicast-0.0.1-windows-x64-setup.exe`.

Final GitLab acceptance succeeded on commit `8e11c90`:
[Windows job 473](https://continuum.hosaka-corp.com/munkidev/munkicast/-/jobs/473).
MSVC warnings-as-errors build passed; CTest reported zero failures (25 passed, the GPU test
skipped because that service worker has no Vulkan device), Inno Setup compiled the installer,
the SDK-free portable UI passed and logs/checksums/JUnit uploaded successfully. Local hardware
acceptance above additionally ran the GPU test and live capture/projector workload. Evidence:
`windows-ci-473.log`, `windows-ci-473-portable-ui.log`. The local deliverable's SHA-256 is
`2bef9317fc70352728a7dfd62e9d33a31feaa5d6a719b9dee4ed03314f769290`
(116,391,943 bytes), recorded in `combined-installer-artifact.json`.

Deferred acceptance: HDR requires hardware; physical lip-sync calibration requires an input
with known audiovisual timing markers; signing/redistribution review and an independent clean
Windows machine remain public-release gates. This machine's SDR 1080p60 workload and automated
Windows CI are qualified as recorded above.
