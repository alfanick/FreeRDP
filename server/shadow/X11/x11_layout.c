/* SPDX-License-Identifier: Apache-2.0 */
/* A display lease owns at most one local desktop. Record the previous and
 * requested configurations before the first RandR write, so a crash between
 * CRTC updates is recoverable without replaying stale monitor coordinates. */
#include "x11_layout.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#include <X11/Xatom.h>

#define STATE "console-rdp-x11.layout"
#define FORMAT 0x43524431u

typedef struct
{
	uint32_t format;
	uint8_t tag[16];
	unsigned selected;
	X11Layout original, applied, pending;
	X11Windows windows;
} Journal;

struct X11Lease
{
	int dir;
	int lock;
	Journal j;
};

static _Thread_local bool protocolError;
static _Thread_local const char* layoutError;

const char* x11_layout_error(void)
{
	return layoutError ? layoutError : "unknown error";
}

static bool fail(const char* message)
{
	layoutError = message;
	return false;
}

static int handle_error(Display* d, XErrorEvent* error)
{
	(void)d;
	/* Applications can close at any time, including between two EWMH calls. */
	if (error->error_code != BadWindow)
		protocolError = true;
	return 0;
}

static int largest(int a, int b)
{
	return a < b ? b : a;
}

static bool same_box(X11Box a, X11Box b)
{
	return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

static bool same_head(const X11Head* a, const X11Head* b)
{
	return a->output == b->output && a->crtc == b->crtc && a->rotation == b->rotation &&
	       a->mode == b->mode && a->identity == b->identity && same_box(a->box, b->box);
}

static bool same_layout(const X11Layout* a, const X11Layout* b)
{
	if (a->count != b->count || a->width != b->width || a->height != b->height ||
	    a->primary != b->primary)
		return false;
	for (unsigned i = 0; i < a->count; i++)
		if (!same_head(&a->heads[i], &b->heads[i]))
			return false;
	return true;
}

static bool owned_layout(const Journal* j, const X11Layout* now)
{
	const X11Layout* a = &j->applied;
	const X11Layout* b = &j->pending;
	const X11Layout* orig = &j->original;
	/* A partial layout is legitimate only if a modeset was in flight.
	 * Never overwrite a user's subsequent independent rearrangement. */
	if (same_layout(a, b))
		return same_layout(now, a) || same_layout(now, orig);
	if (a->count != now->count || a->primary != now->primary ||
	    (now->width != a->width && now->width != b->width && now->width != orig->width) ||
	    (now->height != a->height && now->height != b->height && now->height != orig->height))
		return false;
	for (unsigned i = 0; i < now->count; i++)
	{
		const X11Head* h = &now->heads[i];
		if (!same_head(h, &a->heads[i]) && !same_head(h, &b->heads[i]) &&
		    !same_head(h, &orig->heads[i]))
			return false;
	}
	return true;
}

/* Preserve the outer-edge alignment of a neighbouring head, including
 * lower right secondary panels. Normalize negative origins as a group. */
bool x11_layout_fit(X11Layout* layout, unsigned selected, int width, int height)
{
	if (layout->count > CRDP_HEADS || selected >= layout->count || width < 200 || width > 8192 ||
	    height < 200 || height > 8192 || (width & 1) || width * height > 16777216)
		return false;
	const X11Box before = layout->heads[selected].box;
	const int dx = width - before.w;
	const int dy = height - before.h;
	int left = 0, top = 0;
	for (unsigned i = 0; i < layout->count; i++)
	{
		X11Box* box = &layout->heads[i].box;
		if (i == selected)
		{
			box->w = width;
			box->h = height;
			continue;
		}
		if (box->x >= before.x + before.w ||
		    (box->x > before.x && box->x + box->w == before.x + before.w))
			box->x += dx;
		if (box->y >= before.y + before.h ||
		    (box->y > before.y && box->y + box->h == before.y + before.h))
			box->y += dy;
		if (box->x < left)
			left = box->x;
		if (box->y < top)
			top = box->y;
	}
	int w = 0, h = 0;
	for (unsigned i = 0; i < layout->count; i++)
	{
		X11Box* box = &layout->heads[i].box;
		box->x -= left;
		box->y -= top;
		w = largest(w, box->x + box->w);
		h = largest(h, box->y + box->h);
		for (unsigned k = 0; k < i; k++)
		{
			const X11Box b = layout->heads[k].box;
			if (b.x < box->x + box->w && b.y < box->y + box->h && b.x + b.w > box->x &&
			    b.y + b.h > box->y)
				return false;
		}
	}
	if (w > 32767 || h > 32767 || !layout->width || !layout->height)
		return false;
	layout->mmWidth = largest(1, (int)((int64_t)layout->mmWidth * w / layout->width));
	layout->mmHeight = largest(1, (int)((int64_t)layout->mmHeight * h / layout->height));
	layout->width = w;
	layout->height = h;
	return true;
}

static bool valid_layout(const X11Layout* l)
{
	if (l->width < 1 || l->width > 32767 || l->height < 1 || l->height > 32767 || l->mmWidth < 1 ||
	    l->mmWidth > 65535 || l->mmHeight < 1 || l->mmHeight > 65535 || !l->count ||
	    l->count > CRDP_HEADS)
		return false;
	for (unsigned i = 0; i < l->count; i++)
	{
		const X11Box b = l->heads[i].box;
		if (b.x < 0 || b.y < 0 || b.w < 1 || b.h < 1 || b.w > l->width || b.h > l->height ||
		    b.x > l->width - b.w || b.y > l->height - b.h)
			return false;
	}
	return true;
}

/* A connection-scoped root property associates the journal with exactly
 * this generation of the X server. Window properties guard XID reuse. */
static bool valid_journal(Display* d, const Journal* j)
{
	if (j->format != FORMAT || !valid_layout(&j->original) || !valid_layout(&j->applied) ||
	    !valid_layout(&j->pending) || j->selected >= j->original.count ||
	    j->applied.count != j->original.count || j->pending.count != j->original.count ||
	    j->windows.count > CRDP_WINDOWS || !x11_tag(d, DefaultRootWindow(d), j->tag, false))
		return false;
	for (unsigned i = 0; i < j->windows.count; i++)
	{
		const X11Placement* p = &j->windows.items[i];
		if (p->head >= j->original.count || p->work.w < 1 || p->work.h < 1 || p->work.w > 32767 ||
		    p->work.h > 32767 || p->work.x < 0 || p->work.x > 32767 || p->work.y < 0 ||
		    p->work.y > 32767 || p->box.x < -65535 || p->box.x > 65535 || p->box.y < -65535 ||
		    p->box.y > 65535 || p->box.w < 1 || p->box.w > 73727 || p->box.h < 1 ||
		    p->box.h > 73727)
			return false;
	}
	return true;
}

static bool private_file(int fd, bool directory)
{
	struct stat s;
	return fd >= 0 && fstat(fd, &s) == 0 && s.st_uid == geteuid() && !(s.st_mode & 0077) &&
	       (directory ? S_ISDIR(s.st_mode) : (S_ISREG(s.st_mode) && s.st_nlink == 1));
}

void x11_layout_close(X11Lease* lease)
{
	if (!lease)
		return;
	if (lease->lock >= 0)
		close(lease->lock);
	if (lease->dir >= 0)
		close(lease->dir);
	free(lease);
}

static int runtime_dir(void)
{
	const char* path = getenv("XDG_RUNTIME_DIR");
	if (!path || *path != '/')
		return -1;
	const int dir = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (dir >= 0 && !private_file(dir, true))
	{
		close(dir);
		return -1;
	}
	return dir;
}

static bool has_journal(void)
{
	const int dir = runtime_dir();
	if (dir < 0)
		return false;
	struct stat s;
	const bool exists = fstatat(dir, STATE, &s, AT_SYMLINK_NOFOLLOW) == 0 || errno != ENOENT;
	close(dir);
	return exists;
}

static X11Lease* claim(bool recover)
{
	X11Lease* lease = calloc(1, sizeof(*lease));
	if (!lease)
		return NULL;
	lease->dir = runtime_dir();
	lease->lock = -1;
	if (lease->dir < 0)
		goto fail;
	lease->lock = openat(lease->dir, STATE ".lock",
	                     O_RDWR | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW | O_CREAT, 0600);
	if (!private_file(lease->lock, false) || flock(lease->lock, LOCK_EX | LOCK_NB))
		goto fail;
	const int state = openat(lease->dir, STATE, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
	if (state < 0)
	{
		if (!recover && errno == ENOENT)
			return lease;
		goto fail;
	}
	struct stat s;
	const bool ok = recover && private_file(state, false) && fstat(state, &s) == 0 &&
	                s.st_size == (off_t)sizeof(lease->j) &&
	                read(state, &lease->j, sizeof(lease->j)) == (ssize_t)sizeof(lease->j);
	close(state);
	if (ok)
		return lease;
fail:
	x11_layout_close(lease);
	return NULL;
}

static bool save(X11Lease* lease)
{
	const int dir = lease->dir;
	(void)unlinkat(dir, STATE ".tmp", 0);
	const int fd =
	    openat(dir, STATE ".tmp", O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0)
		return false;
	const bool ok =
	    write(fd, &lease->j, sizeof(lease->j)) == (ssize_t)sizeof(lease->j) && fsync(fd) == 0;
	if (close(fd) || !ok || renameat(dir, STATE ".tmp", dir, STATE))
	{
		(void)unlinkat(dir, STATE ".tmp", 0);
		return false;
	}
	return fsync(dir) == 0;
}

static uint64_t identify(Display* d, RROutput output, const XRROutputInfo* info)
{
	uint64_t h = UINT64_C(14695981039346656037);
	for (int i = 0; i < info->nameLen; i++)
		h = (h ^ (unsigned char)info->name[i]) * UINT64_C(1099511628211);
	unsigned char* data = NULL;
	unsigned long n = 0, left = 0;
	Atom type = None;
	int format = 0;
	const Atom edid = XInternAtom(d, "EDID", True);
	if (edid &&
	    XRRGetOutputProperty(d, output, edid, 0, 1024, False, False, AnyPropertyType, &type,
	                         &format, &n, &left, &data) == Success &&
	    data && format == 8)
	{
		for (unsigned long i = 0; i < n; i++)
			h = (h ^ data[i]) * UINT64_C(1099511628211);
	}
	XFree(data);
	return h;
}

static bool plain_transform(Display* d, RRCrtc id)
{
	/* Leave pre-existing scaling or perspective transforms intact. Without a
	 * one-to-one mapping they cannot back an exact-size capture. */
	XRRCrtcTransformAttributes* attrs = NULL;
	if (!XRRGetCrtcTransform(d, id, &attrs) || !attrs)
		return false;
	const XTransform identity = { .matrix = { { 65536, 0, 0 }, { 0, 65536, 0 }, { 0, 0, 65536 } } };
	const bool ok = !memcmp(&attrs->currentTransform, &identity, sizeof(identity)) &&
	                !memcmp(&attrs->pendingTransform, &identity, sizeof(identity));
	XFree(attrs);
	return ok;
}

static bool read_layout(Display* d, X11Layout* layout)
{
	const Window root = DefaultRootWindow(d);
	int major = 0, minor = 0;
	XWindowAttributes attr;
	if (!XRRQueryVersion(d, &major, &minor) || major < 1 || (major == 1 && minor < 3) ||
	    !XGetWindowAttributes(d, root, &attr))
		return false;
	XRRScreenResources* rr = XRRGetScreenResourcesCurrent(d, root);
	if (!rr)
		return false;
	*layout = (X11Layout){ .width = attr.width,
		                   .height = attr.height,
		                   .mmWidth = DisplayWidthMM(d, DefaultScreen(d)),
		                   .mmHeight = DisplayHeightMM(d, DefaultScreen(d)),
		                   .primary = XRRGetOutputPrimary(d, root) };
	bool ok = true;
	for (int i = 0; ok && i < rr->noutput; i++)
	{
		const RROutput output = rr->outputs[i];
		XRROutputInfo* info = XRRGetOutputInfo(d, rr, output);
		if (!info)
		{
			ok = false;
			break;
		}
		if (info->crtc)
		{
			XRRCrtcInfo* c = XRRGetCrtcInfo(d, rr, info->crtc);
			ok = layout->count < CRDP_HEADS && c && c->noutput == 1 && c->mode &&
			     plain_transform(d, info->crtc);
			if (ok)
			{
				const X11Head value = { .box = { c->x, c->y, (int)c->width, (int)c->height },
					                    .output = output,
					                    .crtc = info->crtc,
					                    .mode = c->mode,
					                    .rotation = c->rotation,
					                    .identity = identify(d, output, info) };
				layout->heads[layout->count++] = value;
			}
			if (c)
				XRRFreeCrtcInfo(c);
		}
		XRRFreeOutputInfo(info);
	}
	XRRFreeScreenResources(rr);
	return ok && valid_layout(layout);
}

bool x11_layout_matches(Display* d, const X11Lease* lease)
{
	X11Layout actual = { 0 };
	XErrorHandler prev = XSetErrorHandler(handle_error);
	const bool ok = lease && read_layout(d, &actual) && same_layout(&lease->j.applied, &actual) &&
	                x11_tag(d, DefaultRootWindow(d), lease->j.tag, false);
	XSetErrorHandler(prev);
	return ok;
}

static unsigned rate(const XRRModeInfo* mode)
{
	if (!mode || !mode->hTotal || !mode->vTotal)
		return 0;
	return (unsigned)(((uint64_t)mode->dotClock * 1000) / mode->hTotal / mode->vTotal);
}

static XRRModeInfo* find_mode(const XRRScreenResources* rr, RRMode id)
{
	for (int i = 0; i < rr->nmode; i++)
		if (rr->modes[i].id == id)
			return &rr->modes[i];
	return NULL;
}

static void mode_prefix(const Journal* j, char name[64])
{
	uint64_t nonce;
	memcpy(&nonce, j->tag, sizeof(nonce));
	snprintf(name, 64, "console-rdp-%016" PRIx64 "-", nonce);
}

/* RandR applies rotation after timing generation. CVT requires a whole
 * number of eight-pixel cells on the physical horizontal scan line. */
bool x11_layout_align(Rotation rotation, int* width, int* height)
{
	int* scan = (rotation & (RR_Rotate_90 | RR_Rotate_270)) ? height : width;
	if (*scan < 320 || *scan % 8 == 0)
		return false;
	*scan -= *scan % 8;
	return true;
}

/* CVT reduced blanking at 60 Hz. The remote peer never supplies timing
 * data. Keep the pixel clock and active scan area within an advertised
 * mode and let RandR and the driver independently validate the result. */
static RRMode temporary_mode(Display* d, const Journal* j, int w, int h, const XRROutputInfo* info,
                             const XRRScreenResources* rr)
{
	if (w < 320 || h < 200 || w % 8)
		return None;
	char prefix[64], name[96];
	mode_prefix(j, prefix);
	const int len = snprintf(name, sizeof(name), "%s%dx%d", prefix, w, h);
	const int vsync = w * 3 == h * 4                        ? 4
	                  : w * 9 == h * 16                     ? 5
	                  : w * 10 == h * 16                    ? 6
	                  : (w * 4 == h * 5 || w * 9 == h * 15) ? 7
	                                                        : 10;
	const int blank = largest(vsync + 9, (h * 460 * 60) / (1000000 - 460 * 60) + 1);
	const unsigned long clock = (unsigned long)(((uint64_t)(w + 160) * (uint64_t)h * 60 * 1000000 /
	                                             (1000000 - 460 * 60) / 250000) *
	                                            250000);
	bool safe = false;
	for (int i = 0; i < info->nmode; i++)
	{
		const XRRModeInfo* m = find_mode(rr, info->modes[i]);
		if (m && m->width >= (unsigned)w && m->height >= (unsigned)h && m->dotClock >= clock)
			safe = true;
	}
	if (!safe || !clock)
		return None;
	XRRModeInfo mode = { .name = name,
		                 .nameLength = (unsigned)len,
		                 .width = (unsigned)w,
		                 .height = (unsigned)h,
		                 .hSyncStart = (unsigned)w + 48,
		                 .hSyncEnd = (unsigned)w + 80,
		                 .hTotal = (unsigned)w + 160,
		                 .vSyncStart = (unsigned)h + 3,
		                 .vSyncEnd = (unsigned)(h + 3 + vsync),
		                 .vTotal = (unsigned)(h + blank),
		                 .dotClock = clock,
		                 .modeFlags = RR_HSyncPositive | RR_VSyncNegative };
	protocolError = false;
	const RRMode id = XRRCreateMode(d, DefaultRootWindow(d), &mode);
	if (!id)
		return None;
	XRRAddOutputMode(d, j->original.heads[j->selected].output, id);
	XSync(d, False);
	if (protocolError)
	{
		XRRDestroyMode(d, id);
		return None;
	}
	return id;
}

static RRMode choose_mode(Display* d, const Journal* j, int width, int height, Rotation* rotate)
{
	const X11Head* head = &j->original.heads[j->selected];
	*rotate = head->rotation;
	if (head->box.w == width && head->box.h == height)
		return head->mode;
	XRRScreenResources* rr = XRRGetScreenResourcesCurrent(d, DefaultRootWindow(d));
	if (!rr)
		return None;
	XRROutputInfo* info = XRRGetOutputInfo(d, rr, head->output);
	RRMode id = None;
	if (info)
	{
		const bool swapped = (head->rotation & (RR_Rotate_90 | RR_Rotate_270)) != 0;
		int w = swapped ? height : width;
		int h = swapped ? width : height;
		const unsigned refresh = rate(find_mode(rr, head->mode));
		unsigned best = UINT_MAX;
		for (int i = 0; i < info->nmode; i++)
		{
			const XRRModeInfo* m = find_mode(rr, info->modes[i]);
			if (!m || m->width != (unsigned)w || m->height != (unsigned)h ||
			    m->modeFlags & (RR_Interlace | RR_DoubleScan))
				continue;
			const unsigned r = rate(m);
			const unsigned delta = r > refresh ? r - refresh : refresh - r;
			if (delta < best)
			{
				best = delta;
				id = m->id;
			}
		}
		if (!id && !swapped && h > w && head->box.w > head->box.h)
		{
			XRRCrtcInfo* crtc = XRRGetCrtcInfo(d, rr, head->crtc);
			if (crtc && crtc->rotations & RR_Rotate_90)
			{
				w = height;
				h = width;
				*rotate = RR_Rotate_90;
				/* Rotation of the iPad can reuse the current landscape
				 * timing, including our own temporary mode. */
				for (int i = 0; i < info->nmode; i++)
				{
					const XRRModeInfo* m = find_mode(rr, info->modes[i]);
					if (m && m->width == (unsigned)w && m->height == (unsigned)h &&
					    !(m->modeFlags & (RR_Interlace | RR_DoubleScan)))
					{
						id = m->id;
						break;
					}
				}
			}
			if (crtc)
				XRRFreeCrtcInfo(crtc);
		}
		if (!id)
			id = temporary_mode(d, j, w, h, info, rr);
		XRRFreeOutputInfo(info);
	}
	XRRFreeScreenResources(rr);
	return id;
}

static void release_modes(Display* d, const Journal* j, RRMode keep)
{
	char prefix[64];
	mode_prefix(j, prefix);
	XRRScreenResources* rr = XRRGetScreenResourcesCurrent(d, DefaultRootWindow(d));
	if (!rr)
		return;
	const RROutput output = j->original.heads[j->selected].output;
	XRROutputInfo* info = XRRGetOutputInfo(d, rr, output);
	if (info)
	{
		for (int k = 0; k < rr->nmode; k++)
		{
			const XRRModeInfo* mode = &rr->modes[k];
			if (mode->id == keep || mode->nameLength < strlen(prefix) ||
			    memcmp(mode->name, prefix, strlen(prefix)))
				continue;
			for (int i = 0; i < info->nmode; i++)
				if (info->modes[i] == mode->id)
					XRRDeleteOutputMode(d, output, mode->id);
			XRRDestroyMode(d, mode->id);
		}
		XRRFreeOutputInfo(info);
	}
	XRRFreeScreenResources(rr);
	XSync(d, False);
}

static bool set_size(Display* d, int width, int height, int mmWidth, int mmHeight)
{
	XRRSetScreenSize(d, DefaultRootWindow(d), width, height, mmWidth, mmHeight);
	XSync(d, False);
	return !protocolError;
}

static bool apply_layout(Display* d, const X11Layout* now, const X11Layout* next,
                         const uint8_t tag[16])
{
	if (same_layout(now, next))
		return true;
	const Window root = DefaultRootWindow(d);
	int minWidth, minHeight, maxWidth, maxHeight;
	if (!XRRGetScreenSizeRange(d, root, &minWidth, &minHeight, &maxWidth, &maxHeight) ||
	    next->width < minWidth || next->width > maxWidth || next->height < minHeight ||
	    next->height > maxHeight)
		return false;

	/* Keep all heads enabled throughout. Grow the root before moving a
	 * CRTC and shrink after the last one. No sleep while the server is grabbed. */
	XGrabServer(d);
	protocolError = false;
	X11Layout checked = { 0 };
	bool ok =
	    x11_tag(d, root, tag, false) && read_layout(d, &checked) && same_layout(now, &checked);
	const int w = largest(now->width, next->width);
	const int h = largest(now->height, next->height);
	if (ok && (w != now->width || h != now->height))
		ok = set_size(d, w, h, next->mmWidth, next->mmHeight);
	for (unsigned i = 0; ok && i < next->count; i++)
	{
		const X11Head* head = &next->heads[i];
		if (same_head(&now->heads[i], head))
			continue;
		XRRScreenResources* rr = XRRGetScreenResourcesCurrent(d, root);
		if (!rr)
		{
			ok = false;
			break;
		}
		RROutput output = head->output;
		ok = XRRSetCrtcConfig(d, rr, head->crtc, CurrentTime, head->box.x, head->box.y, head->mode,
		                      head->rotation, &output, 1) == Success;
		XRRFreeScreenResources(rr);
	}
	if (ok && (w != next->width || h != next->height))
		ok = set_size(d, next->width, next->height, next->mmWidth, next->mmHeight);
	XUngrabServer(d);
	XSync(d, False);
	/* Both callers verify the final geometry after settlement. A desktop
	 * agent can undo a successful write as soon as we release the grab. */
	return ok && !protocolError;
}

static bool begin(Display* d, X11Lease** out, X11Box selected)
{
	X11Lease* lease = claim(false);
	if (!lease)
		return false;
	Journal* j = &lease->j;
	j->format = FORMAT;
	if (getrandom(j->tag, sizeof(j->tag), 0) != (ssize_t)sizeof(j->tag) ||
	    !read_layout(d, &j->original))
		goto fail;
	j->selected = j->original.count;
	for (unsigned i = 0; i < j->original.count; i++)
	{
		if (same_box(selected, j->original.heads[i].box))
		{
			if (j->selected < j->original.count)
				goto fail;
			j->selected = i;
		}
	}
	if (j->selected == j->original.count)
		goto fail;
	j->applied = j->pending = j->original;
	x11_tag(d, DefaultRootWindow(d), j->tag, true);
	if (!x11_windows_save(d, &j->original, &j->windows, j->tag) || !valid_journal(d, j) ||
	    !save(lease))
	{
		x11_windows_forget(d, &j->windows, j->tag);
		goto fail;
	}
	*out = lease;
	return true;
fail:
	x11_layout_close(lease);
	return false;
}

/* A desktop display manager may put its saved configuration back just
 * after the first mode change. Require two consistent reads, outside the
 * server grab. A different monitor, mode, transform or missing ownership
 * tag is never a reason to write a new configuration. */
typedef enum
{
	LAYOUT_READY,
	LAYOUT_REVERTED,
	LAYOUT_CHANGED
} LayoutResult;

static LayoutResult settled_layout(Display* d, const Journal* j)
{
	unsigned ready = 0, reverted = 0;
	for (unsigned attempt = 0; attempt < 6; attempt++)
	{
		if (attempt)
			usleep(40000);
		if (!x11_tag(d, DefaultRootWindow(d), j->tag, false))
			return LAYOUT_CHANGED;
		X11Layout actual = { 0 };
		if (!read_layout(d, &actual))
		{
			ready = reverted = 0;
			continue;
		}
		if (same_layout(&actual, &j->pending))
		{
			if (++ready == 2)
				return LAYOUT_READY;
			reverted = 0;
		}
		else if (same_layout(&actual, &j->original))
		{
			if (++reverted == 2)
				return LAYOUT_REVERTED;
			ready = 0;
		}
		else
			return LAYOUT_CHANGED;
	}
	return LAYOUT_CHANGED;
}

static bool resize(Display* d, X11Lease** out, X11Box selected, int width, int height,
                   X11Box* result)
{
	if (!*out && !begin(d, out, selected))
		return fail("unable to snapshot this XRandR layout");
	X11Lease* lease = *out;
	Journal* j = &lease->j;
	if (!x11_layout_matches(d, lease))
		return fail("active display identity changed");
	X11Layout next = j->original;
	if (!x11_layout_fit(&next, j->selected, width, height))
		return fail("requested dimensions do not fit monitor topology");
	X11Head* target = &next.heads[j->selected];
	if (same_layout(&next, &j->applied))
	{
		*result = target->box;
		return true;
	}
	X11Windows current = { 0 };
	if (!x11_windows_save(d, &j->applied, &current, NULL))
		return fail("unable to snapshot window layout");
	target->mode = choose_mode(d, j, width, height, &target->rotation);
	if (!target->mode)
	{
		/* Only align after checking advertised modes. Rebuild all head
		 * positions from the original geometry to avoid cumulative drift. */
		if (!x11_layout_align(target->rotation, &width, &height))
			return fail("no supported timing for this size");
		next = j->original;
		if (!x11_layout_fit(&next, j->selected, width, height))
			return fail("aligned dimensions do not fit monitor topology");
		target->mode = choose_mode(d, j, width, height, &target->rotation);
	}
	if (!target->mode)
		return fail("no supported timing for this size");
	if (same_layout(&next, &j->applied))
	{
		*result = target->box;
		return true;
	}
	j->pending = next;
	if (!save(lease))
		return fail("cannot update recovery journal");
	const bool original = same_layout(&j->applied, &j->original);
	for (unsigned attempt = 0;; attempt++)
	{
		if (!apply_layout(d, &j->applied, &next, j->tag))
			return fail("RandR refused the output configuration");
		j->applied = next;
		/* Close the partial-layout recovery window before waiting on the WM. */
		if (!save(lease))
			return fail("cannot record applied display configuration");
		x11_windows_settle(d, &next, &current);
		const LayoutResult state = settled_layout(d, j);
		if (state == LAYOUT_READY)
			break;
		if (state != LAYOUT_REVERTED || !original)
			return fail("monitor layout or ownership changed during resize");
		if (attempt >= 2)
			return fail("desktop repeatedly restored the original monitor configuration");
		/* Only replay this exact, already accepted request. Retain the
		 * original windows and temporary mode. apply_layout rechecks both
		 * ownership and full source geometry while holding XGrabServer. */
		fprintf(stderr, "Console RDP: desktop reverted %dx%d during startup, retrying (%u/2)\n",
		        width, height, attempt + 1);
		usleep((attempt + 1) * 80000);
		X11Layout recheck = { 0 };
		if (!read_layout(d, &recheck) || !same_layout(&recheck, &j->original) ||
		    !x11_tag(d, DefaultRootWindow(d), j->tag, false))
			return fail("monitor layout changed before resize retry");
		j->applied = j->original;
		if (!save(lease))
			return fail("cannot journal display retry");
	}
	release_modes(d, j, target->mode);
	x11_windows_apply(d, &next, &j->windows, &current, j->tag, false);
	*result = target->box;
	return true;
}

bool x11_layout_resize(Display* d, X11Lease** lease, X11Box selected, int width, int height,
                       X11Box* result)
{
	XErrorHandler prev = XSetErrorHandler(handle_error);
	const bool ok = resize(d, lease, selected, width, height, result);
	XSync(d, False);
	XSetErrorHandler(prev);
	return ok;
}

static bool restore(Display* d, X11Lease** out, X11Box* result)
{
	if (!*out)
	{
		if (!has_journal())
			return true;
		*out = claim(true);
		if (!*out)
			return fail("unable to claim existing recovery journal");
	}
	X11Lease* lease = *out;
	Journal* j = &lease->j;
	X11Layout now = { 0 };
	if (!valid_journal(d, j) || !read_layout(d, &now) || !owned_layout(j, &now))
		return fail("display identity changed or journal is stale");
	if (same_layout(&j->applied, &j->pending) && !same_layout(&now, &j->original))
	{
		j->pending = j->original;
		/* Restore even if the runtime directory just filled up. */
		(void)save(lease);
	}
	X11Windows current = { 0 };
	if (!x11_windows_save(d, &now, &current, NULL) || !apply_layout(d, &now, &j->original, j->tag))
		return fail("unable to restore original output configuration");
	x11_windows_settle(d, &j->original, &current);
	X11Layout actual = { 0 };
	if (!read_layout(d, &actual) || !same_layout(&actual, &j->original))
		return fail("window manager changed restored geometry");
	x11_windows_apply(d, &j->original, &j->windows, &current, j->tag, true);
	release_modes(d, j, None);
	if (unlinkat(lease->dir, STATE, 0))
		return fail("unable to remove recovery journal");
	x11_windows_forget(d, &j->windows, j->tag);
	*result = j->original.heads[j->selected].box;
	x11_layout_close(*out);
	*out = NULL;
	return true;
}

bool x11_layout_restore(Display* d, X11Lease** lease, X11Box* result)
{
	XErrorHandler prev = XSetErrorHandler(handle_error);
	const bool ok = restore(d, lease, result);
	XSync(d, False);
	XSetErrorHandler(prev);
	return ok;
}

bool x11_layout_recover(void)
{
	if (!has_journal())
		return true;
	if (!getenv("DISPLAY"))
		return false;
	Display* d = XOpenDisplay(NULL);
	if (!d)
		return false;
	X11Lease* lease = NULL;
	X11Box result = { 0 };
	const bool ok = x11_layout_restore(d, &lease, &result);
	x11_layout_close(lease);
	XCloseDisplay(d);
	return ok;
}
