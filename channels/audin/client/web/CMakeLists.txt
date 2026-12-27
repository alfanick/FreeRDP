# SPDX-License-Identifier: Apache-2.0
define_channel_client_subsystem("audin" "web" "")
set(${MODULE_PREFIX}_SRCS audin_web.c)
set(${MODULE_PREFIX}_LIBS freerdp)
include_directories(${CMAKE_SOURCE_DIR}/client/Web)
add_channel_client_subsystem_library(${MODULE_PREFIX} ${MODULE_NAME} ${CHANNEL_NAME} "" TRUE "")
