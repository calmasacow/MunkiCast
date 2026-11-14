<!--
SPDX-FileCopyrightText: MunkiCast contributors
SPDX-License-Identifier: GPL-3.0-or-later
-->
# macOS Apple Silicon port

## Current implementation

The `macos` preset builds the Qt studio, renderer and source worker as separate native arm64
processes. The UI uses Cocoa windows and a Metal Qt scene graph; composition uses the existing
CPU implementation. Projects use the same transactional storage format on APFS. Linux builds
retain their Wayland, Vulkan and device implementations.

Implemented paths:

- Portable document, layout, session and theme libraries, including migrations, recovery and
  exclusive project locking.
- Nonblocking Unix stream IPC with bounded message framing, descriptor passing and peer death
  detection. Darwin POSIX shared memory is unlinked immediately; its size can only be set once.
  Worker frames are copied on receipt because Darwin cannot seal their contents against writes.
- Native open/save/folder dialogs and CoreGraphics display enumeration.
- ScreenCaptureKit display capture with a visible permission error in Broadcast Stats.
- AVFoundation camera/UVC capture, including Elgato HDMI capture cards, and stereo float audio
  input at 48 kHz. Stable device IDs persist in projects; automatic capture-card audio matching
  uses linked devices or an unambiguous identical device name, never the system microphone.
  Capture runs on serial queues with bounded frame leases and the existing audio/video buffer.
- Colours, images, text, browser pictures and FFmpeg file/playlist video and audio. Qt's macOS
  media backend lacks audio buffer output; native media uses FFmpeg and a shared playback clock.
- Software H.264 recording, replay and existing network controls. Encoders remain probed at
  runtime; a missing implementation is an error.
- A relocatable app/DMG packaging target that includes the workers, Qt, media dependencies,
  FFmpeg and FFprobe. Signing is local ad hoc signing, not Developer ID/notarization.

Window/game capture, Blackmagic SDK capture, device audio monitoring, system/browser audio,
VST selection and projectors remain unavailable in this macOS build. Existing projects retain
those sources/settings and report unsupported paths. A native GPU compositor, hardware media
acceptance and release signing remain later gates; the Qt UI's Metal backend does not imply
Metal scene composition.

## Build dependencies

Validated dependencies on this host: Apple Clang 21, macOS SDK 27.2, CMake 4.4.3, Ninja 1.13.2,
Qt 6.12 (WebEngine 6.11.2), FFmpeg 9.0.2, jsoncpp 1.9.8 and tomlplusplus 3.4.0. The native preset
uses the standard Apple Silicon Homebrew prefix. No Docker daemon is needed.

```sh
brew install cmake ninja pkgconf jsoncpp tomlplusplus qt ffmpeg libpng jpeg-turbo webp \
  speexdsp libsoup msgpack-c autoconf automake libtool
```

Homebrew's RNNoise cask was disabled on this host. Build upstream RNNoise v0.1.1 instead; the tag
resolves to `6cbfd53eb348a8d394e0757b4025c6ded34eb2b6`. Build output stays untracked:

```sh
git clone --depth 1 --branch v0.1.1 https://github.com/xiph/rnnoise.git build/deps/rnnoise
cd build/deps/rnnoise
./autogen.sh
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
Input can also select a device explicitly. Local audio monitoring remains unavailable.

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
