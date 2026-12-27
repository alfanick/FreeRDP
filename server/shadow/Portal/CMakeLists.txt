# SPDX-License-Identifier: Apache-2.0
find_package(PkgConfig REQUIRED)
pkg_check_modules(PORTAL REQUIRED IMPORTED_TARGET libsystemd libpipewire-0.3>=0.3.49
                  libei-1.0>=1.1 xkbcommon wayland-client)
pkg_get_variable(PROTOCOLS_DIR wayland-protocols pkgdatadir)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
set(BINDINGS)
foreach(XML
        ${PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml
        ${PROTOCOLS_DIR}/stable/viewporter/viewporter.xml
        ${PROTOCOLS_DIR}/unstable/xdg-output/xdg-output-unstable-v1.xml
        ${CMAKE_CURRENT_SOURCE_DIR}/protocols/hyprland-lock-notify-v1.xml
        ${CMAKE_CURRENT_SOURCE_DIR}/protocols/kde-output-device-v2.xml
        ${CMAKE_CURRENT_SOURCE_DIR}/protocols/kde-output-management-v2.xml
        ${CMAKE_CURRENT_SOURCE_DIR}/protocols/virtual-keyboard-unstable-v1.xml
        ${CMAKE_CURRENT_SOURCE_DIR}/protocols/wlr-virtual-pointer-unstable-v1.xml
        ${CMAKE_CURRENT_SOURCE_DIR}/protocols/wlr-data-control-unstable-v1.xml)
  get_filename_component(PROTOCOL ${XML} NAME_WE)
  set(HEADER ${CMAKE_CURRENT_BINARY_DIR}/${PROTOCOL}-client-protocol.h)
  set(CODE ${CMAKE_CURRENT_BINARY_DIR}/${PROTOCOL}-protocol.c)
  add_custom_command(OUTPUT ${HEADER} ${CODE}
                     COMMAND ${WAYLAND_SCANNER} client-header ${XML} ${HEADER}
                     COMMAND ${WAYLAND_SCANNER} private-code ${XML} ${CODE}
                     DEPENDS ${XML} VERBATIM)
  list(APPEND BINDINGS ${HEADER} ${CODE})
endforeach()
set(TARGET_NAME freerdp-shadow-subsystem-portal)
add_library(${TARGET_NAME} STATIC portal_shadow.c portal_session.c portal_input.c
            portal_video.c portal_dynamic.c portal_kde.c portal_mirror.c portal_clipboard.c
            portal_data_control.c ${BINDINGS})
target_include_directories(${TARGET_NAME} PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_compile_definitions(${TARGET_NAME} PRIVATE _GNU_SOURCE)
target_link_libraries(${TARGET_NAME} PRIVATE PkgConfig::PORTAL ${CMAKE_DL_LIBS})
