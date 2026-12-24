/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_X11_GEOLOCATION_H
#define FREERDP_SHADOW_X11_GEOLOCATION_H

#include <winpr/wtypes.h>

typedef struct x11_geolocation x11Geolocation;

/* Single-threaded, owned by the location channel worker. A local reader opens
 * $XDG_RUNTIME_DIR/freerdp-location.sock and receives one JSON line, or EOF
 * without a line if no fix is available. No fix is retained for later use. */
x11Geolocation* x11_geolocation_new(void);
BOOL x11_geolocation_wanted(x11Geolocation* geo);
/* Pass -1 for accuracy when the client omitted the optional field. */
void x11_geolocation_publish(x11Geolocation* geo, double latitude, double longitude,
                             double accuracy);
void x11_geolocation_unavailable(x11Geolocation* geo);
void x11_geolocation_free(x11Geolocation* geo);

#endif
