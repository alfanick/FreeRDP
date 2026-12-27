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

#define PORTAL_KDE_MAX_OUTPUTS 32

/* Identities in Plasma screen order. KWin may renumber its priorities when
 * it creates the virtual output, so record the screen index separately. */
typedef struct
{
	BOOL active, changed, borrowedOrder;
	UINT32 count, physical;
	INT32 scale; /* Selected physical scale, Wayland 24.8 fixed point. */
	struct
	{
		UINT32 global, priority;
		INT32 scale;
		char uuid[64];
	} outputs[PORTAL_KDE_MAX_OUTPUTS];
} PortalKdeOrder;

/* Only after both portal sessions have identified the same virtual output.
 * If changed, restore with the same connector before closing its grant. */
BOOL portal_kde_mode(PortalKdeMode* state, const char* connector, UINT32 width, UINT32 height,
                     BOOL restore);

/* Before xdg-output identifies the new connector, a NULL name is allowed
 * only for this read-only query of the exact Console RDP virtual display. */
BOOL portal_kde_scale(const char* connector, INT32* scale);
UINT32 portal_kde_logical(UINT32 pixels, INT32 scale);

/* Snapshot before opening the child grant. Swap order and inherit scale
 * once after verifying both grants. Subsequent calls only verify the state.
 * If changed, restore before releasing the temporary display. */
BOOL portal_kde_snapshot(PortalKdeOrder* state, const char* physical);
BOOL portal_kde_order(PortalKdeOrder* state, const char* physical, const char* connector,
                      BOOL restore);
#endif
