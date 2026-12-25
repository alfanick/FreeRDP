/* SPDX-License-Identifier: Apache-2.0 */
/* Two physical 4K outputs sharing a fractional 150% logical scale. */
#include <wayland-server.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

#include "xdg-output-unstable-v1-server-protocol.h"

static struct wl_global *secondary, *dynamic;
static int virtualID;
extern void mock_native_init(struct wl_display* display);

static void output_bind(struct wl_client* c, void* data, uint32_t ver, uint32_t id)
{
	struct wl_resource* res = wl_resource_create(c, &wl_output_interface, ver, id);
	wl_resource_set_implementation(res, NULL, data, NULL);
	wl_output_send_geometry(res, 0, 0, 45, 80, WL_OUTPUT_SUBPIXEL_UNKNOWN, "Virtual", "Mock",
	                        WL_OUTPUT_TRANSFORM_NORMAL);
	wl_output_send_mode(res, WL_OUTPUT_MODE_CURRENT, 3840, 2160, 60000);
}

static void destroy(struct wl_client* c, struct wl_resource* res)
{
	(void)c;
	wl_resource_destroy(res);
}

static const struct zxdg_output_v1_interface impl = { .destroy = destroy };

static void get_xdg_output(struct wl_client* c, struct wl_resource* mgr, uint32_t id,
                           struct wl_resource* output)
{
	(void)mgr;
	struct wl_resource* res = wl_resource_create(c, &zxdg_output_v1_interface, 2, id);
	wl_resource_set_implementation(res, &impl, NULL, NULL);
	if (wl_resource_get_user_data(output) == &virtualID)
	{
		zxdg_output_v1_send_logical_position(res, 5120, 0);
		zxdg_output_v1_send_logical_size(res, 2752, 1976);
		zxdg_output_v1_send_name(res, "Virtual-3");
		zxdg_output_v1_send_done(res);
		return;
	}
	const int idx = wl_resource_get_user_data(output) ? 1 : 0;
	zxdg_output_v1_send_logical_position(res, idx * 2560, 0);
	zxdg_output_v1_send_logical_size(res, 2560, 1440);
	zxdg_output_v1_send_name(res, idx ? "DP-2" : "DP-1");
	zxdg_output_v1_send_done(res);
}

static const struct zxdg_output_manager_v1_interface mgr_impl = { .destroy = destroy,
	                                                              .get_xdg_output =
	                                                                  get_xdg_output };

static void mgr_bind(struct wl_client* c, void* data, uint32_t ver, uint32_t id)
{
	(void)data;
	struct wl_resource* res = wl_resource_create(c, &zxdg_output_manager_v1_interface, ver, id);
	wl_resource_set_implementation(res, &mgr_impl, NULL, NULL);
}

static int unplug(int sig, void* p)
{
	(void)p;
	(void)sig;
	if (secondary)
	{
		wl_global_destroy(secondary);
		secondary = NULL;
	}
	return 0;
}

static int toggle_virtual(int sig, void* data)
{
	(void)sig;
	if (dynamic)
	{
		wl_global_destroy(dynamic);
		dynamic = NULL;
	}
	else
		dynamic = wl_global_create(data, &wl_output_interface, 1, &virtualID, output_bind);
	return 0;
}

int main(void)
{
	struct wl_display* d = wl_display_create();
	if (!d || wl_display_add_socket(d, "wayland-mock0"))
		return 1;
	wl_global_create(d, &zxdg_output_manager_v1_interface, 2, NULL, mgr_bind);
	wl_global_create(d, &wl_output_interface, 1, NULL, output_bind);
	secondary = wl_global_create(d, &wl_output_interface, 1, &secondary, output_bind);
	mock_native_init(d);
	wl_event_loop_add_signal(wl_display_get_event_loop(d), SIGUSR1, unplug, NULL);
	wl_event_loop_add_signal(wl_display_get_event_loop(d), SIGRTMIN + 1, toggle_virtual, d);
	wl_display_run(d);
	return 0;
}
