# SPDX-FileCopyrightText: MunkiCast contributors
# SPDX-License-Identifier: GPL-3.0-or-later

if(WIN32)
    set(atomic_file_source src/atomic_file_win32.cpp)
else()
    set(atomic_file_source src/atomic_file.cpp)
endif()

add_library(lcore STATIC
    ${atomic_file_source}
    src/log.cpp
    src/ulid.cpp
)
add_library(munkicast::lcore ALIAS lcore)

target_include_directories(lcore PUBLIC include)
target_link_libraries(lcore PUBLIC munkicast::flags)
if(WIN32)
    target_link_libraries(lcore PRIVATE advapi32)
endif()
