# SPDX-License-Identifier: Apache-2.0
find_package(PkgConfig REQUIRED)
pkg_check_modules(PORTAL REQUIRED IMPORTED_TARGET libsystemd libpipewire-0.3>=0.3.49
                  libei-1.0>=1.1 xkbcommon wayland-client)
pkg_get_variable(PROTOCOLS_DIR wayland-protocols pkgdatadir)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
set(XDG_OUTPUT xdg-output-unstable-v1)
set(XML ${PROTOCOLS_DIR}/unstable/xdg-output/${XDG_OUTPUT}.xml)
set(HEADER ${CMAKE_CURRENT_BINARY_DIR}/${XDG_OUTPUT}-client-protocol.h)
set(CODE ${CMAKE_CURRENT_BINARY_DIR}/${XDG_OUTPUT}-protocol.c)
add_custom_command(OUTPUT ${HEADER} ${CODE}
                   COMMAND ${WAYLAND_SCANNER} client-header ${XML} ${HEADER}
                   COMMAND ${WAYLAND_SCANNER} private-code ${XML} ${CODE}
                   DEPENDS ${XML} VERBATIM)
set(TARGET_NAME freerdp-shadow-subsystem-portal)
add_library(${TARGET_NAME} STATIC portal_shadow.c portal_session.c portal_input.c
            portal_video.c portal_clipboard.c ${HEADER} ${CODE})
target_include_directories(${TARGET_NAME} PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(${TARGET_NAME} PRIVATE PkgConfig::PORTAL ${CMAKE_DL_LIBS})
