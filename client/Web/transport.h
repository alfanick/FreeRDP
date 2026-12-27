/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_WEB_TRANSPORT_H
#define FREERDP_WEB_TRANSPORT_H

#include <freerdp/freerdp.h>

/* One browser connection per module. Install from the FreeRDP worker before connecting. */
BOOL web_transport_install(freerdp* instance, BOOL udp);

/* Browser main thread callbacks. Input is copied before these return. */
void web_receive(int udp, const void* data, int length);
void web_udp_eof(void);
void web_eof(void);

#endif
