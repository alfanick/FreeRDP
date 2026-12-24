/* SPDX-License-Identifier: Apache-2.0 */
/* The mock compositor accepts only the protocol requests made by this test.
 * It has two outputs. Only DP-2 may be used for remote control. */
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <linux/input-event-codes.h>
#include <wayland-server.h>
#include "hyprland-lock-notify-v1-server-protocol.h"
#include "virtual-keyboard-unstable-v1-server-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-server-protocol.h"
#include "wlr-data-control-unstable-v1-server-protocol.h"

static struct wl_resource* notification;
static struct wl_global* notifier;
static int locked;
static int paste = -1;
static FILE* logFile;

static void destroy(struct wl_client* c, struct wl_resource* res)
{
	(void)c;
	wl_resource_destroy(res);
}

static void drop(struct wl_resource* res)
{
	if (res == notification)
		notification = NULL;
}

static const struct hyprland_lock_notification_v1_interface events = { .destroy = destroy };

static void watch(struct wl_client* c, struct wl_resource* mgr, uint32_t id)
{
	(void)mgr;
	notification = wl_resource_create(c, &hyprland_lock_notification_v1_interface, 1, id);
	wl_resource_set_implementation(notification, &events, NULL, drop);
	if (locked)
		hyprland_lock_notification_v1_send_locked(notification);
}

static int toggle(int sig, void* data)
{
	(void)sig;
	(void)data;
	locked = !locked;
	if (notification)
	{
		if (locked)
			hyprland_lock_notification_v1_send_locked(notification);
		else
			hyprland_lock_notification_v1_send_unlocked(notification);
	}
	return 0;
}

static int remove_notifier(int sig, void* data)
{
	(void)sig;
	(void)data;
	wl_global_destroy(notifier);
	notifier = NULL;
	return 0;
}

static void keymap(struct wl_client* c, struct wl_resource* res, uint32_t format, int32_t fd,
                   uint32_t size)
{
	(void)c;
	(void)res;
	char buf[10];
	assert(format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && size > sizeof(buf));
	assert(read(fd, buf, sizeof(buf)) == sizeof(buf) && !memcmp(buf, "xkb_keymap", sizeof(buf)));
	close(fd);
	fprintf(logFile, "map\n");
}

static void key(struct wl_client* c, struct wl_resource* res, uint32_t t, uint32_t code,
                uint32_t state)
{
	(void)c;
	(void)res;
	(void)t;
	assert(code == KEY_A || code == KEY_LEFTSHIFT || code == BTN_LEFT);
	fprintf(logFile, "%s %u\n", code == KEY_A ? "a" : code == BTN_LEFT ? "btn" : "shift", state);
}

static void modifiers(struct wl_client* c, struct wl_resource* res, uint32_t depressed,
                      uint32_t latched, uint32_t caps, uint32_t group)
{
	(void)c;
	(void)res;
	assert(!latched && !caps && !group);
	fprintf(logFile, "mods %u\n", depressed);
}

static const struct zwp_virtual_keyboard_v1_interface keyboard = {
	.keymap = keymap, .key = key, .modifiers = modifiers, .destroy = destroy
};

static void create_keyboard(struct wl_client* c, struct wl_resource* mgr, struct wl_resource* seat,
                            uint32_t id)
{
	(void)mgr;
	assert(seat && !locked);
	struct wl_resource* res = wl_resource_create(c, &zwp_virtual_keyboard_v1_interface, 1, id);
	wl_resource_set_implementation(res, &keyboard, NULL, NULL);
}

static void absolute(struct wl_client* c, struct wl_resource* res, uint32_t time, uint32_t x,
                     uint32_t y, uint32_t width, uint32_t height)
{
	(void)c;
	(void)res;
	(void)time;
	assert(width == 2560 && height == 1440 && x == 2559 && y == 1439);
	fprintf(logFile, "move\n");
}

static void frame(struct wl_client* c, struct wl_resource* res)
{
	(void)c;
	(void)res;
}

static void wheel(struct wl_client* c, struct wl_resource* res, uint32_t t, uint32_t axis,
                  wl_fixed_t distance, int32_t discrete)
{
	(void)c;
	(void)res;
	(void)t;
	assert(!axis && distance < 0 && discrete == -1);
	fprintf(logFile, "wheel\n");
}

static void source(struct wl_client* c, struct wl_resource* res, uint32_t type)
{
	(void)c;
	(void)res;
	assert(type == WL_POINTER_AXIS_SOURCE_WHEEL);
}

static const struct zwlr_virtual_pointer_v1_interface pointer = { .motion_absolute = absolute,
	                                                              .frame = frame,
	                                                              .button = key,
	                                                              .axis_discrete = wheel,
	                                                              .axis_source = source,
	                                                              .destroy = destroy };

static void create_pointer(struct wl_client* c, struct wl_resource* mgr, struct wl_resource* seat,
                           struct wl_resource* output, uint32_t id)
{
	(void)mgr;
	assert(!locked && seat && output && wl_resource_get_user_data(output));
	struct wl_resource* res = wl_resource_create(c, &zwlr_virtual_pointer_v1_interface, 2, id);
	wl_resource_set_implementation(res, &pointer, NULL, NULL);
}

static void receive(struct wl_client* c, struct wl_resource* res, const char* mime, int32_t fd)
{
	(void)c;
	(void)res;
	assert(!strcmp(mime, "text/plain") && write(fd, "host", 4) == 4);
	close(fd);
}

static void selection(struct wl_client* c, struct wl_resource* res, struct wl_resource* src)
{
	(void)c;
	(void)res;
	int fds[2];
	assert(!locked && src && !pipe(fds));
	zwlr_data_control_source_v1_send_send(src, "text/plain", fds[1]);
	close(fds[1]);
	paste = fds[0];
}

static const struct zwlr_data_control_device_v1_interface device = { .set_selection = selection,
	                                                                 .destroy = destroy };
static const struct zwlr_data_control_offer_v1_interface offer = { .receive = receive,
	                                                               .destroy = destroy };

static void create_device(struct wl_client* c, struct wl_resource* mgr, uint32_t id,
                          struct wl_resource* seat)
{
	(void)mgr;
	assert(!locked && seat);
	struct wl_resource* res = wl_resource_create(c, &zwlr_data_control_device_v1_interface, 1, id);
	wl_resource_set_implementation(res, &device, NULL, NULL);
	struct wl_resource* o = wl_resource_create(c, &zwlr_data_control_offer_v1_interface, 1, 0);
	wl_resource_set_implementation(o, &offer, NULL, NULL);
	zwlr_data_control_device_v1_send_data_offer(res, o);
	zwlr_data_control_offer_v1_send_offer(o, "text/plain");
	zwlr_data_control_offer_v1_send_offer(o, "image/png");
	zwlr_data_control_device_v1_send_selection(res, o);
}

static void offer_type(struct wl_client* c, struct wl_resource* res, const char* mime)
{
	(void)c;
	(void)res;
	assert(!strcmp(mime, "text/plain") || !strcmp(mime, "application/x-console-rdp-owner"));
}

static void check_paste(struct wl_resource* res)
{
	(void)res;
	char buf[4];
	assert(paste >= 0 && read(paste, buf, sizeof(buf)) == sizeof(buf) && !memcmp(buf, "peer", 4));
	close(paste);
	paste = -1;
	fprintf(logFile, "paste\n");
}

static const struct zwlr_data_control_source_v1_interface clipboard = { .offer = offer_type,
	                                                                    .destroy = destroy };

static void create_source(struct wl_client* c, struct wl_resource* mgr, uint32_t id)
{
	(void)mgr;
	struct wl_resource* res = wl_resource_create(c, &zwlr_data_control_source_v1_interface, 1, id);
	wl_resource_set_implementation(res, &clipboard, NULL, check_paste);
}

static const struct zwlr_data_control_manager_v1_interface clipManager = {
	.get_data_device = create_device, .create_data_source = create_source, .destroy = destroy
};
static const struct zwlr_virtual_pointer_manager_v1_interface pointerManager = {
	.create_virtual_pointer_with_output = create_pointer, .destroy = destroy
};
static const struct zwp_virtual_keyboard_manager_v1_interface keyManager = {
	.create_virtual_keyboard = create_keyboard
};
static const struct hyprland_lock_notifier_v1_interface lockManager = { .get_lock_notification =
	                                                                        watch,
	                                                                    .destroy = destroy };

typedef struct
{
	const struct wl_interface* interface;
	const void* impl;
} MockGlobal;

static void bind_manager(struct wl_client* c, void* data, uint32_t version, uint32_t id)
{
	MockGlobal* g = data;
	struct wl_resource* res = wl_resource_create(c, g->interface, version, id);
	wl_resource_set_implementation(res, g->impl, NULL, NULL);
}

void mock_native_init(struct wl_display* display)
{
	static MockGlobal managers[] = {
		{ &wl_seat_interface, NULL },
		{ &zwlr_data_control_manager_v1_interface, &clipManager },
		{ &zwlr_virtual_pointer_manager_v1_interface, &pointerManager },
		{ &zwp_virtual_keyboard_manager_v1_interface, &keyManager },
		{ &hyprland_lock_notifier_v1_interface, &lockManager },
	};
	logFile = fopen("native.log", "w");
	assert(logFile);
	setbuf(logFile, NULL);
	for (size_t i = 0; i < sizeof(managers) / sizeof(managers[0]); i++)
	{
		MockGlobal* g = &managers[i];
		notifier = wl_global_create(display, g->interface, g->interface->version, g, bind_manager);
		assert(notifier);
	}
	wl_event_loop_add_signal(wl_display_get_event_loop(display), SIGUSR2, toggle, NULL);
	wl_event_loop_add_signal(wl_display_get_event_loop(display), SIGRTMIN, remove_notifier, NULL);
}
