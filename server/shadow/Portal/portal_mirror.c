/* SPDX-License-Identifier: Apache-2.0 */
/* Local fullscreen copy. Only virtual monitor pixels ever enter this
 * renderer. A synchronized subsurface lets the compositor scale the image,
 * avoiding readback of any other surface or a second encode/decode pass. */
#include <freerdp/config.h>
#include <freerdp/codec/color.h>
#include <sys/mman.h>
#include <unistd.h>
#include <poll.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-client.h>
#include <winpr/sysinfo.h>
#include "portal_mirror.h"
#include "viewporter-client-protocol.h"
#include "xdg-shell-client-protocol.h"

typedef struct
{
	struct wl_buffer* buffer;
	BYTE* data;
	size_t size;
	BOOL busy;
} MirrorBuffer;

struct portal_mirror
{
	struct wl_registry* registry;
	struct wl_display* display;
	struct wl_output* target;
	struct wl_shm* shm;
	struct wl_compositor* compositor;
	struct wl_subcompositor* subcompositor;
	struct wp_viewporter* viewporter;
	struct xdg_wm_base* wm;
	struct wl_surface *base, *picture;
	struct wl_subsurface* sub;
	struct wp_viewport *background, *image;
	struct xdg_surface* shell;
	struct xdg_toplevel* top;
	struct wl_seat* seat;
	struct wl_pointer* pointer;
	BOOL initialConfigure, fullscreen, configured, entered, closed, localPointer, pending;
	INT32 viewWidth, viewHeight;
	UINT32 width, height;
	MirrorBuffer black;
	MirrorBuffer buffers[2];
};

static void released(void* data, struct wl_buffer* b)
{
	(void)b;
	((MirrorBuffer*)data)->busy = FALSE;
}

static const struct wl_buffer_listener buffer_listener = { .release = released };

static void free_buffer(MirrorBuffer* buf)
{
	if (buf->buffer)
		wl_buffer_destroy(buf->buffer);
	if (buf->data && buf->data != MAP_FAILED)
		munmap(buf->data, buf->size);
	*buf = (MirrorBuffer){ 0 };
}

static BOOL allocate(PortalMirror* m, MirrorBuffer* buf, UINT32 width, UINT32 height)
{
	if (!width || !height || width > 8192 || height > 8192 || width * height > 16777216)
		return FALSE;
	buf->size = 4ull * width * height;
	const int fd = memfd_create("console-rdp-mirror", MFD_CLOEXEC);
	if (fd < 0)
		return FALSE;
	struct wl_shm_pool* pool = nullptr;
	if (ftruncate(fd, (off_t)buf->size) == 0)
	{
		buf->data = mmap(nullptr, buf->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (buf->data != MAP_FAILED)
			pool = wl_shm_create_pool(m->shm, fd, (int32_t)buf->size);
	}
	close(fd);
	if (!pool)
		return FALSE;
	buf->buffer = wl_shm_pool_create_buffer(pool, 0, (int32_t)width, (int32_t)height,
	                                        (int32_t)(4 * width), WL_SHM_FORMAT_XRGB8888);
	wl_shm_pool_destroy(pool);
	return buf->buffer && wl_buffer_add_listener(buf->buffer, &buffer_listener, buf) == 0;
}

static void pointer_enter(void* data, struct wl_pointer* pointer, uint32_t serial,
                          struct wl_surface* surface, wl_fixed_t x, wl_fixed_t y)
{
	PortalMirror* m = data;
	(void)x;
	(void)y;
	m->localPointer = surface == m->base || surface == m->picture;
	if (m->localPointer)
		wl_pointer_set_cursor(pointer, serial, nullptr, 0, 0);
}
static void pointer_leave(void* data, struct wl_pointer* p, uint32_t serial, struct wl_surface* s)
{
	(void)p;
	(void)serial;
	(void)s;
	((PortalMirror*)data)->localPointer = FALSE;
}
static void pointer_button(void* data, struct wl_pointer* p, uint32_t serial, uint32_t time,
                           uint32_t button, uint32_t state)
{
	(void)p;
	(void)serial;
	(void)time;
	(void)button;
	PortalMirror* m = data;
	if (m->localPointer && state == WL_POINTER_BUTTON_STATE_PRESSED)
		m->closed = TRUE;
}
static void pointer_motion(void* data, struct wl_pointer* p, uint32_t time, wl_fixed_t x,
                           wl_fixed_t y)
{
	(void)data;
	(void)p;
	(void)time;
	(void)x;
	(void)y;
}
static void pointer_axis(void* data, struct wl_pointer* p, uint32_t time, uint32_t axis,
                         wl_fixed_t value)
{
	(void)data;
	(void)p;
	(void)time;
	(void)axis;
	(void)value;
}
static const struct wl_pointer_listener pointer_listener = { .enter = pointer_enter,
	                                                         .leave = pointer_leave,
	                                                         .motion = pointer_motion,
	                                                         .button = pointer_button,
	                                                         .axis = pointer_axis };
static void seat_capabilities(void* data, struct wl_seat* seat, uint32_t caps)
{
	PortalMirror* m = data;
	if (!m->pointer && (caps & WL_SEAT_CAPABILITY_POINTER))
	{
		m->pointer = wl_seat_get_pointer(seat);
		if (m->pointer)
			wl_pointer_add_listener(m->pointer, &pointer_listener, m);
	}
}
static const struct wl_seat_listener seat_listener = { .capabilities = seat_capabilities };

static void on_global(void* data, struct wl_registry* reg, uint32_t id, const char* name,
                      uint32_t version)
{
	PortalMirror* m = data;
	(void)version;
	if (!m->wm && !strcmp(name, xdg_wm_base_interface.name))
		m->wm = wl_registry_bind(reg, id, &xdg_wm_base_interface, 1);
	else if (!m->viewporter && !strcmp(name, wp_viewporter_interface.name))
		m->viewporter = wl_registry_bind(reg, id, &wp_viewporter_interface, 1);
	else if (!m->shm && !strcmp(name, wl_shm_interface.name))
		m->shm = wl_registry_bind(reg, id, &wl_shm_interface, 1);
	else if (!m->compositor && !strcmp(name, wl_compositor_interface.name))
		m->compositor = wl_registry_bind(reg, id, &wl_compositor_interface, 1);
	else if (!m->subcompositor && !strcmp(name, wl_subcompositor_interface.name))
		m->subcompositor = wl_registry_bind(reg, id, &wl_subcompositor_interface, 1);
	else if (!m->seat && !strcmp(name, wl_seat_interface.name))
	{
		m->seat = wl_registry_bind(reg, id, &wl_seat_interface, 1);
		if (m->seat)
			wl_seat_add_listener(m->seat, &seat_listener, m);
	}
}
static void removed(void* data, struct wl_registry* reg, uint32_t id)
{
	(void)data;
	(void)reg;
	(void)id;
}
static const struct wl_registry_listener global_listener = { .global = on_global,
	                                                         .global_remove = removed };

static void enter(void* data, struct wl_surface* s, struct wl_output* output)
{
	(void)s;
	PortalMirror* m = data;
	if (output != m->target)
		m->closed = TRUE;
	else
		m->entered = TRUE;
}
static void leave(void* data, struct wl_surface* s, struct wl_output* output)
{
	(void)s;
	PortalMirror* m = data;
	/* Mutter temporarily detaches even the unchanged physical output during
	 * virtual mode changes. Only an enter on this same object may restore it. */
	if (output == m->target)
		m->entered = FALSE;
	else
		m->closed = TRUE;
}
static const struct wl_surface_listener surface_listener = { .enter = enter, .leave = leave };

static void ping(void* data, struct xdg_wm_base* base, uint32_t serial)
{
	(void)data;
	xdg_wm_base_pong(base, serial);
}
static const struct xdg_wm_base_listener wm_listener = { .ping = ping };

static void top_configure(void* data, struct xdg_toplevel* top, int32_t w, int32_t h,
                          struct wl_array* states)
{
	(void)top;
	PortalMirror* m = data;
	uint32_t* state = nullptr;
	m->fullscreen = FALSE;
	wl_array_for_each(state, states)
	{
		if (*state == XDG_TOPLEVEL_STATE_FULLSCREEN)
			m->fullscreen = TRUE;
	}
	if (m->configured && !m->fullscreen)
		m->closed = TRUE;
	if (w > 0 && h > 0)
	{
		m->viewWidth = w;
		m->viewHeight = h;
	}
}
static void top_close(void* data, struct xdg_toplevel* top)
{
	(void)top;
	((PortalMirror*)data)->closed = TRUE;
}
static const struct xdg_toplevel_listener top_listener = { .configure = top_configure,
	                                                       .close = top_close };

static void shell_configure(void* data, struct xdg_surface* surface, uint32_t serial)
{
	PortalMirror* m = data;
	xdg_surface_ack_configure(surface, serial);
	m->initialConfigure = TRUE;
	if (m->fullscreen)
		m->configured = TRUE;
}
static const struct xdg_surface_listener shell_listener = { .configure = shell_configure };

static BOOL allocate_picture(PortalMirror* m, UINT32 width, UINT32 height)
{
	if (!m || m->closed || !width || !height || !m->configured)
		return FALSE;
	m->width = width;
	m->height = height;
	const INT32 w = MIN(m->viewWidth, (INT32)((INT64)m->viewHeight * width / height));
	const INT32 h = MIN(m->viewHeight, (INT32)((INT64)m->viewWidth * height / width));
	if (w < 1 || h < 1)
		return FALSE;
	wp_viewport_set_destination(m->image, w, h);
	wl_subsurface_set_position(m->sub, (m->viewWidth - w) / 2, (m->viewHeight - h) / 2);
	for (size_t i = 0; i < ARRAYSIZE(m->buffers); i++)
	{
		free_buffer(&m->buffers[i]);
		if (!allocate(m, &m->buffers[i], width, height))
			return FALSE;
	}
	return TRUE;
}

static BOOL wait_for(PortalMirror* m, PortalSession* physical, const BOOL* flag)
{
	const UINT64 end = GetTickCount64() + 1200;
	while (!*flag && !m->closed && GetTickCount64() < end)
	{
		if (!portal_session_dispatch(physical, FALSE) || portal_session_locked(physical))
			return FALSE;
		if (*flag)
			break;
		struct pollfd fd = { wl_display_get_fd(m->display), POLLIN, 0 };
		if (poll(&fd, 1, 30) < 0 && errno != EINTR)
			return FALSE;
	}
	return *flag && !m->closed;
}

BOOL portal_mirror_resize(PortalMirror* m, PortalSession* physical, UINT32 width, UINT32 height)
{
	const PortalStream* src = portal_session_stream(physical);
	return m && src && wait_for(m, physical, &m->entered) && portal_mirror_visible(m) &&
	       m->viewWidth == src->width && m->viewHeight == src->height &&
	       allocate_picture(m, width, height);
}

PortalMirror* portal_mirror_open(PortalSession* physical, UINT32 width, UINT32 height)
{
	PortalMirror* m = calloc(1, sizeof(*m));
	if (!m)
		return nullptr;
	const PortalStream* s = portal_session_stream(physical);
	m->display = portal_session_display(physical);
	m->target = portal_session_output(physical);
	if (!s || !m->target || !m->display)
		goto fail;
	m->viewWidth = s->width;
	m->viewHeight = s->height;
	m->registry = wl_display_get_registry(m->display);
	if (!m->registry || wl_registry_add_listener(m->registry, &global_listener, m) < 0 ||
	    wl_display_roundtrip(m->display) < 0 || !m->wm || !m->shm || !m->compositor ||
	    !m->subcompositor || !m->viewporter || xdg_wm_base_add_listener(m->wm, &wm_listener, m) < 0)
		goto fail;
	m->base = wl_compositor_create_surface(m->compositor);
	m->picture = wl_compositor_create_surface(m->compositor);
	if (!m->base || !m->picture || wl_surface_add_listener(m->base, &surface_listener, m) < 0)
		goto fail;
	m->shell = xdg_wm_base_get_xdg_surface(m->wm, m->base);
	if (!m->shell || xdg_surface_add_listener(m->shell, &shell_listener, m) < 0)
		goto fail;
	m->top = xdg_surface_get_toplevel(m->shell);
	m->sub = wl_subcompositor_get_subsurface(m->subcompositor, m->picture, m->base);
	m->background = wp_viewporter_get_viewport(m->viewporter, m->base);
	m->image = wp_viewporter_get_viewport(m->viewporter, m->picture);
	if (!m->top || !m->sub || !m->background || !m->image ||
	    xdg_toplevel_add_listener(m->top, &top_listener, m) < 0 || !allocate(m, &m->black, 1, 1))
		goto fail;
	xdg_toplevel_set_app_id(m->top, "io.github.alfanick.ConsoleRDP.Mirror");
	xdg_toplevel_set_title(m->top, "Console RDP");
	xdg_toplevel_set_fullscreen(m->top, m->target);
	wl_surface_commit(m->base);
	if (!wait_for(m, physical, &m->initialConfigure))
		goto fail;
	/* Hyprland initially configures a tiled surface. Map a black placeholder
	 * and wait for a confirmed fullscreen on the chosen physical output.
	 * Never attach a desktop frame during this negotiation. */
	if (!m->configured)
	{
		wp_viewport_set_destination(m->background, m->viewWidth, m->viewHeight);
		wl_surface_attach(m->base, m->black.buffer, 0, 0);
		wl_surface_damage(m->base, 0, 0, m->viewWidth, m->viewHeight);
		wl_surface_commit(m->base);
		xdg_toplevel_set_fullscreen(m->top, m->target);
	}
	if (!wait_for(m, physical, &m->configured) || m->viewWidth != s->width ||
	    m->viewHeight != s->height || !allocate_picture(m, width, height))
		goto fail;
	wp_viewport_set_destination(m->background, m->viewWidth, m->viewHeight);
	wl_surface_attach(m->base, m->black.buffer, 0, 0);
	wl_surface_damage(m->base, 0, 0, m->viewWidth, m->viewHeight);
	wl_surface_commit(m->base);
	if (wait_for(m, physical, &m->entered))
		return m;
fail:
	portal_mirror_close(m);
	return nullptr;
}

BOOL portal_mirror_visible(PortalMirror* m)
{
	return m && m->entered && !m->closed && m->fullscreen;
}

BOOL portal_mirror_present(PortalMirror* m, const rdpShadowSurface* surface, BOOL changed)
{
	if (!portal_mirror_visible(m) || !surface || m->width != surface->width ||
	    m->height != surface->height)
		return FALSE;
	if (!changed && !m->pending)
		return TRUE;
	for (size_t i = 0; i < ARRAYSIZE(m->buffers); i++)
	{
		MirrorBuffer* buf = &m->buffers[i];
		if (buf->busy)
			continue;
		if (!freerdp_image_copy_no_overlap(buf->data, PIXEL_FORMAT_BGRX32, m->width * 4, 0, 0,
		                                   m->width, m->height, surface->data, surface->format,
		                                   surface->scanline, 0, 0, nullptr, FREERDP_FLIP_NONE))
			return FALSE;
		wl_surface_attach(m->picture, buf->buffer, 0, 0);
		wl_surface_damage(m->picture, 0, 0, m->viewWidth, m->viewHeight);
		wl_surface_commit(m->picture);
		wl_surface_commit(m->base);
		buf->busy = TRUE;
		m->pending = FALSE;
		return wl_display_flush(m->display) >= 0 || errno == EAGAIN;
	}
	/* Both buffers are in flight. Redraw on the next release even if this
	 * was the last damage notification for a static desktop. */
	m->pending = TRUE;
	return TRUE;
}

void portal_mirror_close(PortalMirror* m)
{
	if (!m)
		return;
	for (size_t i = 0; i < ARRAYSIZE(m->buffers); i++)
		free_buffer(&m->buffers[i]);
	free_buffer(&m->black);
	if (m->pointer)
		wl_pointer_destroy(m->pointer);
	if (m->seat)
		wl_seat_destroy(m->seat);
	if (m->image)
		wp_viewport_destroy(m->image);
	if (m->background)
		wp_viewport_destroy(m->background);
	if (m->sub)
		wl_subsurface_destroy(m->sub);
	if (m->top)
		xdg_toplevel_destroy(m->top);
	if (m->shell)
		xdg_surface_destroy(m->shell);
	if (m->picture)
		wl_surface_destroy(m->picture);
	if (m->base)
		wl_surface_destroy(m->base);
	if (m->viewporter)
		wp_viewporter_destroy(m->viewporter);
	if (m->subcompositor)
		wl_subcompositor_destroy(m->subcompositor);
	if (m->compositor)
		wl_compositor_destroy(m->compositor);
	if (m->shm)
		wl_shm_destroy(m->shm);
	if (m->wm)
		xdg_wm_base_destroy(m->wm);
	if (m->registry)
		wl_registry_destroy(m->registry);
	if (m->display)
		(void)wl_display_flush(m->display);
	free(m);
}
