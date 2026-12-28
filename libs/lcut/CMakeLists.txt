# SPDX-FileCopyrightText: MunkiCast contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# What an edited timeline looks and sounds like: files decoded, clips composited, tracks mixed.
#
# No Qt, no window and no clock. The Edit page's viewer asks it for the frame under the playhead
# and an export asks it for every frame in turn, and since they ask the same thing of the same
# code, what is exported is what was seen.

add_library(lcut STATIC
    src/image.cpp
    src/render.cpp
    src/media.cpp
    src/mix.cpp
    src/sync.cpp
)
add_library(munkicast::lcut ALIAS lcut)
target_include_directories(lcut PUBLIC include)
# Decoding, compositing and colour on the card: Direct3D 11 on Windows, Metal on a Mac and Vulkan
# elsewhere. Where there is no card that can, Gpu::open says so and the rest of this does it all.
if(WIN32)
    include(WindowsFFmpeg)
    target_sources(lcut PRIVATE src/gpu_d3d11.cpp)
    target_link_libraries(lcut PUBLIC munkicast::ldoc
        PRIVATE munkicast::lcomp munkicast::windows_ffmpeg d3d11 dxgi d3dcompiler)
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
    target_sources(lcut PRIVATE src/gpu_metal.mm)
    set_source_files_properties(src/gpu_metal.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(lcut PRIVATE "-framework Metal" "-framework Foundation"
        "-framework CoreVideo")
    return()
endif()
target_sources(lcut PRIVATE src/gpu_vulkan.cpp)
find_package(Vulkan REQUIRED)
include(CompileShader)
munkicast_compile_shader(lcut shaders/cut_yuv.comp)
munkicast_compile_shader(lcut shaders/cut_place.comp)
munkicast_compile_shader(lcut shaders/cut_transition.comp)
munkicast_compile_shader(lcut shaders/cut_wire.comp)
# The effects are the live compositor's own.
munkicast_compile_shader(lcut ../lrhi/shaders/filter.comp)
target_link_libraries(lcut PRIVATE Vulkan::Vulkan)
