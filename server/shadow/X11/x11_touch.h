/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SERVER_SHADOW_X11_TOUCH_H
#define FREERDP_SERVER_SHADOW_X11_TOUCH_H

#include <freerdp/server/shadow.h>

typedef struct x11_shadow_touch x11ShadowTouch;

typedef struct
{
	RECTANGLE_16 content;
	UINT32 width, height, x, y, num, den;
	UINT32 desktopWidth, desktopHeight;
	BOOL pen;
} ShadowTouchGeometry;

typedef enum
{
	SHADOW_TOUCH_DOWN,
	SHADOW_TOUCH_MOVE,
	SHADOW_TOUCH_UP,
	SHADOW_TOUCH_FRAME
} ShadowTouchAction;

typedef struct shadow_touch_backend
{
	/* Supply a synchronized snapshot independent of the pixel surface lock.
	 * All callbacks run on the RDPEI worker. No contact callback means uinput. */
	BOOL (*geometry)(rdpShadowSubsystem* sub, ShadowTouchGeometry* geometry);
	BOOL (*contact)(rdpShadowSubsystem* sub, ShadowTouchAction action, UINT32 slot, int x, int y);
} ShadowTouchBackend;

WINPR_ATTR_NODISCARD
x11ShadowTouch* x11_touch_start(rdpShadowClient* client);
void x11_touch_stop(x11ShadowTouch* touch);

#endif
