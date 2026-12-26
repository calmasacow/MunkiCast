# SPDX-FileCopyrightText: MunkiCast contributors
# SPDX-License-Identifier: GPL-3.0-or-later
# Reuse the LGPL FFmpeg DLLs shipped with the supported Qt SDK. Fetch public headers only.
# Playback and recording both ask for it, and there is one of it.
include_guard(GLOBAL)
include(FetchContent)
FetchContent_Declare(windows_ffmpeg_headers
    URL https://codeload.github.com/FFmpeg/FFmpeg/tar.gz/refs/tags/n7.1
    URL_HASH SHA256=7ddad2d992bd250a6c56053c26029f7e728bebf0f37f80cf3f8a0e6ec706431a)
FetchContent_MakeAvailable(windows_ffmpeg_headers)
get_target_property(_qt_core Qt6::Core IMPORTED_LOCATION_RELEASE)
get_filename_component(_qt_bin "${_qt_core}" DIRECTORY)
find_program(_dumpbin dumpbin REQUIRED)
find_program(_import_lib lib REQUIRED)
set(_ffmpeg_generated "${CMAKE_BINARY_DIR}/ffmpeg-imports")
file(MAKE_DIRECTORY "${_ffmpeg_generated}/libavutil")
# avconfig.h is a generated public header. The native x64 ABI is little endian, with
# unaligned access; these are architecture properties, not codec/device assumptions.
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR NOT CMAKE_CXX_BYTE_ORDER STREQUAL "LITTLE_ENDIAN")
    message(FATAL_ERROR "The Windows FFmpeg SDK integration requires little-endian x64")
endif()
file(WRITE "${_ffmpeg_generated}/libavutil/avconfig.h"
    "#pragma once\n#define AV_HAVE_BIGENDIAN 0\n#define AV_HAVE_FAST_UNALIGNED 1\n")
add_library(windows_ffmpeg INTERFACE)
add_library(munkicast::windows_ffmpeg ALIAS windows_ffmpeg)
target_include_directories(windows_ffmpeg SYSTEM INTERFACE
    "${_ffmpeg_generated}" "${windows_ffmpeg_headers_SOURCE_DIR}")
foreach(_component IN ITEMS avcodec-61 avformat-61 avutil-59 swscale-8 swresample-5)
    set(_dll "${_qt_bin}/${_component}.dll")
    if(NOT EXISTS "${_dll}")
        message(FATAL_ERROR "Missing supported Qt FFmpeg 7.1 library: ${_dll}")
    endif()
    set(_def "${_ffmpeg_generated}/${_component}.def")
    set(_lib "${_ffmpeg_generated}/${_component}.lib")
    if(NOT EXISTS "${_lib}")
        execute_process(COMMAND "${_dumpbin}" /nologo /exports "${_dll}"
            OUTPUT_VARIABLE _exports COMMAND_ERROR_IS_FATAL ANY)
        string(REPLACE "\n" ";" _lines "${_exports}")
        set(_symbols "LIBRARY ${_component}.dll\nEXPORTS\n")
        foreach(_line IN LISTS _lines)
            if(_line MATCHES "^[ ]+[0-9]+[ ]+[0-9A-F]+[ ]+[0-9A-F]+[ ]+([A-Za-z_][A-Za-z_0-9]*)")
                string(APPEND _symbols "${CMAKE_MATCH_1}\n")
            endif()
        endforeach()
        file(WRITE "${_def}" "${_symbols}")
        execute_process(COMMAND "${_import_lib}" /nologo /machine:x64 "/def:${_def}" "/out:${_lib}"
            COMMAND_ERROR_IS_FATAL ANY)
    endif()
    target_link_libraries(windows_ffmpeg INTERFACE "${_lib}")
    # Executables and tests must also run from the build tree without an SDK PATH.
    configure_file("${_dll}" "${CMAKE_BINARY_DIR}/bin/${_component}.dll" COPYONLY)
endforeach()
