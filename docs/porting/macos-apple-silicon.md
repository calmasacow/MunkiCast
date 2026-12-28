<!--
SPDX-FileCopyrightText: MunkiCast contributors
SPDX-License-Identifier: GPL-3.0-or-later
-->
# macOS Apple Silicon port

## Current implementation

The `macos` preset builds the Qt studio, renderer and source worker as separate native arm64
processes. The UI uses Cocoa windows and a Metal Qt scene graph; scene composition has its own
native Metal executor with CPU fallback. Projects use the same transactional storage format on APFS. Linux builds
retain their Wayland, Vulkan and device implementations.

Implemented paths:

- Portable document, layout, session and theme libraries, including migrations, recovery and
  exclusive project locking.
- Nonblocking Unix stream IPC with bounded message framing, descriptor passing and peer death
  detection. Darwin POSIX shared memory is unlinked immediately; its size can only be set once.
  Worker frames are copied on receipt because Darwin cannot seal their contents against writes.
- Native open/save/folder dialogs and CoreGraphics display enumeration.
- ScreenCaptureKit display capture with a visible permission error in Broadcast Stats.
- Window and Game Capture through ScreenCaptureKit, one window at a time, including while it is
  covered, minimised or on another Space. Windows are listed with their title and application;
  the stream runs at up to 120 fps at the window's backing resolution. A resized window reopens
  at its new size within about a second, and a closed window is reported instead of freezing.
  Window Capture covers games, so Game Capture is not offered on macOS; projects that already
  have one keep it working through the same path.
- AVFoundation camera/UVC capture, including Elgato HDMI capture cards, and stereo float audio
  input at 48 kHz. Stable device IDs persist in projects; automatic capture-card audio matching
  uses linked devices or an unambiguous identical device name, never the system microphone.
  Capture runs on serial queues with bounded frame leases and the existing audio/video buffer.
- Colours, images, text, browser pictures and FFmpeg file/playlist video and audio. Qt's macOS
  media backend lacks audio buffer output; native media uses FFmpeg and a shared playback clock.
- Software H.264 and Apple VideoToolbox hardware H.264/HEVC recording, replay and existing
  network controls. Encoders remain probed at runtime; a missing implementation is an error.
- A relocatable app/DMG packaging target that includes the workers, Qt, media dependencies,
  FFmpeg and FFprobe. Signing is local ad hoc signing, not Developer ID/notarization.

Blackmagic SDK capture remains unavailable in this macOS build; existing projects retain those
sources and report the unsupported path. Broader hardware media acceptance and
release signing remain later gates.

## Metal scene composition

Normal runs try a native Metal compute executor on an available unified-memory GPU. It consumes
the same resolved scene plan as CPU/Vulkan, preserving placement rules and gap reporting.
Packed RGBA/BGRA sources, scaling, cropping, quarter-turns, flips, opacity, supported blend modes,
groups and precomps compose in premultiplied scene-linear RGBA16F. A GPU pass produces sRGB
preview and recording pixels. Runtime shaders are compiled by the system Metal compiler.

Every stock video filter runs on Metal: colour correction, crop, scale (all five sampling
modes), colour/chroma/luma key, sharpen, mask, LUT, scroll, HDR/SDR tone mapping and render/video
delay, whether owned by a source, node or scene. The kernel is a port of the Vulkan filter shader
and matches the CPU executor. With Metal active, AVFoundation capture delivers the device's
native NV12 and the renderer keeps the capture IOSurface itself: Metal maps its two planes
through the CoreVideo texture cache and converts them to RGB in place, matching swscale, with
no host copy. The six-slot capture pool bounds how many surfaces are held. The CPU path still
receives BGRA. Device images Metal cannot import are reported as an error.
Unsupported devices or Metal failures fall back to CPU and reopen capture as BGRA.
`MUNKICAST_RENDER_BACKEND=cpu` forces CPU; `gpu` requires a working GPU rather than falling back
after a device/command failure. Offscreen checks default to CPU unless GPU is explicitly required.
Working textures are reused per canvas and bounded to 512 MiB per frame.

Host sources are copied into linear buffer-backed textures (a memcpy, not a detiling
`replaceRegion`). Immutable stills, worker frames and held capture frames stay uploaded while
plans still name them, at most 16 sources and 256 MiB. Preview and full outputs are written to
linear textures and read back with a memcpy. One command buffer carries the whole frame in a
single serial compute encoder. For even-size hardware outputs,
Metal converts its linear canvas directly into limited-range Rec.709 NV12 planes in
an IOSurface-backed CoreVideo pixel buffer. VideoToolbox encodes that same buffer without a
full-size host readback or CPU RGB conversion. Buffer leases survive asynchronous encoding;
the CoreVideo pool has an eight-surface allocation limit. Bilinear output resizing also runs
on Metal, filtering in encoded RGB and widening the triangle kernel on downscales to suppress
aliasing. Bicubic and Lanczos output resizing retain their existing CPU filters. If the pool
is busy, an allocation fails, or the scene needs the CPU executor, recording uses host frames with
the same hardware encoder. Native capture-texture import remains future work.

```sh
MUNKICAST_TEST_METAL=1 MUNKICAST_TEST_VIDEOTOOLBOX=1 \
  ctest --preset macos -R '^test_metal$' --output-on-failure
MUNKICAST_TEST_VIDEOTOOLBOX=1 MUNKICAST_RENDER_BACKEND=gpu QT_QPA_PLATFORM=offscreen \
  build/macos/tests/unit/test_macos_media
```

Validated on Apple M2 Max: CPU/Metal comparisons cover all seven supported blend modes,
quarter-turns, flips, BGRA input, crop, transparent precomps and preview scaling. Metal API
validation reports no errors. A three-layer 1080p test with a full-size source upload and
preview/full output readback measured 1.02 ms median (previously 4.4 ms); with 720p native NV12
output instead, 0.82 ms median (previously 3.2 ms). Apple GPUs emulate 64-bit integer division, and
compiling it into a kernel slows the whole kernel about 14x, so composite source mapping uses a
32-bit specialisation, exact whenever rect extent times source extent fits in 32 bits, and a 64-bit
specialisation for larger zooms. This is a compositor check,
not a whole-show performance guarantee. Every stock filter matches the CPU at source, node and
scene ownership, along with all sampling modes, key adjustments, delay history and scroll.

A 10-minute Elgato 4K X soak (1080p60 capture, colour correction, letterbox, HEVC VideoToolbox
recording) delivered 35,997 frames at 59.99 fps with 4 late frames. Average render was 4.04 ms
and renderer CPU about 21% of one core, against 5.72 ms and 35% with BGRA capture. With the
32-bit composite mapping, average render fell to 2.14 ms over 34,560 frames. Importing the capture
IOSurface instead of copying it measured 2.04 ms average render and 22.1% renderer CPU, against
2.39 ms and 23.4% for the copy, over 120 s each. A bare AVFoundation 1080p60 NV12 capture of the
same card, with no MunkiCast code, already costs 10.7% of a core (14.9% for BGRA), so most of
the renderer's remaining CPU is the capture stack itself. macOS also runs system video-effect
analysis (Vision, hand-gesture Reactions) on every frame of a camera stream in the renderer
process; `NSCameraReactionEffectGesturesEnabledDefault` did not remove that work on this host. Run it with:

```sh
MUNKICAST_TEST_VIDEO_DEVICE='Elgato 4K X' MUNKICAST_TEST_CAPTURE_SOAK=600 \
  QT_QPA_PLATFORM=offscreen MUNKICAST_RENDER_BACKEND=gpu build/macos/tests/unit/test_macos_media
``` The renderer also records
decodable 1080p59.94 H.264/HEVC with native Metal-to-VideoToolbox surfaces in both bitrate
modes, including bilinear 1080p-to-720p output resizing. Native-surface checks decode all 64
changing frames per codec at native, half and double resolution, verify NV12 colour and chroma
averaging, check resizing at colour edges and high-frequency checkerboards, exhaust and recover
the eight-surface pool, retain frames beyond compositor destruction, and exercise odd-size and
bicubic-output host fallbacks. The full native suite passes 26/26 checks with both hardware
acceptance flags enabled.

## CoreMediaIO capture

Video Capture sources on capture cards and other external devices read the device stream
directly through CoreMediaIO by default. AVCaptureSession runs a system graph inside our process
that applies video effects (Vision face/hand detection, Reactions) to every frame, and no
Info.plist key turns that off: `NSCameraReactionEffectsEnabled`,
`NSCameraReactionEffectGesturesEnabledDefault`, `NSCameraPortraitEffectEnabled` and
`NSCameraStudioLightEnabled` were all measured with no effect. CoreMediaIO delivers the same
IOSurface-backed NV12 frames without that graph, so frames still reach Metal without a copy.

Apple's built-in cameras and Continuity Camera (an iPhone, which reports itself as an external
device) keep AVFoundation, because Center Stage, Desk View and Portrait need its graph.
**Capture with CoreMediaIO** in the source's settings overrides the default per source; picking
another device in the dialog resets it to that device's default. If CoreMediaIO cannot open a
device on the default setting, capture uses AVFoundation and logs it. An explicit CoreMediaIO
choice that cannot be honoured, such as on the CPU compositor or a non-NV12 mode, is an error.
`kCMIOHardwarePropertyAllowScreenCaptureDevices` is deliberately left unset: it loads the iOS
screen-capture plug-in, which blocked the renderer indefinitely on this host.

Renderer CPU on the Elgato 4K X, same build, backend forced, 120 s soaks:

| Signal | CoreMediaIO | AVFoundation |
|---|---|---|
| 1080p60 | 11.8% of a core | 19.0% |
| 1440p120 | 20.1–22.0% | 29.5–30.0% |

Both delivered every mode at full rate with zero-copy frames. The card tags 1440p120 frames as
BT.601 and 1080p60 as BT.709; conversion follows the tag and defaults to BT.709 for untagged HD.

```sh
MUNKICAST_TEST_VIDEO_DEVICE='Elgato 4K X' MUNKICAST_TEST_CAPTURE_MODE=2560x1440@120 \
  MUNKICAST_TEST_CAPTURE_BACKEND=cmio MUNKICAST_TEST_CAPTURE_SOAK=120 \
  QT_QPA_PLATFORM=offscreen MUNKICAST_RENDER_BACKEND=gpu build/macos/tests/unit/test_macos_media
```

## Audio monitoring, system audio, VST and projectors

- **Monitoring** plays through an AudioQueue at 48 kHz stereo, three 10 ms buffers, to the
  system default or a chosen output (listed by Core Audio device UID).
- **Audio Output** sources and **browser audio** use Core Audio process taps (macOS 14.2+),
  read through a private aggregate device pinned to 48 kHz. The default tap captures every
  process except the renderer, so monitoring never feeds back; a chosen output taps that device
  only. A browser source taps its own worker process, silenced locally. Chromium's audio service
  is kept in-process (`--disable-features=AudioServiceOutOfProcess`) so that tap sees it. Taps
  need **Screen & System Audio Recording** permission (`NSAudioCaptureUsageDescription`).
- **VST2** loads `.vst` bundles (the worker resolves `Contents/MacOS/<binary>`). The plug-in
  must contain an arm64 slice; Intel-only plug-ins report "incompatible". The test fixture is
  built as a real `.vst` bundle.
- **Projectors** are UI windows drawing the preview stream at the projector's pixel size, not
  renderer-owned GPU windows as on Linux. They survive a renderer restart but not a UI crash.

## Apple hardware encoding

In **Encoder Flow**, select the video encoder, then choose **H.264 (Apple Hardware)** or
**HEVC (Apple Hardware)**. Both support constant or variable bitrate and a keyframe interval.
H.264 supports the existing RTMP path; HEVC is available for recording. Existing projects keep
their selected encoder; software H.264 remains available.

FFmpeg's VideoToolbox backend uses Apple's media hardware. Opening a hardware selection
requires a working hardware encoder at runtime, with software fallback explicitly disabled.
The automatic encoder ladder tries VideoToolbox before x264 on macOS. Metal handles supported
scene composition, bilinear output resizing and native NV12 conversion. CPU conversion remains
the fallback for filtered scenes, bicubic/Lanczos output resizing and unavailable native surfaces.

Hardware acceptance records and decodes H.264 and HEVC through the renderer at 1920x1080,
60000/1001 fps, in both bitrate modes. It checks codec, frame size, frame-rate metadata and
Rec.709 colour. Enable it explicitly on a machine with hardware encoding:

```sh
MUNKICAST_TEST_VIDEOTOOLBOX=1 ctest --preset macos -R test_macos_media --output-on-failure
```

Validated on this Apple Silicon host: all four hardware recording combinations decode
correctly, and the full native suite passes 26/26 checks with hardware acceptance enabled.
The updated app passes 243 Mach-O dependency checks, strict signature verification and DMG
checksum verification.

## Build dependencies

Validated dependencies on this host: Apple Clang 21, macOS SDK 27.2, CMake 4.4.3, Ninja 1.13.2,
Qt 6.12 (WebEngine 6.11.2), FFmpeg 9.0.2, jsoncpp 1.9.8 and tomlplusplus 3.4.0. The native preset
uses the standard Apple Silicon Homebrew prefix. No Docker daemon is needed.

```sh
brew install cmake ninja pkgconf jsoncpp tomlplusplus qt ffmpeg libpng jpeg-turbo webp \
  speexdsp libsoup msgpack-c autoconf automake libtool
```

Homebrew's RNNoise cask was disabled on this host. Build upstream RNNoise v0.2 instead, one commit
past the tag: the tag itself (`904a876dce1f9ab8860c0a5000ed151f9f6eef58`) does not compile on arm64,
and `372f7b4b76cde4ca1ec4605353dd17898a99de38` is upstream's fix for that. The model is the one the
tag names, fetched with curl because `autogen.sh` would otherwise need wget. Build output stays
untracked:

```sh
git clone https://github.com/xiph/rnnoise.git build/deps/rnnoise
cd build/deps/rnnoise
git checkout 372f7b4b76cde4ca1ec4605353dd17898a99de38
curl -fO https://media.xiph.org/rnnoise/models/rnnoise_data-0b50c45.tar.gz
echo "4ac81c5c0884ec4bd5907026aaae16209b7b76cd9d7f71af582094a2f98f4b43  rnnoise_data-0b50c45.tar.gz" |
  shasum -a 256 -c - && ./autogen.sh
./configure --prefix="$(cd ../.. && pwd)/deps/prefix" --disable-examples --disable-doc
make -j6
make install
cd ../../..
```

The `macos` preset includes `build/deps/prefix/lib/pkgconfig`. An existing RNNoise installation
can supply its own pkg-config path instead. The portable `macos-core` preset only needs jsoncpp,
tomlplusplus and the build tools.

```sh
cmake --preset macos
cmake --build --preset macos --parallel 6
ctest --preset macos
cmake --build --preset macos --target package-macos
```

The build-tree app is `build/macos/apps/munkicast-ui/munkicast-ui.app`. Packaging produces
`build/macos/package/MunkiCast.app` and `build/macos/MunkiCast-arm64.dmg`. Workers locate each
other beside the running executable when bundled, then fall back to their build-tree paths.
FFmpeg/FFprobe in the app take precedence over the shell's PATH. Generated files are untracked.
This host-built package requires macOS 27: the installed FFmpeg binaries have a 27.0 deployment
target. Supporting earlier macOS releases requires rebuilding dependencies with that target.

After moving the repository from another volume, reconfigure the copied cache with
`cmake --fresh --preset macos` (or `macos-core`) before building.

## Native validation and current intervention

The portable suite passes all 17 executables on the internal APFS volume. The full native
`ctest --preset macos` run passes all 25 configured tests, including the shell, Studio, replay,
compositor, filter/VST-fixture, renderer preview, H.264 decode, text-worker IPC and file-media
video/audio checks. The native Cocoa/Metal workspace and source picker were inspected visually.
The `test_macos_media` recording check creates and reopens a real APFS project,
records through the separate renderer, then decodes the H.264 output with FFmpeg.
The packaged shell self-check also passes with a minimal system PATH. Its dynamic-loader log
contains no Homebrew libraries. All 243 bundled Mach-O files pass the dependency check, the
ad hoc signatures verify, and the 211 MB DMG passes `hdiutil verify`. The packaged native
workspace was also launched and inspected; screenshots and check logs remain in `build/macos/`.

Real screen acceptance is opt-in because it needs OS permission and a connected display:

```sh
MUNKICAST_TEST_SCREEN_CAPTURE=1 QT_QPA_PLATFORM=offscreen \
  MUNKICAST_RENDER_BACKEND=cpu build/macos/tests/unit/test_macos_media
```

The real capture attempt was denied by macOS. Enable screen recording for the app/responsible
host under **System Settings > Privacy & Security > Screen & System Audio Recording**, restart
it, then repeat acceptance. The error names that action instead of claiming a working capture.
Permission changes require the user; the agent did not alter OS privacy settings.

## HDMI capture cards and cameras

Add **Video Capture**, select **Elgato 4K X**, then select a mode supported by the device, such as
1920x1080 at 60 fps. New macOS sources keep the current device mode. AVFoundation does not
expose HDMI input timing, so automatic signal matching is unavailable; unsupported explicit
modes fail rather than silently selecting another. Colour conversion uses device metadata.
**Default (matching capture device)** captures the card's audio. **None** disables it; Audio
Input can also select a device explicitly.

Camera and Microphone permission descriptions are included in the app and capture executable.
Allow both under **System Settings > Privacy & Security**, then restart MunkiCast if its initial
capture attempt was denied. Disconnection, startup and capture errors appear in Broadcast Stats.
Ad hoc signed development builds can require fresh privacy approval after rebuilding; macOS
checks the app's code signature against the one approved earlier.

Hardware acceptance is opt-in:

```sh
MUNKICAST_TEST_VIDEO_DEVICE='Elgato 4K X' QT_QPA_PLATFORM=offscreen \
  MUNKICAST_RENDER_BACKEND=cpu build/macos/tests/unit/test_macos_media
```

This checks 1080p60 video, retained-frame integrity, stereo audio samples and renderer preview.
The attached 4K X delivers a visible, changing picture and active audio meters in the packaged
app after privacy approval and restart. The user confirmed the picture fills its bounds with
resolution and frame rate set to **Leave unchanged**. Explicit-mode startup exposed the card's
exact nominal rate (120.00048 fps), plus AVFoundation resetting the mode during startup. The
backend uses the advertised frame-duration rational and keeps configuration locked until the
session starts. The configuration-lock fix builds, passes media checks and is packaged
separately in `build/macos/package-next/MunkiCast.app` and `build/macos/MunkiCast-arm64-next.dmg`;
explicit-mode hardware acceptance remains pending. The working Auto session was left running
while recording. The standalone acceptance executable also needs its own privacy approval.
A silent audio input is valid; the check reports its peak level.

Linux tests require a Linux host or a working daemon and remain unrun here. Hardware power-loss
storage durability, native device paths and Developer ID/notarization remain unvalidated.

## Phase 1 validation record

Validated on DeltaFlyer-M2, arm64, macOS 27.0.1, Apple Clang 21.0.0.21000401, macOS SDK 27.2,
CMake 4.4.4, Ninja 1.13.2, pkgconf 3.0.10 and jsoncpp 1.9.8. Dependency installation was approved
and completed with:

```sh
brew install pkgconf jsoncpp
```

The CMake 4.4.4 DMG matches Kitware's published SHA-256
`404efc0aafa628f610c9ef681c603301bfcf211d314730aec963393012968c00`; its app signature verifies
with a stapled notarization ticket. Ninja 1.13.2's extracted executable matches the local release
archive, whose SHA-256 matches GitHub release metadata:
`c99048673aa765960a99cf10c6ddb9f1fad506099ff0a0e137ad8960a88f321b`.

The preset selects arm64 and the current macOS SDK by name; no custom toolchain is required.
It builds no FFmpeg, Linux capture, Qt or GPU targets. Run:

```sh
cmake --preset macos-core
cmake --build --preset macos-core
ctest --preset macos-core
```

The configure, build and verbose CTest commands passed. The build produced native arm64 code;
CTest ran one executable containing 14 cases, all passing. Raw output is retained locally under
`build/macos-core/validation/{configure,build,ctest}.txt`.

An additional clean-directory build uses the same preset with an explicit output directory:

```sh
cmake --preset macos-core -B build/macos-core-clean
cmake --build build/macos-core-clean --parallel 4
ctest --test-dir build/macos-core-clean --verbose --no-tests=error
```

All three clean-directory commands returned exit code 0. This also verifies that the default
`MUNKICAST_USE_SYSTEM_FFMPEG=OFF` does not introduce a media dependency into the core slice.
Raw results are in `build/macos-core-clean/validation/{configure,build,ctest}.txt`.

Initial failures resolved during phase 1:

- Configure: `Could NOT find PkgConfig (missing: PKG_CONFIG_EXECUTABLE)`; resolved by installing
  pkgconf and jsoncpp. Before that resolution Ninja reported missing `build.ninja` and CTest
  reported no tests.
- Compile: libc++ instantiated `std::apply` from unqualified undo/redo calls in
  `libs/ldoc/src/history.cpp`; qualifying those calls as `ldoc::apply` resolves the collision.

The existing tests cover project round-trips, interrupted saves, scene quarantine, read-only
schema handling and same-process lock exclusion. The added test verifies that process exit
without C++ cleanup releases the kernel-held lock.

These are logical interruption/recovery tests, not hardware power-loss tests. macOS full-flush
durability remains to be audited before claiming production project-storage support.

Linux tests were not run: this host is macOS and its installed Docker CLI cannot connect to a
daemon. The Linux target list, presets and OFD-lock path are retained. At the end of phase 1, UI/app smoke, native capture permissions, hardware capture, packaging and
notarization were unvalidated. The current implementation and validation are recorded above.
