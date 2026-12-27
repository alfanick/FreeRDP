# SPDX-License-Identifier: Apache-2.0
define_channel_client_subsystem("rdpecam" "web" "")
set(${MODULE_PREFIX}_SRCS camera_web.c)
set(${MODULE_PREFIX}_LIBS winpr freerdp)
add_channel_client_subsystem_library(${MODULE_PREFIX} ${MODULE_NAME} ${CHANNEL_NAME} "" TRUE "")
