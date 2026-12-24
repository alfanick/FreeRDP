/* FreeRDP X11 Shadow: per-connection redirected drives.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef FREERDP_SHADOW_X11_DRIVES_H
#define FREERDP_SHADOW_X11_DRIVES_H

#include <freerdp/server/shadow.h>

typedef struct x11_drives x11Drives;

x11Drives* x11_drives_start(rdpShadowClient* client);
void x11_drives_stop(x11Drives* drives);

#endif
