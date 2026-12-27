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
	BORROW
} Scenario;

/* Only the server thread uses this state until joined. */
static struct
{
	Scenario test;
	struct wl_resource *head, *modes[3];
	Size sizes[3], current, selected, pending;
	size_t modeCount;
	List custom, replacement;
	int applies;
	BOOL replace;
} server;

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
	kde_output_device_v2_send_scale(output, wl_fixed_from_int(1));
	kde_output_device_v2_send_name(output, data);
	if (strcmp(data, HEAD) == 0)
	{
		server.head = output;
		server.modeCount = 0;
		advertise(client);
	}
	kde_output_device_v2_send_uuid(output, data);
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

static void apply(struct wl_client* client, struct wl_resource* res)
{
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
	static const struct kde_output_configuration_v2_interface impl = {
		.mode = set_mode, .destroy = destroy, .set_custom_modes = set_custom, .apply = apply
	};
	struct wl_resource* res = wl_resource_create(client, &kde_output_configuration_v2_interface,
	                                             wl_resource_get_version(manager), id);
	wl_resource_set_implementation(res, &impl, NULL, NULL);
	server.replace = FALSE;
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
	if (test == BORROW)
		server.custom = (List){ .count = 1, .sizes = { { 1280, 720 } } };
	struct wl_display* display = wl_display_create();
	assert(display && pipe(fds) == 0);
	struct wl_event_source* source = wl_event_loop_add_fd(wl_display_get_event_loop(display),
	                                                      fds[0], WL_EVENT_READABLE, stop, display);
	assert(source && wl_display_add_socket(display, "kde-mock") == 0);
	assert(wl_global_create(display, &kde_output_management_v2_interface, 19, NULL, bind_manager));
	assert(wl_global_create(display, &kde_output_device_v2_interface, test == OLD ? 18 : 19, HEAD,
	                        bind_output));
	assert(wl_global_create(display, &kde_output_device_v2_interface, 20, "DP-1", bind_output));
	assert(pthread_create(&thread, NULL, run, display) == 0);

	PortalKdeMode state = { 0 };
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
	}
	else
	{
		assert(!portal_kde_mode(&state, HEAD, 2752, 1976, FALSE) && !state.changed);
		if (test == BORROW)
		{
			assert(portal_kde_mode(&state, HEAD, 1280, 720, FALSE) && state.borrowed);
			assert(!portal_kde_mode(&state, HEAD, 2752, 1976, FALSE));
			assert(portal_kde_mode(&state, HEAD, 0, 0, TRUE));
		}
	}
	assert(!state.changed);
	assert(write(fds[1], "x", 1) == 1 && pthread_join(thread, NULL) == 0);
	wl_event_source_remove(source);
	close(fds[0]);
	close(fds[1]);
	wl_display_destroy_clients(display);
	wl_display_destroy(display);
	assert(server.current.w == 1920 && server.current.h == 1080);
	assert(server.custom.count == (test == BORROW ? 1U : 0U));
	assert(server.applies == (test == RESIZE ? 7 : test == BORROW ? 2 : 0));
}

int main(void)
{
	assert(setenv("WAYLAND_DISPLAY", "kde-mock", 1) == 0);
	assert(unsetenv("WAYLAND_SOCKET") == 0);
	check(OLD);
	check(NO_CAP);
	check(RESIZE);
	check(BORROW);
	puts("PASS KWin virtual mode isolation, rotation, failure rollback and existing mode "
	     "preservation");
	return 0;
}
