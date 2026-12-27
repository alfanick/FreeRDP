/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_PORTAL_H
#define FREERDP_SHADOW_PORTAL_H

#include <freerdp/server/shadow.h>
#include <winpr/interlocked.h>
#include <winpr/thread.h>
#include "portal_session.h"
#include "portal_kde.h"

typedef struct portal_input PortalInput;
typedef struct portal_clipboard PortalClipboard;
typedef struct portal_video PortalVideo;
typedef struct portal_dynamic PortalDynamic;
typedef struct portal_mirror PortalMirror;
typedef struct portal_shadow
{
	rdpShadowSubsystem common;
	PortalSession* session;
	/* The physical capture/grant and the peer input queue are never replaced.
	 * Only the owner thread accesses the dynamic output and its device state. */
	struct portal_shadow *virtualOutput, *physical;
	PortalDynamic* dynamic;
	PortalMirror* mirror;
	PortalSessionOptions options;
	volatile LONG changing;
	BOOL haveSnapshot;
	PortalKdeMode kdeMode;
	PortalKdeOrder kdeOrder;
	BOOL fixedVirtual;
	PortalInput* input;
	int wakeFd;
	UINT32 width, height;
	RECTANGLE_16 content;
	PortalClipboard* clipboard;
	PortalVideo* video;
	HANDLE thread;
	volatile LONG active, interactive, locked, stopping;
	BOOL eis, started, failed;
	volatile LONG64 pointerInput;
	UINT32 paddedWidth, paddedHeight;
} PortalShadow;

BOOL portal_shadow_interactive(PortalShadow* shadow);
void portal_shadow_wake(PortalShadow* shadow);
#endif
