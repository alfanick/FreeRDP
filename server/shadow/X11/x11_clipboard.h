/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_X11_CLIPBOARD_H
#define FREERDP_SHADOW_X11_CLIPBOARD_H

#include <freerdp/server/shadow.h>

typedef struct x11_shadow_clipboard x11ShadowClipboard;

WINPR_ATTR_NODISCARD
x11ShadowClipboard* x11_clipboard_start(rdpShadowClient* client);
void x11_clipboard_stop(x11ShadowClipboard* clip);

#endif
