/* SPDX-License-Identifier: Apache-2.0 */

#include "portal_kde.h"

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-client.h>

#include "kde-output-device-v2-client-protocol.h"
#include "kde-output-management-v2-client-protocol.h"

#define KDE_CONNECTOR "Virtual-virtual-xdp-kde-io.github.alfanick.ConsoleRDP"

typedef struct kde_session KdeSession;
typedef struct
{
	KdeSession* session;
	struct kde_output_device_v2* proxy;
	struct kde_output_device_mode_v2* current;
	UINT32 global, capabilities, priority;
	wl_fixed_t scale;
	BOOL enabled, done, replica, normal, gotPriority;
	char uuid[64], name[256];
} KdeDevice;

typedef struct
{
	KdeDevice* device;
	struct kde_output_device_mode_v2* proxy;
	INT32 width, height, refresh;
	UINT32 flags;
	BOOL preferred, gotFlags;
} KdeMode;

struct kde_session
{
	struct wl_display* display;
	struct wl_registry* registry;
	struct kde_output_management_v2* manager;
	KdeDevice devices[PORTAL_KDE_MAX_OUTPUTS];
	KdeMode modes[2048];
	size_t deviceCount, modeCount;
	INT64 deadline;
	BOOL ready, invalid, applied, synced;
};

typedef struct
{
	KdeDevice* device;
	KdeMode *native, *current, *requested;
	size_t custom;
} KdeSelection;

static INT64 kde_now(void)
{
	struct timespec ts = { 0 };
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (INT64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void kde_synced(void* data, struct wl_callback* callback, uint32_t serial)
{
	(void)callback;
	(void)serial;
	((KdeSession*)data)->synced = TRUE;
}

/* A private display with a single reader. Bound the entire transaction, including
 * both applies, so a stalled compositor can't indefinitely delay teardown. */
static BOOL kde_sync(KdeSession* session)
{
	static const struct wl_callback_listener listener = { .done = kde_synced };
	struct wl_callback* cb = wl_display_sync(session->display);
	if (!cb)
		return FALSE;
	session->synced = FALSE;
	if (wl_callback_add_listener(cb, &listener, session) != 0)
		session->invalid = TRUE;
	while (!session->synced && !session->invalid)
	{
		struct pollfd fd = { .fd = wl_display_get_fd(session->display), .events = POLLIN };
		const INT64 remaining = session->deadline - kde_now();
		if (remaining <= 0)
			break;
		if (wl_display_flush(session->display) < 0)
		{
			if (errno != EAGAIN)
				break;
			fd.events |= POLLOUT;
		}
		const int result = poll(&fd, 1, (int)remaining);
		if (result < 0 && errno == EINTR)
			continue;
		if (result <= 0 || (fd.revents & (POLLHUP | POLLERR | POLLNVAL)))
			break;
		if ((fd.revents & POLLIN) && wl_display_dispatch(session->display) < 0)
			break;
	}
	wl_callback_destroy(cb);
	return session->synced && !session->invalid;
}

static int kde_mode_event(const void* data, void* target, uint32_t opcode,
                          const struct wl_message* event, union wl_argument* args)
{
	(void)data;
	(void)opcode;
	KdeMode* mode = wl_proxy_get_user_data(target);
	if (strcmp(event->name, "size") == 0)
	{
		mode->width = args[0].i;
		mode->height = args[1].i;
	}
	else if (strcmp(event->name, "refresh") == 0)
		mode->refresh = args[0].i;
	else if (strcmp(event->name, "preferred") == 0)
		mode->preferred = TRUE;
	else if (strcmp(event->name, "flags") == 0)
	{
		mode->flags = args[0].u;
		mode->gotFlags = TRUE;
	}
	else if (strcmp(event->name, "removed") == 0)
	{
		kde_output_device_mode_v2_destroy(mode->proxy);
		mode->proxy = NULL;
	}
	return 0;
}

/* Dispatch by protocol name so unrelated colour/brightness events still have
 * a handler. Each mode list replacement can invalidate all old mode objects. */
static int kde_device_event(const void* data, void* target, uint32_t opcode,
                            const struct wl_message* event, union wl_argument* args)
{
	(void)data;
	(void)opcode;
	KdeDevice* device = wl_proxy_get_user_data(target);
	KdeSession* session = device->session;
	if (strcmp(event->name, "mode") == 0)
	{
		if (session->modeCount >= sizeof(session->modes) / sizeof(session->modes[0]))
		{
			kde_output_device_mode_v2_destroy((void*)args[0].o);
			session->invalid = TRUE;
			return 0;
		}
		KdeMode* mode = &session->modes[session->modeCount++];
		mode->device = device;
		mode->proxy = (void*)args[0].o;
		if (!mode->proxy ||
		    wl_proxy_add_dispatcher((struct wl_proxy*)mode->proxy, kde_mode_event, mode, mode) != 0)
			session->invalid = TRUE;
	}
	else if (strcmp(event->name, "current_mode") == 0)
		device->current = (void*)args[0].o;
	else if (strcmp(event->name, "capabilities") == 0)
		device->capabilities = args[0].u;
	else if (strcmp(event->name, "enabled") == 0)
		device->enabled = args[0].i == 1;
	else if (strcmp(event->name, "priority") == 0)
	{
		device->priority = args[0].u;
		device->gotPriority = TRUE;
	}
	else if (strcmp(event->name, "geometry") == 0)
		device->normal = args[7].i == WL_OUTPUT_TRANSFORM_NORMAL;
	else if (strcmp(event->name, "scale") == 0)
		device->scale = args[0].f;
	else if (strcmp(event->name, "uuid") == 0)
	{
		const size_t length = strlen(args[0].s);
		if (length < sizeof(device->uuid))
			memcpy(device->uuid, args[0].s, length + 1);
		else
			session->invalid = TRUE;
	}
	else if (strcmp(event->name, "name") == 0)
	{
		const size_t length = strlen(args[0].s);
		if (length < sizeof(device->name))
			memcpy(device->name, args[0].s, length + 1);
		else
			session->invalid = TRUE;
	}
	else if (strcmp(event->name, "replication_source") == 0)
		device->replica = args[0].s[0] != '\0';
	else if (strcmp(event->name, "done") == 0)
		device->done = TRUE;
	return 0;
}

static void kde_global(void* data, struct wl_registry* registry, uint32_t name,
                       const char* interface, uint32_t version)
{
	KdeSession* session = data;
	if (strcmp(interface, kde_output_management_v2_interface.name) == 0)
	{
		if (version < 18 || session->manager)
			session->invalid = TRUE;
		else
			session->manager =
			    wl_registry_bind(registry, name, &kde_output_management_v2_interface, 18);
	}
	else if (strcmp(interface, kde_output_device_v2_interface.name) == 0)
	{
		/* v19 is the first version that can distinguish existing custom modes. */
		if (version < 19 || session->ready ||
		    session->deviceCount >= sizeof(session->devices) / sizeof(session->devices[0]))
		{
			session->invalid = TRUE;
			return;
		}
		KdeDevice* device = &session->devices[session->deviceCount++];
		device->session = session;
		device->global = name;
		device->proxy = wl_registry_bind(registry, name, &kde_output_device_v2_interface, 19);
		if (!device->proxy || wl_proxy_add_dispatcher((struct wl_proxy*)device->proxy,
		                                              kde_device_event, device, device) != 0)
			session->invalid = TRUE;
	}
}

static void kde_remove(void* data, struct wl_registry* registry, uint32_t name)
{
	(void)registry;
	KdeSession* session = data;
	for (size_t i = 0; i < session->deviceCount; i++)
	{
		if (session->devices[i].global == name)
			session->invalid = TRUE;
	}
}

static BOOL kde_size(const KdeMode* mode, UINT32 width, UINT32 height)
{
	return mode && mode->width == (INT32)width && mode->height == (INT32)height;
}

/* KWin replaces the entire custom-mode list. Reject any ambiguity or change
 * of ownership, including another head reusing the portal's connector name. */
static BOOL kde_inspect(KdeSession* session, const PortalKdeMode* state, UINT32 width,
                        UINT32 height, KdeSelection* result)
{
	KdeSelection out = { 0 };
	for (size_t i = 0; i < session->deviceCount; i++)
	{
		KdeDevice* device = &session->devices[i];
		if (!device->done || (device->enabled && device->replica))
			return FALSE;
		if (strcmp(device->name, KDE_CONNECTOR) == 0)
		{
			if (out.device || !device->enabled || !device->normal || device->scale <= 0 ||
			    !device->uuid[0] ||
			    !(device->capabilities & KDE_OUTPUT_DEVICE_V2_CAPABILITY_CUSTOM_MODES))
				return FALSE;
			out.device = device;
		}
	}
	if (!out.device || (state->changed && (state->global != out.device->global ||
	                                       strcmp(state->uuid, out.device->uuid) != 0)))
		return FALSE;

	BOOL previous = FALSE, pending = FALSE;
	for (size_t i = 0; i < session->modeCount; i++)
	{
		KdeMode* mode = &session->modes[i];
		if (!mode->proxy || mode->device != out.device)
			continue;
		if (!mode->gotFlags || mode->width <= 0 || mode->height <= 0 || mode->refresh <= 0)
			return FALSE;
		if (mode->proxy == out.device->current)
			out.current = mode;
		if (kde_size(mode, width, height))
		{
			if (out.requested)
				return FALSE;
			out.requested = mode;
		}
		if (mode->flags == 0 && mode->preferred && !out.native)
			out.native = mode;
		else if (mode->flags == KDE_OUTPUT_DEVICE_MODE_V2_FLAGS_CUSTOM && !mode->preferred)
		{
			out.custom++;
			if (!state->changed)
			{
				if (mode != out.requested)
					return FALSE;
			}
			else if (!previous && kde_size(mode, state->width, state->height))
				previous = TRUE;
			else if (!pending && kde_size(mode, state->pendingWidth, state->pendingHeight))
				pending = TRUE;
			else
				return FALSE;
		}
		else
			return FALSE;
	}
	if (!out.native || !out.current ||
	    (state->changed && (!kde_size(out.native, state->nativeWidth, state->nativeHeight) ||
	                        (UINT32)out.native->refresh != state->refresh)))
		return FALSE;
	for (size_t i = 0; i < session->modeCount; i++)
	{
		const KdeMode* mode = &session->modes[i];
		if (mode->proxy && mode->device == out.device && mode->refresh != out.native->refresh)
			return FALSE;
	}
	*result = out;
	return TRUE;
}

static int kde_config_event(const void* data, void* target, uint32_t opcode,
                            const struct wl_message* event, union wl_argument* args)
{
	(void)data;
	(void)opcode;
	(void)args;
	KdeSession* session = wl_proxy_get_user_data(target);
	session->applied = strcmp(event->name, "applied") == 0;
	return 0;
}

static void kde_append(struct kde_mode_list_v2* list, UINT32 width, UINT32 height, UINT32 refresh)
{
	kde_mode_list_v2_set_resolution(list, width, height);
	kde_mode_list_v2_set_refresh_rate(list, refresh);
	kde_mode_list_v2_set_reduced_blanking(list, 0);
	kde_mode_list_v2_add_mode(list);
}

/* NULL list leaves custom modes untouched. Empty list removes our temporary
 * entries. No position, priority, scale, enable or physical output requests. */
static BOOL kde_apply(KdeSession* session, const KdeSelection* out, const KdeMode* select,
                      const PortalKdeMode* modes, BOOL keepPrevious)
{
	struct kde_output_configuration_v2* config =
	    kde_output_management_v2_create_configuration(session->manager);
	if (!config)
		return FALSE;
	BOOL success = FALSE;
	session->applied = FALSE;
	if (wl_proxy_add_dispatcher((struct wl_proxy*)config, kde_config_event, session, session) != 0)
		goto done;
	if (modes)
	{
		struct kde_mode_list_v2* list = kde_output_management_v2_create_mode_list(session->manager);
		if (!list)
			goto done;
		if (keepPrevious && modes->width)
			kde_append(list, modes->width, modes->height, modes->refresh);
		if (modes->pendingWidth)
			kde_append(list, modes->pendingWidth, modes->pendingHeight, modes->refresh);
		kde_output_configuration_v2_set_custom_modes(config, out->device->proxy, list);
		kde_mode_list_v2_destroy(list);
	}
	if (select)
		kde_output_configuration_v2_mode(config, out->device->proxy, select->proxy);
	kde_output_configuration_v2_apply(config);
	success = kde_sync(session) && session->applied;
done:
	kde_output_configuration_v2_destroy(config);
	return success;
}

static BOOL kde_change(KdeSession* session, PortalKdeMode* state, UINT32 width, UINT32 height,
                       BOOL restore)
{
	KdeSelection out = { 0 };
	if (!kde_inspect(session, state, width, height, &out))
		return FALSE;
	if (restore || (state->changed && out.requested == out.native))
	{
		const PortalKdeMode empty = { 0 };
		if (out.current != out.native || (!state->borrowed && out.custom))
		{
			if (!kde_apply(session, &out, out.native, state->borrowed ? NULL : &empty, FALSE) ||
			    !kde_inspect(session, state, 0, 0, &out) || out.current != out.native ||
			    (!state->borrowed && out.custom))
				return FALSE;
		}
		memset(state, 0, sizeof(*state));
		return TRUE;
	}

	if (state->changed && (state->pendingWidth || out.custom != 1 ||
	                       !kde_size(out.current, state->width, state->height)))
		return FALSE;
	if (out.current == out.requested)
		return TRUE;
	if (state->borrowed)
		return FALSE;

	if (!state->changed)
	{
		state->global = out.device->global;
		memcpy(state->uuid, out.device->uuid, sizeof(state->uuid));
		state->nativeWidth = (UINT32)out.native->width;
		state->nativeHeight = (UINT32)out.native->height;
		state->refresh = (UINT32)out.native->refresh;
		state->borrowed = out.custom != 0;
	}
	state->pendingWidth = width;
	state->pendingHeight = height;
	state->changed = TRUE;
	/* Register first, then select the new proxy. During a live resize keep
	 * the old current mode until the transaction that selects its replacement. */
	if (!out.requested)
	{
		if (!kde_apply(session, &out, NULL, state, TRUE) ||
		    !kde_inspect(session, state, width, height, &out) || !out.requested ||
		    out.custom != (state->width ? 2U : 1U) ||
		    (state->width ? !kde_size(out.current, state->width, state->height)
		                  : out.current != out.native))
			return FALSE;
	}
	if (!kde_apply(session, &out, out.requested, state->width ? state : NULL, FALSE) ||
	    !kde_inspect(session, state, width, height, &out) || out.current != out.requested ||
	    out.custom != 1)
		return FALSE;
	state->width = width;
	state->height = height;
	state->pendingWidth = 0;
	state->pendingHeight = 0;
	return TRUE;
}

static void kde_close(KdeSession* session)
{
	for (size_t i = 0; i < session->modeCount; i++)
	{
		if (session->modes[i].proxy)
			kde_output_device_mode_v2_destroy(session->modes[i].proxy);
	}
	for (size_t i = 0; i < session->deviceCount; i++)
	{
		if (session->devices[i].proxy)
			kde_output_device_v2_destroy(session->devices[i].proxy);
	}
	if (session->manager)
		kde_output_management_v2_destroy(session->manager);
	if (session->registry)
		wl_registry_destroy(session->registry);
	if (session->display)
		wl_display_disconnect(session->display);
	free(session);
}

static KdeSession* kde_open(void)
{
	static const struct wl_registry_listener listener = { .global = kde_global,
		                                                  .global_remove = kde_remove };
	if (getenv("WAYLAND_SOCKET"))
		return NULL;
	KdeSession* session = calloc(1, sizeof(*session));
	if (!session)
		return NULL;
	session->deadline = kde_now() + 2500;
	session->display = wl_display_connect(NULL);
	if (!session->display)
		goto fail;
	session->registry = wl_display_get_registry(session->display);
	if (!session->registry ||
	    wl_registry_add_listener(session->registry, &listener, session) != 0 ||
	    !kde_sync(session) || !session->manager)
		goto fail;
	session->ready = TRUE;
	if (kde_sync(session))
		return session;
fail:
	kde_close(session);
	return NULL;
}

BOOL portal_kde_mode(PortalKdeMode* state, const char* connector, UINT32 width, UINT32 height,
                     BOOL restore)
{
	if (!state || !connector || strcmp(connector, KDE_CONNECTOR) != 0)
		return FALSE;
	if (restore && !state->changed)
		return TRUE;
	if (!restore && (width < 200 || height < 200 || width > 8192 || height > 8192 || (width & 1U) ||
	                 (UINT64)width * height > 16777216))
		return FALSE;
	KdeSession* session = kde_open();
	if (!session)
		return FALSE;
	const BOOL success = kde_change(session, state, width, height, restore);
	kde_close(session);
	return success;
}

BOOL portal_kde_scale(const char* connector, INT32* scale)
{
	if (!scale || (connector && strcmp(connector, KDE_CONNECTOR)))
		return FALSE;
	KdeSession* session = kde_open();
	if (!session)
		return FALSE;
	INT32 value = 0;
	for (size_t i = 0; i < session->deviceCount; i++)
	{
		const KdeDevice* device = &session->devices[i];
		if (strcmp(device->name, KDE_CONNECTOR))
			continue;
		if (value || !device->done || !device->enabled || !device->normal || device->replica ||
		    !device->uuid[0] || device->scale <= 0)
		{
			value = 0;
			break;
		}
		value = device->scale;
	}
	kde_close(session);
	if (!value)
		return FALSE;
	*scale = value;
	return TRUE;
}

UINT32 portal_kde_logical(UINT32 pixels, INT32 scale)
{
	if (!pixels || scale <= 0)
		return 0;
	/* KWin first rounds the wl_fixed_t scale to Wayland's fractional
	 * units of 1/120. Dividing by the 24.8 value directly can drift by
	 * several logical pixels even at a common scale such as 4/3. */
	const UINT64 units = ((UINT64)scale * 120 + 128) / 256;
	if (!units)
		return 0;
	const UINT64 size = ((UINT64)pixels * 120 + units / 2) / units;
	return size <= UINT32_MAX ? (UINT32)size : 0;
}

typedef struct
{
	KdeDevice* devices[PORTAL_KDE_MAX_OUTPUTS];
	UINT32 count, physical, child;
} KdeOrder;

/* Plasma assigns desktop and panel containments by output index. KWin
 * sorts enabled outputs by increasing priority. Do not guess tie breaks. */
static BOOL kde_read_order(KdeSession* session, const char* physical, KdeOrder* out)
{
	*out = (KdeOrder){ .physical = UINT32_MAX, .child = UINT32_MAX };
	for (size_t i = 0; i < session->deviceCount; i++)
	{
		KdeDevice* device = &session->devices[i];
		if (!device->done)
			return FALSE;
		if (!device->enabled)
		{
			if (!strcmp(device->name, physical) || !strcmp(device->name, KDE_CONNECTOR))
				return FALSE;
			continue;
		}
		if (!device->gotPriority || device->replica || !device->uuid[0] || !device->name[0] ||
		    device->scale <= 0)
			return FALSE;
		for (UINT32 j = 0; j < out->count; j++)
		{
			const KdeDevice* other = out->devices[j];
			if (other->priority == device->priority || !strcmp(other->uuid, device->uuid) ||
			    !strcmp(other->name, device->name))
				return FALSE;
		}
		UINT32 slot = out->count++;
		while (slot && out->devices[slot - 1]->priority > device->priority)
		{
			out->devices[slot] = out->devices[slot - 1];
			slot--;
		}
		out->devices[slot] = device;
	}
	for (UINT32 i = 0; i < out->count; i++)
	{
		if (!strcmp(out->devices[i]->name, physical))
			out->physical = i;
		else if (!strcmp(out->devices[i]->name, KDE_CONNECTOR))
		{
			if (!out->devices[i]->normal)
				return FALSE;
			out->child = i;
		}
	}
	return out->physical != UINT32_MAX;
}

static void kde_save_device(PortalKdeOrder* state, UINT32 slot, const KdeDevice* device)
{
	state->outputs[slot].global = device->global;
	state->outputs[slot].priority = device->priority;
	state->outputs[slot].scale = device->scale;
	memcpy(state->outputs[slot].uuid, device->uuid, sizeof(device->uuid));
}

BOOL portal_kde_snapshot(PortalKdeOrder* state, const char* physical)
{
	if (!state || state->count || !physical || !*physical || !strcmp(physical, KDE_CONNECTOR))
		return FALSE;
	KdeSession* session = kde_open();
	if (!session)
		return FALSE;
	KdeOrder order = { 0 };
	const BOOL success = kde_read_order(session, physical, &order) && order.child == UINT32_MAX &&
	                     order.count < PORTAL_KDE_MAX_OUTPUTS;
	if (success)
	{
		state->physical = order.physical;
		state->scale = order.devices[order.physical]->scale;
		state->count = order.count;
		for (UINT32 i = 0; i < order.count; i++)
			kde_save_device(state, i, order.devices[i]);
	}
	kde_close(session);
	return success;
}

/* Before the first swap allow KWin to assign new numbers, preserving all
 * original ranks. Once active, require the exact assigned priorities too.
 * Compare the unrelated outputs and both endpoint identities on every call. */
static BOOL kde_order_matches(const PortalKdeOrder* state, const KdeOrder* order, BOOL adjusted)
{
	const BOOL swapped = state->borrowedOrder || adjusted;
	const UINT32 last = order->count - 1;
	if (state->count != (state->active ? order->count : last) || state->physical >= last ||
	    order->physical != (swapped ? last : state->physical) ||
	    order->child != (swapped ? state->physical : last))
		return FALSE;
	for (UINT32 i = 0; i < state->count; i++)
	{
		const UINT32 index =
		    i == state->physical ? order->physical : (i == last ? order->child : i);
		const KdeDevice* device = order->devices[index];
		const INT32 scale = adjusted && i == last ? state->scale : state->outputs[i].scale;
		if (device->global != state->outputs[i].global ||
		    strcmp(device->uuid, state->outputs[i].uuid) || device->scale != scale ||
		    (state->active && order->devices[i]->priority != state->outputs[i].priority))
			return FALSE;
	}
	return TRUE;
}

static BOOL kde_swap(KdeSession* session, PortalKdeOrder* state, const char* physical, BOOL restore)
{
	KdeOrder order = { 0 };
	if (!kde_read_order(session, physical, &order))
		return FALSE;
	const BOOL adjusted = kde_order_matches(state, &order, TRUE);
	if (state->active)
	{
		/* A rejected or timed-out apply may already be back at the
		 * original order. Never overwrite a subsequent user rearrangement. */
		if (!restore)
			return adjusted;
		if (!adjusted)
			return kde_order_matches(state, &order, FALSE);
	}
	else
	{
		if (!adjusted && !kde_order_matches(state, &order, FALSE))
			return FALSE;
		kde_save_device(state, state->count, order.devices[order.child]);
		state->count = order.count;
		for (UINT32 i = 0; i < order.count; i++)
			state->outputs[i].priority = order.devices[i]->priority;
		state->active = TRUE;
		/* A remembered order and a remembered scale are independent.
		 * Only send (and later restore) settings that need changing. */
		state->borrowedOrder = adjusted;
		if (adjusted && order.devices[order.child]->scale == state->scale)
			return TRUE;
	}

	struct kde_output_configuration_v2* config =
	    kde_output_management_v2_create_configuration(session->manager);
	if (!config)
		return FALSE;
	BOOL success = FALSE;
	if (wl_proxy_add_dispatcher((struct wl_proxy*)config, kde_config_event, session, session) == 0)
	{
		const KdeDevice* source = order.devices[order.physical];
		const KdeDevice* target = order.devices[order.child];
		if (!state->borrowedOrder)
		{
			kde_output_configuration_v2_set_priority(config, source->proxy, target->priority);
			kde_output_configuration_v2_set_priority(config, target->proxy, source->priority);
		}
		const INT32 scale = restore ? state->outputs[state->count - 1].scale : state->scale;
		if (scale != target->scale)
			kde_output_configuration_v2_scale(config, target->proxy, scale);
		state->changed = TRUE;
		kde_output_configuration_v2_apply(config);
		success = kde_sync(session) && session->applied &&
		          kde_read_order(session, physical, &order) &&
		          kde_order_matches(state, &order, !restore);
	}
	kde_output_configuration_v2_destroy(config);
	return success;
}

BOOL portal_kde_order(PortalKdeOrder* state, const char* physical, const char* connector,
                      BOOL restore)
{
	if (!state || !physical || !*physical || !connector || strcmp(connector, KDE_CONNECTOR) ||
	    !strcmp(physical, connector))
		return FALSE;
	if (restore && !state->changed)
		return TRUE;
	if (!state->count || (restore && !state->active))
		return FALSE;
	KdeSession* session = kde_open();
	if (!session)
		return FALSE;
	const BOOL success = kde_swap(session, state, physical, restore);
	kde_close(session);
	if (restore && success)
		memset(state, 0, sizeof(*state));
	return success;
}
