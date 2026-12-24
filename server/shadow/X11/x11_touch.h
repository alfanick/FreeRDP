/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SERVER_SHADOW_X11_TOUCH_H
#define FREERDP_SERVER_SHADOW_X11_TOUCH_H

#include <freerdp/server/shadow.h>

typedef struct x11_shadow_touch x11ShadowTouch;

WINPR_ATTR_NODISCARD
x11ShadowTouch* x11_touch_start(rdpShadowClient* client);
void x11_touch_stop(x11ShadowTouch* touch);

#endif
