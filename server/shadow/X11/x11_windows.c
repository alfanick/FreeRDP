/* SPDX-License-Identifier: Apache-2.0 */
/* Snapshot and restore normal, managed top-level windows through EWMH. */
#include "x11_layout.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>

enum
{
	MAX_H = 1,
	MAX_V = 2,
	FULLSCREEN = 4,
	MINIMIZED = 8,
	/* The first four bits are the EWMH flags in the original V1 journal.
	 * Keep its binary layout and distinguish old, unadjusted client boxes. */
	TILE_SHIFT = 4,
	TILE_MASK = 0xf0,
	MUFFIN_FRAME = 0x100,
};

static const char* const states[] = { "_NET_WM_STATE_MAXIMIZED_HORZ",
	                                  "_NET_WM_STATE_MAXIMIZED_VERT", "_NET_WM_STATE_FULLSCREEN",
	                                  "_NET_WM_STATE_HIDDEN" };

static int clamp(int value, int low, int high)
{
	if (value < low)
		return low;
	return value > high ? high : value;
}

/* Round once, including negative offsets for windows straddling screens. */
static int project(int x, int span, int target)
{
	const int64_t value = (int64_t)x * target;
	return (int)((value + (value >= 0 ? span / 2 : -span / 2)) / span);
}

X11Box x11_window_map(X11Box b, X11Box from, X11Box to)
{
	if (from.w < 1 || from.h < 1 || to.w < 1 || to.h < 1)
		return b;
	if (from.w == to.w && from.h == to.h)
		return (X11Box){ b.x + to.x - from.x, b.y + to.y - from.y, b.w, b.h };
	b.w = clamp(project(b.w, from.w, to.w), 1, to.w);
	b.h = clamp(project(b.h, from.h, to.h), 1, to.h);
	b.x = to.x + clamp(project(b.x - from.x, from.w, to.w), 0, to.w - b.w);
	b.y = to.y + clamp(project(b.y - from.y, from.h, to.h), 0, to.h - b.h);
	return b;
}

static unsigned values(Display* d, Window w, const char* name, Atom type, unsigned long* items,
                       unsigned cap)
{
	Atom actual = None;
	int format = 0;
	unsigned long n = 0, left = 0;
	unsigned char* data = NULL;
	if (XGetWindowProperty(d, w, XInternAtom(d, name, False), 0, (long)cap, False, type, &actual,
	                       &format, &n, &left, &data) != Success ||
	    !data || actual != type || format != 32 || n > cap)
		n = 0;
	if (n)
		memcpy(items, data, n * sizeof(*items));
	XFree(data);
	return (unsigned)n;
}

bool x11_tag(Display* d, Window w, const uint8_t tag[16], bool add)
{
	const Atom property = XInternAtom(d, "_CONSOLE_RDP_RESIZE_V1", False);
	if (add)
	{
		XChangeProperty(d, w, property, XA_STRING, 8, PropModeReplace, tag, 16);
		return true;
	}
	Atom type = None;
	int format = 0;
	unsigned long n = 0, left = 0;
	unsigned char* data = NULL;
	const bool ok = XGetWindowProperty(d, w, property, 0, 4, False, XA_STRING, &type, &format, &n,
	                                   &left, &data) == Success &&
	                data && type == XA_STRING && format == 8 && n == 16 && !left &&
	                memcmp(data, tag, 16) == 0;
	XFree(data);
	return ok;
}

static X11Box intersect(X11Box a, X11Box b)
{
	const int x = a.x > b.x ? a.x : b.x;
	const int y = a.y > b.y ? a.y : b.y;
	const int r = a.x + a.w < b.x + b.w ? a.x + a.w : b.x + b.w;
	const int bottom = a.y + a.h < b.y + b.h ? a.y + a.h : b.y + b.h;
	if (r <= x || bottom <= y)
		return (X11Box){ 0 };
	return (X11Box){ x, y, r - x, bottom - y };
}

typedef struct
{
	unsigned count;
	unsigned long items[4 * 128];
} DesktopAreas;

static DesktopAreas areas(Display* d)
{
	DesktopAreas a = { 0 };
	a.count = values(d, DefaultRootWindow(d), "_NET_WORKAREA", XA_CARDINAL, a.items,
	                 sizeof(a.items) / sizeof(a.items[0])) /
	          4;
	return a;
}

static X11Box usable(Display* d, X11Box monitor, const DesktopAreas* a, unsigned long desktop)
{
	if (desktop >= a->count)
		desktop = 0;
	/* Muffin and Mutter can report monitor-specific panel reservations,
	 * including a panel which does not touch the edge of the X root. */
	char key[40];
	snprintf(key, sizeof(key), "_GTK_WORKAREAS_D%lu", desktop);
	if (XInternAtom(d, key, True) != None)
	{
		unsigned long work[CRDP_HEADS * 4];
		const unsigned n = values(d, DefaultRootWindow(d), key, XA_CARDINAL, work, CRDP_HEADS * 4);
		for (unsigned i = 0; i + 3 < n; i += 4)
		{
			if (work[i] > 32767 || work[i + 1] > 32767 || work[i + 2] > 32767 ||
			    work[i + 3] > 32767)
				continue;
			const X11Box cell = { (int)work[i], (int)work[i + 1], (int)work[i + 2],
				                  (int)work[i + 3] };
			const X11Box clip = intersect(monitor, cell);
			if (clip.w == cell.w && clip.h == cell.h && cell.w && cell.h)
				return cell;
		}
	}
	if (a->count)
	{
		const unsigned long* v = &a->items[4 * desktop];
		if (v[0] <= 65535 && v[1] <= 65535 && v[2] <= 65535 && v[3] <= 65535)
		{
			const X11Box work = { (int)v[0], (int)v[1], (int)v[2], (int)v[3] };
			const X11Box clipped = intersect(monitor, work);
			if (clipped.w && clipped.h)
				return clipped;
		}
	}
	return monitor;
}

/* Identify the running WM, regardless of the desktop shell or distribution.
 * The supporting window must point back to itself, per EWMH. */
static bool muffin(Display* d)
{
	Window wm = None, check = None;
	if (values(d, DefaultRootWindow(d), "_NET_SUPPORTING_WM_CHECK", XA_WINDOW, &wm, 1) != 1 ||
	    !wm || values(d, wm, "_NET_SUPPORTING_WM_CHECK", XA_WINDOW, &check, 1) != 1 || wm != check)
		return false;
	const Atom version = XInternAtom(d, "_MUFFIN_VERSION", True);
	const Atom utf8 = XInternAtom(d, "UTF8_STRING", True);
	if (!version || !utf8)
		return false;
	Atom type = None;
	int format = 0;
	unsigned long n = 0, left = 0;
	unsigned char* data = NULL;
	const bool found = XGetWindowProperty(d, wm, version, 0, 16, False, utf8, &type, &format, &n,
	                                      &left, &data) == Success &&
	                   type == utf8 && format == 8 && n > 0 && !left;
	XFree(data);
	return found;
}

/* Muffin publishes pairs of tiled/resizable bits in clockwise order from
 * the top. Only a fixed tiled edge anchors the window to the monitor.
 * A resizable edge may join another tile or be free. Ordinary single-axis
 * maximization fixes two opposite edges, never two adjacent ones. */
unsigned x11_muffin_tile(unsigned long flags, unsigned long constraints)
{
	if ((flags & (MAX_H | MAX_V | FULLSCREEN)) != MAX_V || constraints > 0xff)
		return 0;
	unsigned fixed = 0;
	for (unsigned i = 0; i < 4; i++, constraints >>= 2)
	{
		const unsigned pair = constraints & 3;
		if (!pair)
			return 0;
		if (pair == 1)
			fixed |= 1u << i;
	}
	switch (fixed)
	{
		case 3:
		case 6:
		case 9:
		case 12: /* corners */
		case 7:
		case 11:
		case 13:
		case 14: /* sides */
			return fixed << TILE_SHIFT;
		default:
			return 0;
	}
}

static void frame(Display* d, Window id, bool visible, int* left, int* top, int* horizontal,
                  int* vertical)
{
	unsigned long a[4] = { 0 };
	if (values(d, id, "_NET_FRAME_EXTENTS", XA_CARDINAL, a, 4) != 4 || a[0] > 4096 || a[1] > 4096 ||
	    a[2] > 4096 || a[3] > 4096)
		memset(a, 0, sizeof(a));
	/* Server decorations are outside the client. GTK shadows are inside it.
	 * Signed extents let the same conversion work in both directions. */
	int sign = 1;
	if (visible && !(a[0] | a[1] | a[2] | a[3]))
	{
		if (values(d, id, "_GTK_FRAME_EXTENTS", XA_CARDINAL, a, 4) == 4 && a[0] <= 4096 &&
		    a[1] <= 4096 && a[2] <= 4096 && a[3] <= 4096)
			sign = -1;
		else
			memset(a, 0, sizeof(a));
	}
	*left = sign * (int)a[0];
	*top = sign * (int)a[2];
	*horizontal = sign * (int)(a[0] + a[1]);
	*vertical = sign * (int)(a[2] + a[3]);
}

static unsigned long state(Display* d, Window id, bool native)
{
	Atom list[32];
	unsigned long flags = 0;
	const unsigned n = values(d, id, "_NET_WM_STATE", XA_ATOM, list, 32);
	for (unsigned bit = 0; bit < 4; bit++)
	{
		const Atom atom = XInternAtom(d, states[bit], False);
		for (unsigned i = 0; i < n; i++)
			if (list[i] == atom)
				flags |= 1ul << bit;
	}
	if (native)
	{
		flags |= MUFFIN_FRAME;
		unsigned long edges;
		if ((flags & MAX_V) && values(d, id, "_GTK_EDGE_CONSTRAINTS", XA_CARDINAL, &edges, 1) == 1)
			flags |= x11_muffin_tile(flags, edges);
	}
	return flags;
}

static bool geometry(Display* d, Window id, bool visible, X11Box* box)
{
	XWindowAttributes attr;
	Window unused = None;
	int x = 0, y = 0, left, top, h, v;
	if (!XGetWindowAttributes(d, id, &attr) || attr.override_redirect ||
	    !XTranslateCoordinates(d, id, DefaultRootWindow(d), 0, 0, &x, &y, &unused))
		return false;
	frame(d, id, visible, &left, &top, &h, &v);
	if (attr.width + h < 1 || attr.height + v < 1)
		return false;
	*box = (X11Box){ x - left, y - top, attr.width + h, attr.height + v };
	return true;
}

bool x11_windows_save(Display* d, const X11Layout* screen, X11Windows* windows,
                      const uint8_t tag[16])
{
	const Window root = DefaultRootWindow(d);
	Window list[CRDP_WINDOWS + 1];
	unsigned n = values(d, root, "_NET_CLIENT_LIST_STACKING", XA_WINDOW, list, CRDP_WINDOWS + 1);
	if (!n)
		n = values(d, root, "_NET_CLIENT_LIST", XA_WINDOW, list, CRDP_WINDOWS + 1);
	if (n > CRDP_WINDOWS)
		return false;
	const DesktopAreas a = areas(d);
	const bool native = muffin(d);
	windows->count = 0;
	values(d, root, "_NET_CURRENT_DESKTOP", XA_CARDINAL, &windows->desktop, 1);
	values(d, root, "_NET_ACTIVE_WINDOW", XA_WINDOW, &windows->focus, 1);
	for (unsigned i = 0; i < n; i++)
	{
		X11Placement p = { .id = list[i], .desktop = windows->desktop };
		Atom type = None;
		values(d, p.id, "_NET_WM_WINDOW_TYPE", XA_ATOM, &type, 1);
		if (type && type != XInternAtom(d, "_NET_WM_WINDOW_TYPE_NORMAL", False) &&
		    type != XInternAtom(d, "_NET_WM_WINDOW_TYPE_DIALOG", False) &&
		    type != XInternAtom(d, "_NET_WM_WINDOW_TYPE_UTILITY", False))
			continue;
		if (!geometry(d, p.id, native, &p.box))
			continue;
		values(d, p.id, "_NET_WM_DESKTOP", XA_CARDINAL, &p.desktop, 1);
		p.state = state(d, p.id, native);
		int64_t best = -1;
		for (unsigned h = 0; h < screen->count; h++)
		{
			const X11Box v = intersect(screen->heads[h].box, p.box);
			const int64_t size = (int64_t)v.w * v.h;
			if (size > best)
			{
				p.head = h;
				best = size;
			}
		}
		p.work = usable(d, screen->heads[p.head].box, &a, p.desktop);
		if (tag)
			x11_tag(d, p.id, tag, true);
		windows->items[windows->count++] = p;
	}
	return true;
}

static int64_t milliseconds(void)
{
	struct timespec ts = { 0 };
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* RandR completes before Muffin publishes panel reservations and applies
 * its tile constraints. Wait outside the X server grab. A client minimum
 * size can prevent a perfect fit, but must not veto the display mode. */
void x11_windows_settle(Display* d, const X11Layout* target, const X11Windows* before)
{
	if (!muffin(d))
	{
		usleep(65000);
		return;
	}
	X11Box frames[CRDP_WINDOWS] = { 0 };
	X11Box work[CRDP_HEADS] = { 0 };
	const int64_t start = milliseconds();
	int64_t changed = start;
	for (;;)
	{
		bool stable = true;
		const DesktopAreas a = areas(d);
		for (unsigned h = 0; h < target->count; h++)
		{
			const X11Box box = usable(d, target->heads[h].box, &a, before->desktop);
			if (memcmp(&box, &work[h], sizeof(box)))
				stable = false;
			work[h] = box;
		}
		for (unsigned i = 0; i < before->count; i++)
		{
			const X11Placement* p = &before->items[i];
			if (!(p->state & TILE_MASK) || (p->state & MINIMIZED) ||
			    (p->desktop != before->desktop && p->desktop != 0xfffffffful))
				continue;
			X11Box box;
			if (!geometry(d, p->id, true, &box))
				continue;
			if (memcmp(&box, &frames[i], sizeof(box)))
				stable = false;
			frames[i] = box;
			const X11Box area = work[p->head];
			const unsigned fixed = (p->state & TILE_MASK) >> TILE_SHIFT;
			if (((fixed & 1) && box.y != area.y) ||
			    ((fixed & 2) && box.x + box.w != area.x + area.w) ||
			    ((fixed & 4) && box.y + box.h != area.y + area.h) ||
			    ((fixed & 8) && box.x != area.x))
				stable = false;
		}
		const int64_t now = milliseconds();
		if (!stable)
			changed = now;
		if (now - start >= 350 || now - changed >= 48)
			return;
		usleep(12000);
	}
}

static void message(Display* d, Window id, const char* name, long a, long b, long c, long e, long f)
{
	XEvent event = { 0 };
	event.xclient.type = ClientMessage;
	event.xclient.window = id;
	event.xclient.message_type = XInternAtom(d, name, False);
	event.xclient.format = 32;
	event.xclient.data.l[0] = a;
	event.xclient.data.l[1] = b;
	event.xclient.data.l[2] = c;
	event.xclient.data.l[3] = e;
	event.xclient.data.l[4] = f;
	XSendEvent(d, DefaultRootWindow(d), False, SubstructureRedirectMask | SubstructureNotifyMask,
	           &event);
}

static const X11Placement* lookup(const X11Windows* windows, Window id)
{
	for (unsigned i = 0; i < windows->count; i++)
		if (windows->items[i].id == id)
			return &windows->items[i];
	return NULL;
}

static int dimension(int requested, int base, int min, int max, int inc)
{
	const int low = clamp(min, 1, 65535);
	int value = clamp(requested, low, clamp(max, low, 65535));
	if (inc > 1 && inc <= 65535 && base >= 0 && base <= value)
		value = clamp(base + ((value - base) / inc) * inc, low, 65535);
	return value;
}

static void move_window(Display* d, Window id, X11Box target, X11Box work, bool exact, bool visible)
{
	int left, top, h, v;
	frame(d, id, visible, &left, &top, &h, &v);
	long hintsMask = 0;
	XSizeHints s = { 0 };
	XGetWMNormalHints(d, id, &s, &hintsMask);
	const int minWidth = (s.flags & PMinSize) ? s.min_width : 1;
	const int minHeight = (s.flags & PMinSize) ? s.min_height : 1;
	const int width = dimension(target.w - h, (s.flags & PBaseSize) ? s.base_width : minWidth,
	                            minWidth, (s.flags & PMaxSize) ? s.max_width : 65535,
	                            (s.flags & PResizeInc) ? s.width_inc : 1);
	const int height = dimension(target.h - v, (s.flags & PBaseSize) ? s.base_height : minHeight,
	                             minHeight, (s.flags & PMaxSize) ? s.max_height : 65535,
	                             (s.flags & PResizeInc) ? s.height_inc : 1);
	if (!exact)
	{
		target.x = clamp(target.x, work.x, work.x + work.w - width - h);
		target.y = clamp(target.y, work.y, work.y + work.h - height - v);
		if (target.x < work.x)
			target.x = work.x;
		if (target.y < work.y)
			target.y = work.y;
	}
	message(d, id, "_NET_MOVERESIZE_WINDOW", StaticGravity | 0x0f00 | 0x2000, target.x + left,
	        target.y + top, width, height);
}

/* Muffin represents every snap, even a corner, as vertically maximized.
 * If the user detached one, restore its visible box as a floating window. */
static unsigned long restore_flags(const X11Placement* p)
{
	return (p->state & TILE_MASK) ? p->state & ~(unsigned long)MAX_V : p->state;
}

/* Respect the WM's placement contract. The first pass returns windows to
 * their workspaces and clears state flags the user changed while remote. */
void x11_windows_apply(Display* d, const X11Layout* target, const X11Windows* windows,
                       const X11Windows* current, const uint8_t tag[16], bool restore)
{
	const Window root = DefaultRootWindow(d);
	const DesktopAreas a = areas(d);
	const bool native = muffin(d);
	bool snapped[CRDP_WINDOWS] = { false };
	if (native)
	{
		/* Consult the live layout on every transition, including recovery.
		 * A user may have changed dividers, snapped a previously floating
		 * window, or opened a new tiled window since the original snapshot. */
		for (unsigned i = 0; i < current->count; i++)
			snapped[i] = (state(d, current->items[i].id, true) & TILE_MASK) != 0;
	}
	bool wait = false;
	if (restore)
	{
		for (unsigned i = 0; i < current->count; i++)
		{
			const X11Placement* prev = &current->items[i];
			const X11Placement* p = lookup(windows, prev->id);
			if (!p || !x11_tag(d, p->id, tag, false))
				continue;
			if (p->desktop != prev->desktop)
				message(d, p->id, "_NET_WM_DESKTOP", (long)p->desktop, 2, 0, 0, 0);
			if ((prev->state & MINIMIZED) && !(p->state & MINIMIZED))
				XMapWindow(d, p->id);
			if (snapped[i])
				continue;
			for (unsigned bit = 0; bit < 3; bit++)
			{
				if ((prev->state & ~restore_flags(p)) & (1ul << bit))
				{
					message(d, p->id, "_NET_WM_STATE", 0, (long)XInternAtom(d, states[bit], False),
					        0, 2, 0);
					wait = true;
				}
			}
		}
	}
	XSync(d, False);
	if (wait)
		usleep(40000);
	for (unsigned i = 0; i < current->count; i++)
	{
		const X11Placement* prev = &current->items[i];
		const X11Placement* p = lookup(windows, prev->id);
		const bool original = p && x11_tag(d, p->id, tag, false);
		if (!original)
			p = prev;
		const bool exact = original && restore;
		const unsigned long flags = exact ? restore_flags(p) : prev->state;
		if (snapped[i])
		{
			if (exact && (flags & MINIMIZED) && !(prev->state & MINIMIZED))
				XIconifyWindow(d, p->id, DefaultScreen(d));
			continue;
		}
		if (!exact && (p->state & TILE_MASK))
			p = prev;
		const bool visible = (p->state & MUFFIN_FRAME) != 0;
		const X11Box work = usable(d, target->heads[p->head].box, &a, p->desktop);
		const X11Box box = exact ? p->box : x11_window_map(p->box, p->work, work);
		X11Box actual;
		if (!geometry(d, p->id, visible, &actual))
			continue;
		if (!(flags & FULLSCREEN) && (flags & (MAX_H | MAX_V)) != (MAX_H | MAX_V) &&
		    memcmp(&box, &actual, sizeof(box)))
			move_window(d, p->id, box, work, exact, visible);
		if (!exact)
			continue;
		for (unsigned bit = 0; bit < 3; bit++)
			if ((flags & ~prev->state) & (1ul << bit))
				message(d, p->id, "_NET_WM_STATE", 1, (long)XInternAtom(d, states[bit], False), 0,
				        2, 0);
		if ((flags & MINIMIZED) && !(prev->state & MINIMIZED))
			XIconifyWindow(d, p->id, DefaultScreen(d));
	}
	if (restore)
	{
		Window sibling = None;
		const X11Placement* focus = NULL;
		for (unsigned i = 0; i < windows->count; i++)
		{
			const X11Placement* p = &windows->items[i];
			if (!lookup(current, p->id) || !x11_tag(d, p->id, tag, false))
				continue;
			if (sibling)
				message(d, p->id, "_NET_RESTACK_WINDOW", 2, (long)sibling, Above, 0, 0);
			sibling = p->id;
			if (p->id == windows->focus)
				focus = p;
		}
		if (windows->desktop != current->desktop)
			message(d, root, "_NET_CURRENT_DESKTOP", (long)windows->desktop, CurrentTime, 0, 0, 0);
		if (focus && !(focus->state & MINIMIZED))
			message(d, focus->id, "_NET_ACTIVE_WINDOW", 2, CurrentTime, 0, 0, 0);
	}
	XSync(d, False);
}

void x11_windows_forget(Display* d, const X11Windows* windows, const uint8_t tag[16])
{
	const Atom property = XInternAtom(d, "_CONSOLE_RDP_RESIZE_V1", False);
	for (unsigned i = 0; i < windows->count; i++)
		if (x11_tag(d, windows->items[i].id, tag, false))
			XDeleteProperty(d, windows->items[i].id, property);
	if (x11_tag(d, DefaultRootWindow(d), tag, false))
		XDeleteProperty(d, DefaultRootWindow(d), property);
}
