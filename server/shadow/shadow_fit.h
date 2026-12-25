/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SERVER_SHADOW_FIT_H
#define FREERDP_SERVER_SHADOW_FIT_H

#include <freerdp/server/shadow.h>
#include <winpr/interlocked.h>
#include <winpr/synch.h>

/* A private canvas for a valid DISP request the desktop could not apply. */
struct shadow_fit
{
	rdpShadowSurface* canvas;
	RECTANGLE_16 source, picture;
};

/* Pass 0,0 to discard the old projection. */
BOOL shadow_fit_set(rdpShadowClient* client, UINT32 width, UINT32 height);
BOOL shadow_fit_size(rdpShadowClient* client, const rdpShadowSurface* surface, UINT32* width,
                     UINT32* height);
/* The returned pixels are valid only while the caller holds surface->lock. */
const rdpShadowSurface* shadow_fit_render(rdpShadowClient* client, const rdpShadowSurface* surface);
BOOL shadow_fit_cursor(rdpShadowClient* client, UINT32* x, UINT32* y);

/* Both directions include the first and last visible pixel. */
static inline UINT32 shadow_fit_axis(UINT32 pixel, UINT32 from, UINT32 to)
{
	return from <= 1 ? 0 : (UINT32)(((UINT64)pixel * (to - 1) + (from - 1) / 2) / (from - 1));
}

static inline BOOL shadow_fit_map(const RECTANGLE_16* from, const RECTANGLE_16* to, UINT32* x,
                                  UINT32* y)
{
	if (*x < from->left || *x >= from->right || *y < from->top || *y >= from->bottom)
		return FALSE;
	*x =
	    to->left + shadow_fit_axis(*x - from->left, from->right - from->left, to->right - to->left);
	*y = to->top + shadow_fit_axis(*y - from->top, from->bottom - from->top, to->bottom - to->top);
	return TRUE;
}

#endif
