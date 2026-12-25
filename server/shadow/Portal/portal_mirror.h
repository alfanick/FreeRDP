/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_PORTAL_MIRROR_H
#define FREERDP_SHADOW_PORTAL_MIRROR_H
#include "portal_shadow.h"

typedef struct portal_mirror PortalMirror;
PortalMirror* portal_mirror_open(PortalSession* physical, UINT32 width, UINT32 height);
BOOL portal_mirror_resize(PortalMirror* m, PortalSession* physical, UINT32 width, UINT32 height);
BOOL portal_mirror_visible(PortalMirror* m);
BOOL portal_mirror_present(PortalMirror* m, const rdpShadowSurface* surface, BOOL changed);
void portal_mirror_close(PortalMirror* m);

#endif
