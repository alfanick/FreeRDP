/* SPDX-License-Identifier: Apache-2.0 */
/* A private KWin-like server. Every list replacement invalidates mode
 * objects, and the new current mode must also exist in the replacement. */
#undef NDEBUG
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-server.h>

#include "kde-output-device-v2-server-protocol.h"
#include "kde-output-management-v2-server-protocol.h"
#include "portal_kde.h"

#define HEAD "Virtual-virtual-xdp-kde-io.github.alfanick.ConsoleRDP"

typedef struct
{
	uint32_t w, h;
} Size;

typedef struct
{
	Size sizes[2];
	size_t count;
} List;

typedef enum
{
	OLD,
	NO_CAP,
	RESIZE,
	BORROW,
	ORDER,
	SINGLE,
	SECONDARY,
	PRE_SWAPPED,
	PRE_SWAPPED_SCALE,
	WRONG_SLOT,
	DUPLICATE_PRIORITY,
	MISSING_PRIORITY,
	REJECT_ORDER,
	REJECT_RESTORE,
	REPLACED_OUTPUT,
	EXTERNAL_ORDER,
	EXTERNAL_SCALE
} Scenario;

/* Only the server thread uses this state until joined. */
static struct
{
	Scenario test;
	struct wl_resource *head, *physical, *modes[3];
	Size sizes[3], current, selected, pending;
	size_t modeCount;
	List custom, replacement;
	uint32_t physicalPriority, headPriority;
	wl_fixed_t physicalScale, initialScale, headScale, pendingScale;
	int applies, orderApplies, scaleRequests, connections;
	BOOL replace, reorderPhysical, reorderHead;
} server;

static BOOL borrowed(Scenario test)
{
	return test == PRE_SWAPPED || test == PRE_SWAPPED_SCALE;
}

/* Snapshot the physical desktop on the first connection. The portal adds
 * its output between that snapshot and the subsequent configuration. */
static void connected(struct wl_listener* listener, void* client)
{
	(void)listener;
	(void)client;
	server.connections++;
}

static bool visible(const struct wl_client* client, const struct wl_global* global, void* head)
{
	(void)client;
	return global != head || server.connections > 1;
}

static void advertise(struct wl_client* client)
{
	struct wl_resource* old[3];
	const size_t count = server.modeCount;
	memcpy(old, server.modes, sizeof(old));
	server.modeCount = server.custom.count + 1;
	struct wl_resource* current = NULL;
	for (size_t i = 0; i < server.modeCount; i++)
	{
		struct wl_resource* mode =
		    wl_resource_create(client, &kde_output_device_mode_v2_interface, 19, 0);
		const Size size = i ? server.custom.sizes[i - 1] : (Size){ 1920, 1080 };
		server.modes[i] = mode;
		server.sizes[i] = size;
		wl_resource_set_implementation(mode, NULL, &server.sizes[i], NULL);
		kde_output_device_v2_send_mode(server.head, mode);
		kde_output_device_mode_v2_send_size(mode, size.w, size.h);
		kde_output_device_mode_v2_send_refresh(mode, 60000);
		if (!i)
			kde_output_device_mode_v2_send_preferred(mode);
		kde_output_device_mode_v2_send_flags(mode, i ? KDE_OUTPUT_DEVICE_MODE_V2_FLAGS_CUSTOM : 0);
		if (size.w == server.current.w && size.h == server.current.h)
			current = mode;
	}
	assert(current);
	kde_output_device_v2_send_current_mode(server.head, current);
	for (size_t i = 0; i < count; i++)
	{
		kde_output_device_mode_v2_send_removed(old[i]);
		wl_resource_destroy(old[i]);
	}
}

static void bind_output(struct wl_client* client, void* data, uint32_t version, uint32_t id)
{
	struct wl_resource* output =
	    wl_resource_create(client, &kde_output_device_v2_interface, version, id);
	wl_resource_set_implementation(output, NULL, NULL, NULL);
	kde_output_device_v2_send_geometry(output, 0, 0, 300, 200, 0, "Demo", "Mock", 0);
	kde_output_device_v2_send_name(output, data);
	/* Real priority values need not be consecutive or start at one. */
	uint32_t priority = 7;
	wl_fixed_t scale = wl_fixed_from_double(1.25);
	const char* uuid = data;
	if (strcmp(data, HEAD) == 0)
	{
		server.head = output;
		priority = server.headPriority;
		scale = server.headScale;
		server.modeCount = 0;
		advertise(client);
	}
	else if (strcmp(data, "DP-1") == 0)
	{
		server.physical = output;
		priority = server.physicalPriority;
		scale = server.physicalScale;
		if (server.connections == 1 && (server.test == SECONDARY || borrowed(server.test)))
			priority = 9;
		if (server.orderApplies && server.test == REPLACED_OUTPUT)
			uuid = "replacement";
	}
	else if (server.test == DUPLICATE_PRIORITY)
		priority = server.physicalPriority;
	else if (server.orderApplies && server.test == EXTERNAL_ORDER)
		priority = 30;
	else if (server.orderApplies && server.test == EXTERNAL_SCALE)
		scale = wl_fixed_from_int(2);
	kde_output_device_v2_send_scale(output, scale);
	if (server.test != MISSING_PRIORITY || strcmp(data, "DP-1") != 0)
		kde_output_device_v2_send_priority(output, priority);
	kde_output_device_v2_send_uuid(output, uuid);
	kde_output_device_v2_send_enabled(output, 1);
	kde_output_device_v2_send_capabilities(
	    output, server.test == NO_CAP ? 0 : KDE_OUTPUT_DEVICE_V2_CAPABILITY_CUSTOM_MODES);
	kde_output_device_v2_send_replication_source(output, "");
	kde_output_device_v2_send_done(output);
}

static void destroy(struct wl_client* client, struct wl_resource* res)
{
	(void)client;
	wl_resource_destroy(res);
}

static void set_mode(struct wl_client* client, struct wl_resource* res, struct wl_resource* output,
                     struct wl_resource* mode)
{
	(void)client;
	(void)res;
	assert(output == server.head);
	server.selected = *(Size*)wl_resource_get_user_data(mode);
}

static void set_custom(struct wl_client* client, struct wl_resource* res,
                       struct wl_resource* output, struct wl_resource* list)
{
	(void)client;
	(void)res;
	(void)list;
	assert(output == server.head && server.test != BORROW);
	server.replace = TRUE;
}

static void set_priority(struct wl_client* client, struct wl_resource* res,
                         struct wl_resource* output, uint32_t priority)
{
	(void)client;
	(void)res;
	assert(!borrowed(server.test));
	/* Only DP-1 and the portal output can exchange positions. Never write
	 * to the other monitor, even to repeat its existing value. */
	if (output == server.physical)
	{
		assert(!server.reorderPhysical && priority == server.headPriority);
		server.reorderPhysical = TRUE;
	}
	else
	{
		assert(output == server.head && !server.reorderHead && priority == server.physicalPriority);
		server.reorderHead = TRUE;
	}
}

static void set_scale(struct wl_client* client, struct wl_resource* res, struct wl_resource* output,
                      wl_fixed_t scale)
{
	(void)client;
	(void)res;
	assert(output == server.head && !server.pendingScale);
	assert(scale != server.headScale);
	assert(scale == (server.orderApplies ? server.initialScale : server.physicalScale));
	server.pendingScale = scale;
	server.scaleRequests++;
}

static void apply(struct wl_client* client, struct wl_resource* res)
{
	if (server.reorderPhysical || server.reorderHead || server.pendingScale)
	{
		assert(server.reorderPhysical == server.reorderHead && !server.replace &&
		       !server.selected.w);
		assert(server.reorderPhysical == !borrowed(server.test));
		assert((server.pendingScale != 0) == (server.physicalScale != server.initialScale));
		server.orderApplies++;
		if (server.test == REJECT_ORDER ||
		    (server.test == REJECT_RESTORE && server.orderApplies == 2))
		{
			kde_output_configuration_v2_send_failed(res);
			return;
		}
		if (server.reorderPhysical)
		{
			const uint32_t old = server.physicalPriority;
			server.physicalPriority = server.headPriority;
			server.headPriority = old;
			kde_output_device_v2_send_priority(server.physical, server.physicalPriority);
			kde_output_device_v2_send_done(server.physical);
			kde_output_device_v2_send_priority(server.head, server.headPriority);
		}
		if (server.pendingScale)
		{
			server.headScale = server.pendingScale;
			kde_output_device_v2_send_scale(server.head, server.headScale);
		}
		kde_output_device_v2_send_done(server.head);
		kde_output_configuration_v2_send_applied(res);
		return;
	}
	/* Fail the selection half of a live resize, leaving both entries. */
	if (++server.applies == 6)
	{
		assert(server.custom.count == 2);
		kde_output_configuration_v2_send_failure_reason(res, "selection failed");
		kde_output_configuration_v2_send_failed(res);
		return;
	}
	if (server.replace)
		server.custom = server.replacement;
	if (server.selected.w)
		server.current = server.selected;
	advertise(client);
	kde_output_configuration_v2_send_applied(res);
}

static void make_config(struct wl_client* client, struct wl_resource* manager, uint32_t id)
{
	static const struct kde_output_configuration_v2_interface impl = { .mode = set_mode,
		                                                               .scale = set_scale,
		                                                               .destroy = destroy,
		                                                               .set_custom_modes =
		                                                                   set_custom,
		                                                               .set_priority = set_priority,
		                                                               .apply = apply };
	struct wl_resource* res = wl_resource_create(client, &kde_output_configuration_v2_interface,
	                                             wl_resource_get_version(manager), id);
	wl_resource_set_implementation(res, &impl, NULL, NULL);
	server.replace = FALSE;
	server.reorderPhysical = server.reorderHead = FALSE;
	server.pendingScale = 0;
	server.selected = (Size){ 0 };
}

static void add_mode(struct wl_client* client, struct wl_resource* res)
{
	(void)client;
	(void)res;
	assert(server.replacement.count < 2);
	server.replacement.sizes[server.replacement.count++] = server.pending;
}

static void resolution(struct wl_client* client, struct wl_resource* res, uint32_t w, uint32_t h)
{
	(void)client;
	(void)res;
	server.pending = (Size){ w, h };
}

static void refresh(struct wl_client* client, struct wl_resource* res, uint32_t hz)
{
	(void)client;
	(void)res;
	assert(hz == 60000);
}

static void reduced(struct wl_client* client, struct wl_resource* res, uint32_t value)
{
	(void)client;
	(void)res;
	assert(!value);
}

static void make_list(struct wl_client* client, struct wl_resource* manager, uint32_t id)
{
	static const struct kde_mode_list_v2_interface impl = { .destroy = destroy,
		                                                    .set_resolution = resolution,
		                                                    .add_mode = add_mode,
		                                                    .set_refresh_rate = refresh,
		                                                    .set_reduced_blanking = reduced };
	struct wl_resource* res = wl_resource_create(client, &kde_mode_list_v2_interface,
	                                             wl_resource_get_version(manager), id);
	wl_resource_set_implementation(res, &impl, NULL, NULL);
	server.replacement = (List){ 0 };
}

static void bind_manager(struct wl_client* client, void* data, uint32_t version, uint32_t id)
{
	(void)data;
	static const struct kde_output_management_v2_interface impl = { .create_configuration =
		                                                                make_config,
		                                                            .create_mode_list = make_list };
	struct wl_resource* res =
	    wl_resource_create(client, &kde_output_management_v2_interface, version, id);
	wl_resource_set_implementation(res, &impl, NULL, NULL);
}

static int stop(int fd, uint32_t events, void* data)
{
	(void)fd;
	(void)events;
	wl_display_terminate(data);
	return 0;
}

static void* run(void* display)
{
	wl_display_run(display);
	return NULL;
}

static void check(Scenario test)
{
	int fds[2];
	pthread_t thread;
	memset(&server, 0, sizeof(server));
	server.test = test;
	server.current = (Size){ 1920, 1080 };
	const uint32_t original = test == SECONDARY ? 12 : borrowed(test) ? 23 : 0;
	const uint32_t initialHead = borrowed(test) ? 12 : test == WRONG_SLOT ? 5 : 23;
	const BOOL scaled = test == SINGLE || test == PRE_SWAPPED_SCALE || test == REJECT_ORDER ||
	                    test == REJECT_RESTORE || test == EXTERNAL_SCALE;
	const wl_fixed_t sourceScale = wl_fixed_from_double(scaled ? 1.5 : 1.0);
	const wl_fixed_t initialScale = wl_fixed_from_double(test == PRE_SWAPPED_SCALE ? 1.25 : 1.0);
	server.physicalScale = sourceScale;
	server.initialScale = server.headScale = initialScale;
	server.physicalPriority = original;
	server.headPriority = initialHead;
	if (test == BORROW)
		server.custom = (List){ .count = 1, .sizes = { { 1280, 720 } } };
	struct wl_display* display = wl_display_create();
	assert(display && pipe(fds) == 0);
	struct wl_event_source* source = wl_event_loop_add_fd(wl_display_get_event_loop(display),
	                                                      fds[0], WL_EVENT_READABLE, stop, display);
	assert(source && wl_display_add_socket(display, "kde-mock") == 0);
	assert(wl_global_create(display, &kde_output_management_v2_interface, 19, NULL, bind_manager));
	struct wl_global* head = wl_global_create(display, &kde_output_device_v2_interface,
	                                          test == OLD ? 18 : 19, HEAD, bind_output);
	assert(head);
	assert(wl_global_create(display, &kde_output_device_v2_interface, 20, "DP-1", bind_output));
	if (test != SINGLE)
		assert(
		    wl_global_create(display, &kde_output_device_v2_interface, 19, "HDMI-1", bind_output));
	struct wl_listener added = { .notify = connected };
	const BOOL snapshot = test >= ORDER || test == OLD;
	if (snapshot)
	{
		wl_display_add_client_created_listener(display, &added);
		wl_display_set_global_filter(display, visible, head);
	}
	assert(pthread_create(&thread, NULL, run, display) == 0);

	PortalKdeMode state = { 0 };
	PortalKdeOrder order = { 0 };
	int expectedModeApplies = 0;
	int expectedOrderApplies = 0;
	if (snapshot)
		assert(portal_kde_snapshot(&order, "DP-1") ==
		       (test != DUPLICATE_PRIORITY && test != MISSING_PRIORITY));
	if (test == RESIZE)
	{
		assert(!portal_kde_mode(&state, "DP-1", 2752, 1976, FALSE));
		assert(!portal_kde_mode(&state, "Virtual-virtual-xdp-kde-other", 2752, 1976, FALSE));
		assert(!portal_kde_mode(&state, HEAD, 2751, 1976, FALSE));
		assert(!portal_kde_mode(&state, HEAD, 8192, 8192, FALSE));
		assert(!portal_kde_mode(&state, HEAD, 128, 720, FALSE));
		assert(portal_kde_mode(&state, HEAD, 1920, 1080, FALSE) && !state.changed);
		assert(portal_kde_mode(&state, HEAD, 2752, 1976, FALSE) && state.changed);
		assert(portal_kde_mode(&state, HEAD, 1976, 2752, FALSE));
		assert(portal_kde_mode(&state, HEAD, 1976, 2752, FALSE));
		PortalKdeMode stale = state;
		stale.uuid[0] = 'X';
		assert(!portal_kde_mode(&stale, HEAD, 0, 0, TRUE));
		assert(!portal_kde_mode(&state, HEAD, 2048, 1536, FALSE) && state.changed);
		assert(portal_kde_mode(&state, HEAD, 0, 0, TRUE));
		expectedModeApplies = 7;
	}
	else if (test == ORDER || test == SINGLE || test == SECONDARY || borrowed(test) ||
	         test == REJECT_RESTORE)
	{
		assert(order.count == (test == SINGLE ? 1U : 2U));
		assert(order.physical == (test == SECONDARY || borrowed(test) ? 1U : 0U));
		assert(order.scale == sourceScale);
		INT32 scale = 0;
		assert(!portal_kde_scale("DP-1", &scale));
		assert(!portal_kde_scale(HEAD, NULL));
		assert(portal_kde_scale(NULL, &scale) && scale == initialScale);
		PortalKdeOrder extra = { 0 };
		assert(!portal_kde_snapshot(&extra, "DP-1"));
		assert(!portal_kde_order(&extra, "DP-1", HEAD, FALSE));
		assert(!portal_kde_order(&order, "missing", HEAD, FALSE));
		assert(!portal_kde_order(&order, "DP-1", "HDMI-1", FALSE));
		assert(!portal_kde_order(&order, HEAD, HEAD, FALSE) && !order.changed);
		assert(portal_kde_mode(&state, HEAD, 2752, 2064, FALSE));
		assert(portal_kde_order(&order, "DP-1", HEAD, FALSE));
		assert(order.changed == (test != PRE_SWAPPED));
		assert(portal_kde_scale(HEAD, &scale) && scale == sourceScale);
		assert(portal_kde_mode(&state, HEAD, 2064, 2752, FALSE));
		assert(portal_kde_order(&order, "DP-1", HEAD, FALSE));
		assert(portal_kde_scale(HEAD, &scale) && scale == sourceScale);
		if (test == REJECT_RESTORE)
			assert(!portal_kde_order(&order, "DP-1", HEAD, TRUE) && order.changed);
		assert(portal_kde_order(&order, "DP-1", HEAD, TRUE) && !order.changed);
		assert(portal_kde_scale(HEAD, &scale) && scale == initialScale);
		assert(portal_kde_mode(&state, HEAD, 0, 0, TRUE));
		expectedModeApplies = 5;
		expectedOrderApplies = test == PRE_SWAPPED ? 0 : test == REJECT_RESTORE ? 3 : 2;
	}
	else if (test == REPLACED_OUTPUT || test == EXTERNAL_ORDER || test == EXTERNAL_SCALE)
	{
		assert(portal_kde_order(&order, "DP-1", HEAD, FALSE));
		assert(!portal_kde_order(&order, "DP-1", HEAD, FALSE));
		assert(!portal_kde_order(&order, "DP-1", HEAD, TRUE));
		expectedOrderApplies = 1;
	}
	else if (test == REJECT_ORDER)
	{
		assert(!portal_kde_order(&order, "DP-1", HEAD, FALSE) && order.changed);
		assert(portal_kde_order(&order, "DP-1", HEAD, TRUE) && !order.changed);
		expectedOrderApplies = 1;
	}
	else if (test == DUPLICATE_PRIORITY || test == MISSING_PRIORITY || test == WRONG_SLOT)
		assert(!portal_kde_order(&order, "DP-1", HEAD, FALSE) && !order.changed);
	else
	{
		assert(!portal_kde_mode(&state, HEAD, 2752, 1976, FALSE) && !state.changed);
		if (test == OLD)
			assert(!portal_kde_order(&order, "DP-1", HEAD, FALSE) && !order.changed);
		if (test == BORROW)
		{
			assert(portal_kde_mode(&state, HEAD, 1280, 720, FALSE) && state.borrowed);
			assert(!portal_kde_mode(&state, HEAD, 2752, 1976, FALSE));
			assert(portal_kde_mode(&state, HEAD, 0, 0, TRUE));
			expectedModeApplies = 2;
		}
	}
	assert(!state.changed);
	assert(write(fds[1], "x", 1) == 1 && pthread_join(thread, NULL) == 0);
	wl_event_source_remove(source);
	close(fds[0]);
	close(fds[1]);
	wl_display_destroy_clients(display);
	if (snapshot)
		wl_list_remove(&added.link);
	wl_display_destroy(display);
	assert(server.current.w == 1920 && server.current.h == 1080);
	assert(server.custom.count == (test == BORROW ? 1U : 0U));
	assert(server.applies == expectedModeApplies);
	assert(server.orderApplies == expectedOrderApplies);
	assert(server.scaleRequests == (scaled ? expectedOrderApplies : 0));
	if (test != EXTERNAL_ORDER && test != REPLACED_OUTPUT && test != EXTERNAL_SCALE)
	{
		assert(server.physicalPriority == original && server.headPriority == initialHead);
		assert(server.headScale == initialScale);
	}
}

int main(void)
{
	assert(portal_kde_logical(2752, wl_fixed_from_double(1.5)) == 1835);
	assert(portal_kde_logical(2064, wl_fixed_from_double(1.5)) == 1376);
	assert(portal_kde_logical(2752, wl_fixed_from_double(4.0 / 3)) == 2064);
	assert(portal_kde_logical(2752, 1) == 0);
	assert(portal_kde_logical(2752, 0) == 0);
	assert(portal_kde_logical(2752, -1) == 0);
	assert(portal_kde_logical(UINT32_MAX, wl_fixed_from_double(0.5)) == 0);
	assert(setenv("WAYLAND_DISPLAY", "kde-mock", 1) == 0);
	assert(unsetenv("WAYLAND_SOCKET") == 0);
	check(OLD);
	check(NO_CAP);
	check(RESIZE);
	check(BORROW);
	check(ORDER);
	check(SINGLE);
	check(SECONDARY);
	check(PRE_SWAPPED);
	check(PRE_SWAPPED_SCALE);
	check(WRONG_SLOT);
	check(DUPLICATE_PRIORITY);
	check(MISSING_PRIORITY);
	check(REJECT_ORDER);
	check(REJECT_RESTORE);
	check(REPLACED_OUTPUT);
	check(EXTERNAL_ORDER);
	check(EXTERNAL_SCALE);
	puts("PASS KWin virtual mode isolation, rotation, failure rollback and existing mode "
	     "preservation");
	puts("PASS Plasma screen order, fractional scale, live resize, rollback and conflicting "
	     "configuration");
	return 0;
}
