/* SPDX-License-Identifier: Apache-2.0 */
/* X11 desktop adaptation is kept independent of the RDP worker threads. */
#ifndef CONSOLE_RDP_X11_LAYOUT_H
#define CONSOLE_RDP_X11_LAYOUT_H

#include <stdbool.h>
#include <stdint.h>
#include <X11/Xlib.h>
#include <X11/extensions/Xrandr.h>

#define CRDP_HEADS 16
#define CRDP_WINDOWS 1024

typedef struct
{
	int x, y, w, h;
} X11Box;

typedef struct
{
	X11Box box;
	RROutput output;
	RRCrtc crtc;
	RRMode mode;
	Rotation rotation;
	uint64_t identity;
} X11Head;

typedef struct
{
	int width, height, mmWidth, mmHeight;
	RROutput primary;
	unsigned count;
	X11Head heads[CRDP_HEADS];
} X11Layout;

typedef struct
{
	Window id;
	X11Box box, work;
	unsigned head;
	unsigned long state, desktop;
} X11Placement;

typedef struct
{
	/* Bottom to top, no titles, application names or client data. */
	unsigned count;
	unsigned long desktop;
	Window focus;
	X11Placement items[CRDP_WINDOWS];
} X11Windows;

typedef struct X11Lease X11Lease;

bool x11_layout_resize(Display* display, X11Lease** lease, X11Box selected, int width, int height,
                       X11Box* result);
bool x11_layout_restore(Display* display, X11Lease** lease, X11Box* result);
bool x11_layout_matches(Display* display, const X11Lease* lease);
void x11_layout_close(X11Lease* lease);
bool x11_layout_recover(void);
const char* x11_layout_error(void);

/* Work areas include panel reservations. All geometry is monitor relative
 * until it is translated back into X11 root coordinates. */
X11Box x11_window_map(X11Box box, X11Box old, X11Box target);
bool x11_windows_save(Display* d, const X11Layout* screen, X11Windows* windows,
                      const uint8_t tag[16]);
void x11_windows_apply(Display* d, const X11Layout* target, const X11Windows* windows,
                       const X11Windows* current, const uint8_t tag[16], bool restore);
void x11_windows_forget(Display* d, const X11Windows* windows, const uint8_t tag[16]);
bool x11_tag(Display* d, Window window, const uint8_t tag[16], bool add);

/* Pure placement calculation also used by the regression checks. */
bool x11_layout_fit(X11Layout* layout, unsigned selected, int width, int height);
bool x11_layout_align(Rotation rotation, int* width, int* height);
unsigned x11_muffin_tile(unsigned long state, unsigned long constraints);
void x11_windows_settle(Display* d, const X11Layout* target, const X11Windows* before);
#endif
