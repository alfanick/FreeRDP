/* SPDX-License-Identifier: Apache-2.0 */
#include <freerdp/config.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <winpr/sysinfo.h>
#include <wayland-client.h>
#include "portal_data_control.h"
#include "wlr-data-control-unstable-v1-client-protocol.h"

static const char* const textTypes[] = { "text/plain;charset=utf-8", "UTF8_STRING", "text/plain" };
#define OWNER_MIME "application/x-console-rdp-owner"

typedef struct
{
	int fd;
	UINT32 serial;
	UINT64 expires;
} SelectionRequest;

struct portal_data_control
{
	PortalShadow* shadow;
	const PortalNative* native;
	struct zwlr_data_control_device_v1* device;
	struct zwlr_data_control_source_v1* source;
	struct zwlr_data_control_offer_v1* offer;
	BOOL types[ARRAYSIZE(textTypes)];
	BOOL own, failed;
	UINT32 serial;
	SelectionRequest requests[8];
};

static BOOL active(const PortalDataControl* c)
{
	return !c->failed && portal_shadow_interactive(c->shadow) &&
	       !portal_session_locked(c->shadow->session);
}

static void expire_requests(PortalDataControl* c, BOOL all)
{
	const UINT64 now = GetTickCount64();
	for (size_t i = 0; i < ARRAYSIZE(c->requests); i++)
	{
		SelectionRequest* r = &c->requests[i];
		if (r->fd >= 0 && (all || now >= r->expires))
		{
			close(r->fd);
			r->fd = -1;
		}
	}
}

static void drop_source(PortalDataControl* c)
{
	expire_requests(c, TRUE);
	if (c->source)
		zwlr_data_control_source_v1_destroy(c->source);
	c->source = NULL;
}

static void drop_offer(PortalDataControl* c)
{
	if (c->offer)
		zwlr_data_control_offer_v1_destroy(c->offer);
	c->offer = NULL;
	memset(c->types, 0, sizeof(c->types));
	c->own = FALSE;
}

static void offered_type(void* data, struct zwlr_data_control_offer_v1* offer, const char* mime)
{
	PortalDataControl* c = data;
	if (c->offer != offer)
		return;
	if (!strcmp(mime, OWNER_MIME))
		c->own = TRUE;
	for (size_t i = 0; i < ARRAYSIZE(textTypes); i++)
	{
		if (!strcmp(mime, textTypes[i]))
			c->types[i] = TRUE;
	}
}

static const struct zwlr_data_control_offer_v1_listener typesListener = { .offer = offered_type };

static void offered(void* data, struct zwlr_data_control_device_v1* device,
                    struct zwlr_data_control_offer_v1* offer)
{
	PortalDataControl* c = data;
	(void)device;
	/* v1 does not subscribe to the primary selection. Every data_offer
	 * therefore corresponds to the immediately following selection. */
	drop_offer(c);
	c->offer = offer;
	if (zwlr_data_control_offer_v1_add_listener(offer, &typesListener, c) < 0)
		c->failed = TRUE;
}

static void selected(void* data, struct zwlr_data_control_device_v1* device,
                     struct zwlr_data_control_offer_v1* offer)
{
	PortalDataControl* c = data;
	(void)device;
	if (!offer)
		drop_offer(c);
	if (c->offer != offer || !active(c) || c->own || c->source)
		return;
	const char* types[ARRAYSIZE(textTypes)] = { 0 };
	size_t count = 0;
	for (size_t i = 0; i < ARRAYSIZE(textTypes); i++)
	{
		if (c->types[i])
			types[count++] = textTypes[i];
	}
	if (!shadow_clipboard_session_changed(c->shadow->common.server, types, count))
		c->failed = TRUE;
}

static void finished(void* data, struct zwlr_data_control_device_v1* device)
{
	PortalDataControl* c = data;
	(void)device;
	c->failed = TRUE;
}

static const struct zwlr_data_control_device_v1_listener deviceListener = { .data_offer = offered,
	                                                                        .selection = selected,
	                                                                        .finished = finished };

static void send_selection(void* data, struct zwlr_data_control_source_v1* source, const char* mime,
                           int32_t fd)
{
	PortalDataControl* c = data;
	BOOL allowed = FALSE;
	for (size_t i = 0; i < ARRAYSIZE(textTypes); i++)
		allowed |= !strcmp(textTypes[i], mime);
	if (source == c->source && active(c) && allowed)
	{
		/* A request is paired to its exact fd, never a later selection. */
		for (size_t i = 0; i < ARRAYSIZE(c->requests); i++)
		{
			SelectionRequest* r = &c->requests[i];
			if (r->fd >= 0)
				continue;
			if (shadow_clipboard_session_request(c->shadow->common.server, ++c->serial, mime))
			{
				*r = (SelectionRequest){ fd, c->serial, GetTickCount64() + 5000 };
				return;
			}
			break;
		}
	}
	close(fd);
}

static void cancelled(void* data, struct zwlr_data_control_source_v1* source)
{
	PortalDataControl* c = data;
	if (source == c->source)
		drop_source(c);
}

static const struct zwlr_data_control_source_v1_listener sourceListener = { .send = send_selection,
	                                                                        .cancelled =
	                                                                            cancelled };

static void stop(PortalDataControl* c)
{
	drop_source(c);
	drop_offer(c);
	if (c->device)
		zwlr_data_control_device_v1_destroy(c->device);
	c->device = NULL;
}

PortalDataControl* portal_data_control_new(PortalShadow* p)
{
	const PortalNative* native = portal_session_native(p->session);
	if (!native || !native->clipboard)
		return NULL;
	PortalDataControl* c = calloc(1, sizeof(*c));
	if (!c)
		return NULL;
	c->native = native;
	c->shadow = p;
	for (size_t i = 0; i < ARRAYSIZE(c->requests); i++)
		c->requests[i].fd = -1;
	return c;
}

void portal_data_control_free(PortalDataControl* c)
{
	if (!c)
		return;
	stop(c);
	free(c);
}

BOOL portal_data_control_dispatch(PortalDataControl* c)
{
	if (!c)
		return TRUE;
	expire_requests(c, FALSE);
	if (!active(c))
		stop(c);
	else if (!c->device)
	{
		c->device =
		    zwlr_data_control_manager_v1_get_data_device(c->native->clipboard, c->native->seat);
		if (!c->device ||
		    zwlr_data_control_device_v1_add_listener(c->device, &deviceListener, c) < 0)
			return FALSE;
	}
	return !c->failed && wl_display_flush(c->native->display) >= 0;
}

void portal_data_control_offer(PortalDataControl* c, char* const* mimes)
{
	if (!c->device || !active(c))
		return;
	drop_source(c);
	if (!mimes[0])
		return;
	c->source = zwlr_data_control_manager_v1_create_data_source(c->native->clipboard);
	if (!c->source || zwlr_data_control_source_v1_add_listener(c->source, &sourceListener, c) < 0)
	{
		c->failed = TRUE;
		return;
	}
	for (size_t i = 0; mimes[i]; i++)
		zwlr_data_control_source_v1_offer(c->source, mimes[i]);
	zwlr_data_control_source_v1_offer(c->source, OWNER_MIME);
	zwlr_data_control_device_v1_set_selection(c->device, c->source);
}

int portal_data_control_read(PortalDataControl* c, const char* mime)
{
	if (!active(c) || !c->offer || c->source || c->own)
		return -1;
	for (size_t i = 0; i < ARRAYSIZE(textTypes); i++)
	{
		if (c->types[i] && !strcmp(textTypes[i], mime))
		{
			int fds[2];
			if (pipe2(fds, O_CLOEXEC))
				return -1;
			zwlr_data_control_offer_v1_receive(c->offer, mime, fds[1]);
			close(fds[1]);
			return fds[0];
		}
	}
	return -1;
}

int portal_data_control_write(PortalDataControl* c, UINT32 serial)
{
	for (size_t i = 0; i < ARRAYSIZE(c->requests); i++)
	{
		SelectionRequest* r = &c->requests[i];
		if (r->fd >= 0 && r->serial == serial)
		{
			const int fd = r->fd;
			r->fd = -1;
			return fd;
		}
	}
	return -1;
}
