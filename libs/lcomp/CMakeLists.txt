# SPDX-FileCopyrightText: MunkiCast contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The scene walk and the preview that carries its picture to another process.
#
# No Qt or capture. Shared scene plans feed the CPU executor, the native macOS Metal executor,
# or the Vulkan executor in lrhi. Each renderer owns its executor and device (ADR-0042).

if(WIN32)
    include(WindowsAudioEffects)
    find_package(Qt6 6.8 REQUIRED COMPONENTS Gui)
    add_library(lcomp STATIC src/composite.cpp src/filters.cpp src/lut.cpp src/image.cpp
        src/preview.cpp src/process_win32.cpp src/vst.cpp src/audio_filters.cpp)
    add_library(munkicast::lcomp ALIAS lcomp)
    target_include_directories(lcomp PUBLIC include)
    target_link_libraries(lcomp PUBLIC munkicast::flags munkicast::ldoc munkicast::lipc
        PRIVATE Qt6::Gui Qt6::Core windows_rnnoise windows_speexdsp)
    add_dependencies(lcomp munkicast-vst)
    return()
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBPNG  REQUIRED IMPORTED_TARGET libpng)
pkg_check_modules(LIBJPEG REQUIRED IMPORTED_TARGET libjpeg)
pkg_check_modules(LIBWEBP REQUIRED IMPORTED_TARGET libwebp)
pkg_check_modules(RNNOISE REQUIRED IMPORTED_TARGET rnnoise)
pkg_check_modules(SPEEXDSP REQUIRED IMPORTED_TARGET speexdsp)

add_library(lcomp STATIC
    src/composite.cpp
    src/filters.cpp
    src/lut.cpp
    src/audio_filters.cpp
    src/vst.cpp
    src/image.cpp
    src/preview.cpp
)
add_library(munkicast::lcomp ALIAS lcomp)
if(APPLE)
    target_sources(lcomp PRIVATE src/metal.mm)
    set_source_files_properties(src/metal.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(lcomp PRIVATE "-framework Metal" "-framework Foundation" "-framework CoreVideo")
endif()
target_compile_definitions(lcomp PRIVATE MUNKICAST_VST_EXE="$<TARGET_FILE:munkicast-vst>")
add_dependencies(lcomp munkicast-vst)

target_include_directories(lcomp PUBLIC include)
target_link_libraries(lcomp
    PUBLIC munkicast::flags munkicast::ldoc munkicast::lipc
    PRIVATE PkgConfig::LIBPNG PkgConfig::LIBJPEG PkgConfig::LIBWEBP
            PkgConfig::RNNOISE PkgConfig::SPEEXDSP
)
