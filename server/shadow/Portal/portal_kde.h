/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_PORTAL_KDE_H
#define FREERDP_SHADOW_PORTAL_KDE_H

#include <winpr/wtypes.h>

/* Zero-initialized, owned by the temporary head on the portal thread.
 * Keep both sizes until selection commits. A failed or interrupted apply
 * can leave either or both modes registered with KWin. */
typedef struct
{
	BOOL changed, borrowed;
	UINT32 global, nativeWidth, nativeHeight, refresh;
	UINT32 width, height, pendingWidth, pendingHeight;
	char uuid[64];
} PortalKdeMode;

/* Only after both portal sessions have identified the same virtual output.
 * If changed, restore with the same connector before closing its grant. */
BOOL portal_kde_mode(PortalKdeMode* state, const char* connector, UINT32 width, UINT32 height,
                     BOOL restore);
#endif
