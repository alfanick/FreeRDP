/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SERVER_SHADOW_X11_MICROPHONE_H
#define FREERDP_SERVER_SHADOW_X11_MICROPHONE_H

#include <freerdp/server/shadow.h>

void x11_microphone_init(rdpShadowClient* client);
void x11_microphone_uninit(rdpShadowClient* client);

#endif
