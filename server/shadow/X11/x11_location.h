/* FreeRDP X11 Shadow: on-demand location redirection.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef FREERDP_SERVER_SHADOW_X11_LOCATION_H
#define FREERDP_SERVER_SHADOW_X11_LOCATION_H

#include <freerdp/server/shadow.h>

typedef struct x11_shadow_location x11ShadowLocation;

WINPR_ATTR_NODISCARD
x11ShadowLocation* x11_location_start(rdpShadowClient* client);
void x11_location_stop(x11ShadowLocation* location);

#endif /* FREERDP_SERVER_SHADOW_X11_LOCATION_H */
