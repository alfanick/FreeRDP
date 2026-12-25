/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_PORTAL_VIDEO_H
#define FREERDP_SHADOW_PORTAL_VIDEO_H
#include "portal_shadow.h"

BOOL portal_video_resize(PortalShadow* p, UINT32 width, UINT32 height);
BOOL portal_video_prime(PortalShadow* p);
BOOL portal_video_init(PortalShadow* p);
void portal_video_uninit(PortalShadow* p);
int portal_video_fd(PortalShadow* p);
BOOL portal_video_dispatch(PortalShadow* p, BOOL active, BOOL refresh);
#endif
