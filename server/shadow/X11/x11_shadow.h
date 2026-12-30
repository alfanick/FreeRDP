/* Modified by the Console RDP project, 2026. */
/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 *
 * Copyright 2011-2014 Marc-Andre Moreau <marcandre.moreau@gmail.com>
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef FREERDP_SERVER_SHADOW_X11_H
#define FREERDP_SERVER_SHADOW_X11_H

#include <freerdp/server/shadow.h>
#include "x11_touch.h"

typedef struct x11_shadow_subsystem x11ShadowSubsystem;

#include <winpr/crt.h>
#include <winpr/synch.h>
#include <winpr/thread.h>
#include <winpr/stream.h>
#include <winpr/interlocked.h>
#include <winpr/collections.h>

#include <X11/Xlib.h>

#ifdef WITH_XSHM
#include <X11/extensions/XShm.h>
#endif

#ifdef WITH_XFIXES
#include <X11/extensions/Xfixes.h>
#endif

#ifdef WITH_XTEST
#include <X11/extensions/XTest.h>
#endif

#ifdef WITH_XDAMAGE
#include <X11/extensions/Xdamage.h>
#endif

#ifdef WITH_XINERAMA
#include <X11/extensions/Xinerama.h>
#endif

#ifdef WITH_SHADOW_XRANDR
#include "x11_layout.h"
#endif

struct x11_shadow_subsystem
{
	rdpShadowSubsystem common;

	HANDLE thread;
	HANDLE stopEvent;

	UINT32 bpp;
	UINT32 scaleNum;
	UINT32 scaleDen;
	RECTANGLE_16 content; /* scaled picture within the remote surface, excluding padding */
	ShadowTouchGeometry inputGeometry;
	BOOL refreshSurface;
	BOOL queryFocus;
	UINT32 canvasWidth, canvasHeight; /* dynamic RDP size, zero on the regular desktop */
	volatile LONG changing;
#ifdef WITH_SHADOW_XRANDR
	CRITICAL_SECTION layoutLock;
	X11Lease* lease;
	X11Box pinned;
	int randrEvents;
	UINT64 verifyAfter;
	BOOL layoutBlocked;
#endif
	int deltaRemainderX;
	int deltaRemainderY;
	UINT32 buttonsDown;
	int xfds;
	UINT32 depth;
	UINT32 width;
	UINT32 height;
	int number;
	XImage* image;
	Screen* screen;
	Visual* visual;
	Display* display;
	UINT32 scanline_pad;
	BOOL composite;

	BOOL use_xshm;
	BOOL use_xfixes;
	BOOL use_xdamage;
	BOOL use_xinerama;

	XImage* fb_image;
	Window root_window;
	XShmSegmentInfo fb_shm_info;
	BOOL fb_shm_attached;
	BOOL fb_shm_removed;

	BOOL overlayCursor;
	BOOL cursorOnMonitor;
	UINT32 cursorHotX;
	UINT32 cursorHotY;
	UINT32 cursorWidth;
	UINT32 cursorHeight;
	UINT64 cursorId;
	RECTANGLE_16 cursorInk;
	UINT64 cursorGeneration;
	BYTE* cursorPixels;
	UINT32 cursorMaxWidth;
	UINT32 cursorMaxHeight;
	rdpShadowClient* lastMouseClient;

#ifdef WITH_XDAMAGE
	Damage xdamage;
	int xdamage_notify_event;
	XserverRegion xdamage_region;
#endif

#ifdef WITH_XFIXES
	int xfixes_cursor_notify_event;
#endif
	UINT32 format;
	WCHAR surrogate;
};

static inline void x11_publish_input_geometry(x11ShadowSubsystem* sub)
{
	const MONITOR_DEF* m = &sub->common.monitors[sub->common.selectedMonitor];
	ShadowTouchGeometry g = { .content = sub->content,
		                      .width = sub->width,
		                      .height = sub->height,
		                      .x = (UINT32)m->left,
		                      .y = (UINT32)m->top,
		                      .num = sub->scaleNum,
		                      .den = sub->scaleDen,
		                      .pen = TRUE,
		                      .desktopWidth = (UINT32)(m->right - m->left + 1),
		                      .desktopHeight = (UINT32)(m->bottom - m->top + 1) };
	EnterCriticalSection(&sub->common.server->lock);
	sub->inputGeometry = g;
	LeaveCriticalSection(&sub->common.server->lock);
}

static inline BOOL x11_touch_geometry(rdpShadowSubsystem* common, ShadowTouchGeometry* g)
{
	x11ShadowSubsystem* sub = (x11ShadowSubsystem*)common;
	if (InterlockedCompareExchange(&sub->changing, 0, 0))
		return FALSE;
	EnterCriticalSection(&common->server->lock);
	*g = sub->inputGeometry;
	LeaveCriticalSection(&common->server->lock);
	return g->width && g->height;
}

#ifdef __cplusplus
extern "C"
{
#endif

#ifdef __cplusplus
}
#endif

#endif /* FREERDP_SERVER_SHADOW_X11_H */
