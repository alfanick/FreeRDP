# SPDX-License-Identifier: Apache-2.0
find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)
add_executable(web-native worker.c graphics.c)
target_sources(web-native PRIVATE
  ../devices.c ../audio.c ../camera.c ../clipboard.c
  ../../../server/shadow/X11/x11_clipboard_formats.c)
set_target_properties(web-native PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(web-native PRIVATE freerdp-client freerdp winpr ZLIB::ZLIB Threads::Threads)
