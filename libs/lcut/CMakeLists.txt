# SPDX-FileCopyrightText: MunkiCast contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# What an edited timeline looks and sounds like: files decoded, clips composited, tracks mixed.
#
# No Qt, no window and no clock. The Edit page's viewer asks it for the frame under the playhead
# and an export asks it for every frame in turn, and since they ask the same thing of the same
# code, what is exported is what was seen.

add_library(lcut STATIC
    src/gpu.cpp
    src/image.cpp
    src/render.cpp
    src/media.cpp
    src/mix.cpp
    src/sync.cpp
)
add_library(munkicast::lcut ALIAS lcut)
target_include_directories(lcut PUBLIC include)
if(WIN32)
    include(WindowsFFmpeg)
    target_link_libraries(lcut PUBLIC munkicast::ldoc
        PRIVATE munkicast::lcomp munkicast::windows_ffmpeg)
    return()
endif()
find_package(PkgConfig REQUIRED)
pkg_check_modules(LCUT_FFMPEG REQUIRED IMPORTED_TARGET
    libavformat libavcodec libavutil libswscale libswresample)
target_link_libraries(lcut
    PUBLIC munkicast::ldoc
    PRIVATE munkicast::flags munkicast::lcomp munkicast::lcore PkgConfig::LCUT_FFMPEG
)
if(APPLE)
    return()
endif()
# Decoding, compositing and colour on the card. Elsewhere gpu.cpp says there is no card, and the
# rest of this library does it all.
find_package(Vulkan REQUIRED)
include(CompileShader)
munkicast_compile_shader(lcut shaders/cut_yuv.comp)
munkicast_compile_shader(lcut shaders/cut_place.comp)
munkicast_compile_shader(lcut shaders/cut_transition.comp)
munkicast_compile_shader(lcut shaders/cut_wire.comp)
# The effects are the live compositor's own.
munkicast_compile_shader(lcut ../lrhi/shaders/filter.comp)
target_link_libraries(lcut PRIVATE Vulkan::Vulkan)
target_compile_definitions(lcut PRIVATE MUNKICAST_CUT_GPU=1)
