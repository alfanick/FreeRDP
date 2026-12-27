# SPDX-License-Identifier: Apache-2.0
find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)
add_executable(web-native worker.c graphics.c)
set_target_properties(web-native PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(web-native PRIVATE freerdp-client freerdp winpr ZLIB::ZLIB Threads::Threads)
