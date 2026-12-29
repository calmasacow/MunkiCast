# SPDX-FileCopyrightText: MunkiCast contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The encoder: capture or composite in, a playable file out. ADR-0006 is the encoder ladder
# this walks; ADR-0005 puts it in the render process, which is where the GPU already is.

if(WIN32)
    include(WindowsFFmpeg)
    add_library(lencode STATIC src/native_recorder.cpp src/encoder.cpp src/config.cpp src/hardware.cpp src/mf_d3d11.cpp)
    add_library(munkicast::lencode ALIAS lencode)
    target_include_directories(lencode PUBLIC include)
    target_link_libraries(lencode PUBLIC munkicast::lcomp PRIVATE munkicast::lcapture d3d11 dxgi
        mfplat mfreadwrite mfuuid ole32
        munkicast::windows_ffmpeg)
    target_compile_definitions(lencode PRIVATE MUNKICAST_HAVE_FFNVCODEC=0)
    return()
endif()
find_package(PkgConfig REQUIRED)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET
    libavcodec libavformat libavutil libswscale libswresample)
# nv-codec-headers: NVENC reads compositor frames from GPU memory. Optional; without it every
# frame is read back and uploaded.
pkg_check_modules(FFNVCODEC IMPORTED_TARGET ffnvcodec)

add_library(lencode
    src/encoder.cpp
    src/config.cpp
    src/hardware.cpp
)
add_library(munkicast::lencode ALIAS lencode)
if(APPLE)
    target_link_libraries(lencode PRIVATE "-framework CoreVideo")
endif()

target_include_directories(lencode PUBLIC include)
target_link_libraries(lencode
    PUBLIC
        munkicast::ldoc
    PRIVATE
        munkicast::flags
        munkicast::lcore
        PkgConfig::FFMPEG
        $<TARGET_NAME_IF_EXISTS:PkgConfig::FFNVCODEC>
)
target_compile_definitions(lencode PRIVATE
    MUNKICAST_HAVE_FFNVCODEC=$<BOOL:${FFNVCODEC_FOUND}>)
