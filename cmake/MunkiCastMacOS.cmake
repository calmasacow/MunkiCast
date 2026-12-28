# SPDX-FileCopyrightText: MunkiCast contributors
# SPDX-License-Identifier: GPL-3.0-or-later

# Qt's Vulkan header probe must not pull obsolete Intel /usr/local media headers into arm64.
set(Vulkan_INCLUDE_DIR "${CMAKE_SOURCE_DIR}/third_party/vulkan-headers/include"
    CACHE PATH "Vulkan headers (vendored)" FORCE)
enable_language(OBJCXX)
set(CMAKE_OBJCXX_STANDARD 23)
set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
if(MUNKICAST_BUILD_TESTS)
    enable_testing()
endif()
add_subdirectory(libs/lcore)
add_subdirectory(libs/lipc)
add_subdirectory(libs/llayout)
add_subdirectory(libs/ldoc)
add_subdirectory(libs/lsession)
add_subdirectory(libs/ltheme)
add_subdirectory(apps/munkicast-vst)
add_subdirectory(libs/lcomp)
add_subdirectory(libs/lcut)
add_subdirectory(libs/limport)
add_subdirectory(libs/lcapture)
add_subdirectory(libs/lencode)
add_subdirectory(apps/munkicast-source)
add_subdirectory(apps/munkicast-render)
add_subdirectory(apps/munkicast-ui)
if(MUNKICAST_BUILD_TESTS)
    add_subdirectory(tests/unit)
endif()

find_program(MUNKICAST_MACDEPLOYQT macdeployqt REQUIRED)
find_program(MUNKICAST_FFMPEG ffmpeg REQUIRED)
find_program(MUNKICAST_FFPROBE ffprobe REQUIRED)
add_custom_target(package-macos
    COMMAND "${CMAKE_COMMAND}" "-DBUILD_DIR=${CMAKE_BINARY_DIR}" "-DSOURCE_DIR=${CMAKE_SOURCE_DIR}"
        "-DMACDEPLOYQT=${MUNKICAST_MACDEPLOYQT}" "-DFFMPEG=${MUNKICAST_FFMPEG}"
        "-DFFPROBE=${MUNKICAST_FFPROBE}" -P "${CMAKE_SOURCE_DIR}/cmake/PackageMacOS.cmake"
    DEPENDS munkicast-ui munkicast-render munkicast-source munkicast-vst
    USES_TERMINAL)
