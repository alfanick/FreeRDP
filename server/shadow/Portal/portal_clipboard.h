/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_PORTAL_CLIPBOARD_H
#define FREERDP_SHADOW_PORTAL_CLIPBOARD_H
#include "portal_shadow.h"

BOOL portal_clipboard_init(PortalShadow* p);
BOOL portal_clipboard_dispatch(PortalShadow* p);
void portal_clipboard_uninit(PortalShadow* p);
void portal_clipboard_message(PortalShadow* p, wMessage* message);
#endif
