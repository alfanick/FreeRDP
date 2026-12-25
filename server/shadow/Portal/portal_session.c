/* SPDX-License-Identifier: Apache-2.0 */
/* XDG RemoteDesktop, ScreenCast and Clipboard for the logged-in Wayland session.
 * All D-Bus and display dispatch belongs to the subsystem thread. */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <systemd/sd-id128.h>
#include <unistd.h>
#include <wayland-client.h>

#include <winpr/sysinfo.h>
#include <freerdp/log.h>
#include "xdg-output-unstable-v1-client-protocol.h"
#include "hyprland-lock-notify-v1-client-protocol.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"
#include "wlr-data-control-unstable-v1-client-protocol.h"
#include "portal_session.h"

#define TAG SERVER_TAG("shadow.portal.session")
#define PORTAL "org.freedesktop.portal."
#define SERVICE PORTAL "Desktop"
#define DESKTOP "/org/freedesktop/portal/desktop"
#define REMOTE PORTAL "RemoteDesktop"
#define CAST PORTAL "ScreenCast"
#define CLIP PORTAL "Clipboard"
#define REGISTRY "org.freedesktop.host.portal.Registry"
#define APP_ID "io.github.alfanick.ConsoleRDP"
#define MAX_OUTPUTS 32
#define CONSENT_TIMEOUT_MS 180000u
#define DEV_KEYBOARD 1u
#define DEV_POINTER 2u
#define DEV_TOUCH 4u
#define SOURCE_MONITOR 1u
#define SOURCE_VIRTUAL 4u
#define RESTORE_TIMEOUT_MS 2500u
#define CURSOR_METADATA 4u
#define CURSOR_EMBEDDED 2u

typedef struct
{
	PortalSession* session;
	uint32_t global;
	struct wl_output* output;
	struct zxdg_output_v1* logical;
	int x, y, width, height;
	BOOL positioned, done;
	char name[256];
} PortalOutput;

struct portal_session
{
	struct wl_display* display;
	struct wl_registry* registry;
	struct zxdg_output_manager_v1* manager;
	PortalNative native;
	struct hyprland_lock_notifier_v1* notifier;
	struct hyprland_lock_notification_v1* notification;
	uint32_t seatName, pointerName, keyboardName, notifierName, clipboardName;
	PortalOutput outputs[MAX_OUTPUTS];
	size_t count;
	BOOL ready, changed, locked, closed, lost, clipboardRequested, registered;
	BOOL persisted, suspended;
	BOOL authorize, expecting, retiring;
	uint32_t owned;
	UINT32 targetWidth, targetHeight;
	sd_bus* bus;
	const char *locker, *lockPath;
	char path[256];
	int stateDir, cancelFd, pipewireFd, eisFd;
	const char* tokenName;
	PortalStream stream;
};

static _Thread_local BOOL lastDenied = FALSE;

static BOOL copy_string(char* out, size_t size, const char* src)
{
	if (!src || strlen(src) >= size)
		return FALSE;
	memcpy(out, src, strlen(src) + 1);
	return TRUE;
}

/* Use xdg-output's logical geometry. Neither the mode size nor wl_output's
 * integer scale describes a fractional-scale desktop. Any layout change
 * invalidates the input mapping until a new portal session is authorized. */
static void output_position(void* data, struct zxdg_output_v1* object, int32_t x, int32_t y)
{
	PortalOutput* o = data;
	(void)object;
	if (o->session->ready && !(o->session->expecting && o->global == o->session->owned) &&
	    ((x != o->x) || (y != o->y)))
		o->session->changed = TRUE;
	o->done = FALSE;
	o->x = x;
	o->y = y;
	o->positioned = TRUE;
}

static void output_size(void* data, struct zxdg_output_v1* object, int32_t width, int32_t height)
{
	PortalOutput* o = data;
	(void)object;
	if (o->session->ready && !(o->session->expecting && o->global == o->session->owned) &&
	    ((width != o->width) || (height != o->height)))
		o->session->changed = TRUE;
	o->done = FALSE;
	o->width = width;
	o->height = height;
}

static void output_name(void* data, struct zxdg_output_v1* object, const char* name)
{
	PortalOutput* o = data;
	(void)object;
	if (!*name || strpbrk(name, "\t\n\r") ||
	    (o->session->ready && o->name[0] && strcmp(o->name, name)) ||
	    !copy_string(o->name, sizeof(o->name), name))
		o->session->changed = TRUE;
}

static void output_done(void* data, struct zxdg_output_v1* object)
{
	((PortalOutput*)data)->done = TRUE;
	(void)object;
}

static void output_description(void* data, struct zxdg_output_v1* object, const char* desc)
{
	(void)data;
	(void)object;
	(void)desc;
}

static const struct zxdg_output_v1_listener output_listener = { .logical_position = output_position,
	                                                            .logical_size = output_size,
	                                                            .name = output_name,
	                                                            .done = output_done,
	                                                            .description = output_description };

static void native_locked(void* data, struct hyprland_lock_notification_v1* notification)
{
	PortalSession* s = data;
	(void)notification;
	s->locked = TRUE;
	/* Latch even a lock/unlock pair in the same dispatch. A new session
	 * must observe a local unlock before it can acquire another stream. */
	if (s->path[0])
		s->suspended = TRUE;
}

static void native_unlocked(void* data, struct hyprland_lock_notification_v1* notification)
{
	PortalSession* s = data;
	(void)notification;
	s->locked = FALSE;
}

static const struct hyprland_lock_notification_v1_listener native_lock_listener = {
	.locked = native_locked, .unlocked = native_unlocked
};

/* Bind managers only on explicit opt-in. Monitor enumeration never requests
 * input or clipboard privileges. A second seat makes the selection ambiguous. */
static void native_global(PortalSession* s, uint32_t name, const char* interface, uint32_t version)
{
	if (!strcmp(interface, wl_seat_interface.name))
	{
		if (s->seatName)
			s->changed = TRUE;
		else
		{
			s->seatName = name;
			s->native.seat = wl_registry_bind(s->registry, name, &wl_seat_interface, 1);
		}
	}
	else if (!s->notifier && !strcmp(interface, hyprland_lock_notifier_v1_interface.name))
	{
		s->notifierName = name;
		s->notifier = wl_registry_bind(s->registry, name, &hyprland_lock_notifier_v1_interface, 1);
	}
	else if (!s->native.keyboard &&
	         !strcmp(interface, zwp_virtual_keyboard_manager_v1_interface.name))
	{
		s->keyboardName = name;
		s->native.keyboard =
		    wl_registry_bind(s->registry, name, &zwp_virtual_keyboard_manager_v1_interface, 1);
	}
	else if (!s->native.pointer && version >= 2 &&
	         !strcmp(interface, zwlr_virtual_pointer_manager_v1_interface.name))
	{
		s->pointerName = name;
		s->native.pointer =
		    wl_registry_bind(s->registry, name, &zwlr_virtual_pointer_manager_v1_interface, 2);
	}
	else if (s->clipboardRequested && !s->native.clipboard &&
	         !strcmp(interface, zwlr_data_control_manager_v1_interface.name))
	{
		s->clipboardName = name;
		s->native.clipboard =
		    wl_registry_bind(s->registry, name, &zwlr_data_control_manager_v1_interface, 1);
	}
}

static void registry_global(void* data, struct wl_registry* registry, uint32_t name,
                            const char* interface, uint32_t version)
{
	PortalSession* s = data;
	if (!strcmp(interface, wl_output_interface.name))
	{
		if ((s->ready && (!s->expecting || s->owned)) || s->count >= MAX_OUTPUTS)
		{
			s->changed = TRUE;
			return;
		}
		PortalOutput* output = &s->outputs[s->count++];
		output->session = s;
		output->global = name;
		/* wl_output version 1 is adequate: xdg-output v2 has its own done event. */
		output->output = wl_registry_bind(registry, name, &wl_output_interface, 1);
		if (s->ready)
		{
			s->owned = name;
			if (!output->output ||
			    !(output->logical =
			          zxdg_output_manager_v1_get_xdg_output(s->manager, output->output)) ||
			    zxdg_output_v1_add_listener(output->logical, &output_listener, output) < 0)
				s->changed = TRUE;
		}
	}
	else if (!s->manager && version >= 2 &&
	         !strcmp(interface, zxdg_output_manager_v1_interface.name))
		s->manager = wl_registry_bind(registry, name, &zxdg_output_manager_v1_interface, 2);
	else if (s->stream.hyprland)
		native_global(s, name, interface, version);
}

static void registry_remove(void* data, struct wl_registry* registry, uint32_t name)
{
	PortalSession* s = data;
	(void)registry;
	if (s->stream.hyprland &&
	    (name == s->seatName || name == s->notifierName || name == s->keyboardName ||
	     name == s->pointerName || name == s->clipboardName))
		s->lost = TRUE;
	for (size_t i = 0; i < s->count; i++)
	{
		if (s->outputs[i].global != name)
			continue;
		/* Removing a pre-existing output, even during a transition, is never expected. */
		if (s->retiring && name == s->owned && i + 1 == s->count)
		{
			PortalOutput* output = &s->outputs[i];
			if (output->logical)
				zxdg_output_v1_destroy(output->logical);
			if (output->output)
				wl_output_destroy(output->output);
			*output = (PortalOutput){ 0 };
			s->count--;
			s->owned = 0;
			s->retiring = FALSE;
			break;
		}
		s->changed = TRUE;
	}
}

static const struct wl_registry_listener registry_listener = { .global = registry_global,
	                                                           .global_remove = registry_remove };

static BOOL output_init(PortalSession* s)
{
	s->display = wl_display_connect(nullptr);
	if (!s->display)
		return FALSE;
	s->registry = wl_display_get_registry(s->display);
	if (!s->registry || wl_registry_add_listener(s->registry, &registry_listener, s) < 0 ||
	    wl_display_roundtrip(s->display) < 0 || !s->manager || !s->count || s->changed)
		return FALSE;
	if (s->stream.hyprland)
	{
		if (!s->native.seat || !s->native.keyboard || !s->native.pointer || !s->notifier)
		{
			lastDenied = TRUE;
			WLog_ERR(TAG, "Hyprland requires one seat, virtual keyboard, virtual pointer v2 and "
			              "lock notifications");
			return FALSE;
		}
		s->native.display = s->display;
		s->notification = hyprland_lock_notifier_v1_get_lock_notification(s->notifier);
		/* Already-locked is sent before the roundtrip below completes. */
		if (!s->notification || hyprland_lock_notification_v1_add_listener(
		                            s->notification, &native_lock_listener, s) < 0)
			return FALSE;
	}

	for (size_t i = 0; i < s->count; i++)
	{
		PortalOutput* o = &s->outputs[i];
		if (!o->output)
			return FALSE;
		o->logical = zxdg_output_manager_v1_get_xdg_output(s->manager, o->output);
		if (!o->logical || zxdg_output_v1_add_listener(o->logical, &output_listener, o) < 0)
			return FALSE;
	}
	if (wl_display_roundtrip(s->display) < 0 || s->changed || s->lost)
		return FALSE;
	for (size_t i = 0; i < s->count; i++)
	{
		const PortalOutput* o = &s->outputs[i];
		if (!o->name[0] || !o->positioned || o->width <= 0 || o->height <= 0)
			return FALSE;
		for (size_t j = 0; j < i; j++)
		{
			if (!strcmp(o->name, s->outputs[j].name))
				return FALSE;
		}
	}
	s->ready = TRUE;
	s->stream.singleOutput = s->count == 1;
	return TRUE;
}

static void output_clear(PortalSession* s)
{
	if (s->notification)
		hyprland_lock_notification_v1_destroy(s->notification);
	if (s->notifier)
		hyprland_lock_notifier_v1_destroy(s->notifier);
	if (s->native.pointer)
		zwlr_virtual_pointer_manager_v1_destroy(s->native.pointer);
	if (s->native.keyboard)
		zwp_virtual_keyboard_manager_v1_destroy(s->native.keyboard);
	if (s->native.clipboard)
		zwlr_data_control_manager_v1_destroy(s->native.clipboard);
	if (s->native.seat)
		wl_seat_destroy(s->native.seat);
	for (size_t i = 0; i < s->count; i++)
	{
		PortalOutput* o = &s->outputs[i];
		if (o->logical)
			zxdg_output_v1_destroy(o->logical);
		if (o->output)
			wl_output_destroy(o->output);
	}
	if (s->manager)
		zxdg_output_manager_v1_destroy(s->manager);
	if (s->registry)
		wl_registry_destroy(s->registry);
	if (s->display)
		wl_display_disconnect(s->display);
}

static int order_outputs(const void* a, const void* b)
{
	const PortalOutput* left = *(const PortalOutput* const*)a;
	const PortalOutput* right = *(const PortalOutput* const*)b;
	if (left->x != right->x)
		return left->x < right->x ? -1 : 1;
	if (left->y != right->y)
		return left->y < right->y ? -1 : 1;
	return strcmp(left->name, right->name);
}

int portal_session_list_monitors(void)
{
	PortalSession s = { 0 };
	const BOOL ok = output_init(&s);
	if (ok)
	{
		const PortalOutput* sorted[MAX_OUTPUTS] = { 0 };
		for (size_t i = 0; i < s.count; i++)
			sorted[i] = &s.outputs[i];
		qsort(sorted, s.count, sizeof(*sorted), order_outputs);
		for (size_t i = 0; i < s.count; i++)
			printf("%s\t%dx%d\n", sorted[i]->name, sorted[i]->width, sorted[i]->height);
	}
	output_clear(&s);
	return ok ? 0 : 1;
}

static const PortalOutput* selected_output(const PortalSession* s, const char* name)
{
	if (!name || !strcmp(name, "auto"))
		return s->count == 1 ? &s->outputs[0] : nullptr;
	for (size_t i = 0; i < s->count; i++)
	{
		const PortalOutput* o = &s->outputs[i];
		if (strcmp(name, o->name))
			continue;
		/* A stream contains geometry, not the display connector. A mirrored
		 * pair would be indistinguishable even for a single GNOME stream. */
		for (size_t j = 0; j < s->count; j++)
		{
			const PortalOutput* other = &s->outputs[j];
			if (other != o && other->x == o->x && other->y == o->y && other->width == o->width &&
			    other->height == o->height)
				return nullptr;
		}
		return o;
	}
	return nullptr;
}

/* A restore token belongs to this application and the requested set of devices.
 * xdg-desktop-portal consumes it during SelectDevices or SelectSources. */
static BOOL valid_token(const char* token)
{
	sd_id128_t parsed;
	/* xdg-desktop-portal 1.22 uses xdp_generate_token() instead of UUIDs.
	 * Its 128 bits are encoded as unpadded D-Bus-safe base64. */
	if (!token)
		return FALSE;
	const size_t length = strlen(token);
	if (length == 22)
		return strspn(token, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") ==
		       length;
	return length == 36 && sd_id128_from_string(token, &parsed) == 0;
}

static BOOL open_state(PortalSession* s, const char* stateDir, char token[38])
{
	struct stat st = { 0 };
	if (!stateDir || *stateDir != '/')
		return FALSE;
	s->stateDir = open(stateDir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (s->stateDir < 0 || fstat(s->stateDir, &st) || st.st_uid != geteuid() ||
	    (st.st_mode & 0777) != 0700 || flock(s->stateDir, LOCK_EX | LOCK_NB))
		return FALSE;
	const int fd =
	    openat(s->stateDir, s->tokenName, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0)
		return errno == ENOENT;
	const BOOL ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
	                !(st.st_mode & 0077) && st.st_nlink == 1 &&
	                (st.st_size == 22 || st.st_size == 36) && read(fd, token, 37) == st.st_size &&
	                strlen(token) == (size_t)st.st_size && valid_token(token);
	close(fd);
	return ok;
}

static BOOL save_token(PortalSession* s, const char* token)
{
	if (!token || !*token)
		return unlinkat(s->stateDir, s->tokenName, 0) == 0 || errno == ENOENT;
	sd_id128_t id;
	char temporary[SD_ID128_STRING_MAX];
	if (!valid_token(token) || sd_id128_randomize(&id) < 0)
		return FALSE;
	sd_id128_to_string(id, temporary);
	const int fd = openat(s->stateDir, temporary, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
	if (fd < 0)
		return FALSE;
	const size_t length = strlen(token);
	const BOOL written = write(fd, token, length) == (ssize_t)length && fsync(fd) == 0;
	if (close(fd) || !written || renameat(s->stateDir, temporary, s->stateDir, s->tokenName))
	{
		unlinkat(s->stateDir, temporary, 0);
		return FALSE;
	}
	return fsync(s->stateDir) == 0;
}

static int session_closed(sd_bus_message* message, void* data, sd_bus_error* error)
{
	PortalSession* s = data;
	(void)message;
	(void)error;
	s->closed = TRUE;
	return 0;
}

static int active_changed(sd_bus_message* message, void* data, sd_bus_error* error)
{
	PortalSession* s = data;
	int active = 0;
	(void)error;
	if (sd_bus_message_read(message, "b", &active) <= 0)
		s->lost = TRUE;
	else
		s->locked = active;
	return 0;
}

static int owner_changed(sd_bus_message* message, void* data, sd_bus_error* error)
{
	PortalSession* s = data;
	(void)error;
	const char *name = nullptr, *oldOwner = nullptr, *newOwner = nullptr;
	if (sd_bus_message_read(message, "sss", &name, &oldOwner, &newOwner) > 0 && *oldOwner &&
	    (!strcmp(name, SERVICE) || (s->locker && !strcmp(name, s->locker))))
		s->lost = TRUE;
	return 0;
}

static BOOL query_lock(PortalSession* s, const char* path)
{
	sd_bus_message* reply = nullptr;
	int active = 0;
	const BOOL success = sd_bus_call_method(s->bus, s->locker, path, s->locker, "GetActive",
	                                        nullptr, &reply, "") >= 0 &&
	                     sd_bus_message_read(reply, "b", &active) > 0;
	sd_bus_message_unref(reply);
	if (success)
	{
		s->locked = active;
		s->lockPath = path;
	}
	return success;
}

static BOOL setup_bus(PortalSession* s)
{
	if (sd_bus_open_user(&s->bus) < 0 ||
	    sd_bus_set_method_call_timeout(s->bus, UINT64_C(10000000)) < 0)
		return FALSE;

	/* A plain systemd user unit has no desktop application ID. The dedicated
	 * portal connection must register its identity before any other portal RPC. */
	sd_bus_error error = SD_BUS_ERROR_NULL;
	if (sd_bus_call_method(s->bus, SERVICE, DESKTOP, REGISTRY, "Register", &error, nullptr,
	                       "sa{sv}", APP_ID, 0) < 0)
	{
		/* Portals before 1.19.4 have no host registry. Ask interactively on
		 * every start and never submit or persist a token under a generic ID. */
		const BOOL legacy = sd_bus_error_has_name(&error, SD_BUS_ERROR_UNKNOWN_METHOD) ||
		                    sd_bus_error_has_name(&error, SD_BUS_ERROR_UNKNOWN_INTERFACE);
		sd_bus_error_free(&error);
		if (!legacy)
		{
			WLog_ERR(TAG, "Could not register Console RDP's portal identity");
			return FALSE;
		}
		WLog_WARN(TAG, "Legacy portal without host registry, requesting temporary access");
	}
	else
		s->registered = TRUE;
	if (sd_bus_match_signal(s->bus, nullptr, "org.freedesktop.DBus", "/org/freedesktop/DBus",
	                        "org.freedesktop.DBus", "NameOwnerChanged", owner_changed, s) < 0)
		return FALSE;
	if (s->stream.hyprland)
		return s->notification != nullptr;
	s->locker = s->stream.kde ? "org.freedesktop.ScreenSaver" : "org.gnome.ScreenSaver";
	/* KDE exports two equivalent paths, but ActiveChanged can be emitted
	 * on either. Match the screen saver service and interface on both. */
	if (sd_bus_match_signal(s->bus, nullptr, s->locker, nullptr, s->locker, "ActiveChanged",
	                        active_changed, s) < 0)
		return FALSE;
	const BOOL watching = s->stream.kde ? (query_lock(s, "/ScreenSaver") ||
	                                       query_lock(s, "/org/freedesktop/ScreenSaver"))
	                                    : query_lock(s, "/org/gnome/ScreenSaver");
	if (!watching)
		WLog_ERR(TAG, "Screen lock monitoring unavailable");
	return watching;
}

BOOL portal_session_dispatch(PortalSession* s, BOOL waylandReadable)
{
	if (!s || !s->display || !s->bus || s->closed)
		return FALSE;
	/* The PipeWire negotiation loop also calls here. Drain lock events on
	 * that path before allowing the listener to start. */
	if (!waylandReadable)
	{
		struct pollfd fd = { wl_display_get_fd(s->display), POLLIN, 0 };
		if (poll(&fd, 1, 0) < 0 || (fd.revents & (POLLHUP | POLLERR | POLLNVAL)))
			return FALSE;
		waylandReadable = (fd.revents & POLLIN) != 0;
	}
	const int n =
	    waylandReadable ? wl_display_dispatch(s->display) : wl_display_dispatch_pending(s->display);
	if (n < 0 || (wl_display_flush(s->display) < 0 && errno != EAGAIN))
		return FALSE;
	int rc = 0;
	do
	{
		rc = sd_bus_process(s->bus, nullptr);
	} while (rc > 0 && !s->lost);
	if (s->changed)
		WLog_WARN(TAG, "Display layout changed, closing the current portal session");
	if (rc < 0 || s->changed || s->lost)
		return FALSE;
	if (s->stream.hyprland)
	{
		if (s->closed)
			s->suspended = FALSE; /* Revocation wins even if the desktop locked too. */
		return !s->closed && !s->suspended;
	}
	/* GNOME closes active sessions when locking, sometimes before reporting
	 * ActiveChanged. Confirm the lock outside the signal callback. A closure
	 * without a fresh positive response is a revocation, never a restart. */
	if (s->closed && !s->stream.kde && s->persisted && query_lock(s, s->lockPath) && s->locked)
		s->suspended = TRUE;
	return !s->closed;
}

static int response_received(sd_bus_message* message, void* data, sd_bus_error* error)
{
	sd_bus_message** response = data;
	(void)error;
	if (!*response)
		*response = sd_bus_message_ref(message);
	return 1;
}

static void close_object(PortalSession* s, const char* path, const char* interface)
{
	sd_bus_message* call = nullptr;
	if (s->bus && !s->lost && path && *path &&
	    sd_bus_message_new_method_call(s->bus, &call, SERVICE, path, interface, "Close") >= 0)
	{
		if (s->stream.hyprland && s->stream.dynamic && !strcmp(interface, PORTAL "Session"))
		{
			/* Fence outstanding capture requests before the external output
			 * owner tears down the virtual monitor. Bound shutdown if the
			 * portal itself is already gone. */
			if (sd_bus_call(s->bus, call, 500000, nullptr, nullptr) < 0)
				WLog_WARN(TAG, "Virtual capture close was not acknowledged");
		}
		else if (sd_bus_message_set_expect_reply(call, 0) >= 0)
			sd_bus_send(s->bus, call, nullptr);
	}
	sd_bus_message_unref(call);
}

static BOOL wait_events(PortalSession* s, int timeout)
{
	struct pollfd fds[] = {
		{ .fd = s->cancelFd, .events = POLLIN },
		{ .fd = sd_bus_get_fd(s->bus), .events = (short)sd_bus_get_events(s->bus) },
		{ .fd = wl_display_get_fd(s->display), .events = POLLIN },
	};
	const int rc = poll(fds, 3, timeout);
	if (rc < 0 && errno == EINTR)
		return TRUE;
	if (rc < 0 || fds[0].revents ||
	    ((fds[1].revents | fds[2].revents) & (POLLHUP | POLLERR | POLLNVAL)))
		return FALSE;
	return portal_session_dispatch(s, (fds[2].revents & POLLIN) != 0);
}

static BOOL wait_for_unlock(PortalSession* s)
{
	if (!wait_events(s, 0) || (!s->stream.hyprland && !query_lock(s, s->lockPath)))
		return FALSE;
	if (s->locked && s->stream.dynamic)
		return FALSE;
	if (s->locked)
		WLog_INFO(TAG, "Waiting for local screen unlock before portal authorization");
	while (s->locked)
	{
		/* No authorization timeout while locked. The stop fd remains active.
		 * Recheck the actual screen saver state before accepting an unlock. */
		if (!wait_events(s, 5000) || (!s->stream.hyprland && !query_lock(s, s->lockPath)))
			return FALSE;
	}
	return TRUE;
}

static BOOL wait_response(PortalSession* s, sd_bus_message** signal)
{
	const UINT64 start = GetTickCount64();
	const UINT64 timeout =
	    (s->stream.dynamic && !s->authorize) ? RESTORE_TIMEOUT_MS : CONSENT_TIMEOUT_MS;
	while (!*signal)
	{
		if (!portal_session_dispatch(s, FALSE))
			return FALSE;
		if (*signal)
			break;
		const UINT64 elapsed = GetTickCount64() - start;
		if (elapsed >= timeout || (s->stream.dynamic && s->locked))
		{
			lastDenied = TRUE;
			WLog_WARN(TAG, "Portal authorization timed out");
			return FALSE;
		}
		if (!wait_events(s, (int)(timeout - elapsed)))
			return FALSE;
	}
	return !s->lost && !s->closed;
}

typedef enum
{
	REQUEST_CREATE,
	REQUEST_DEVICES,
	REQUEST_SOURCES,
	REQUEST_START
} RequestStage;

static BOOL request_options(PortalSession* s, sd_bus_message* call, RequestStage stage,
                            const char* token, const char* restore)
{
	if (stage != REQUEST_CREATE && sd_bus_message_append(call, "o", s->path) < 0)
		return FALSE;
	if (stage == REQUEST_START && sd_bus_message_append(call, "s", "") < 0)
		return FALSE;
	if (sd_bus_message_open_container(call, 'a', "{sv}") < 0 ||
	    sd_bus_message_append(call, "{sv}", "handle_token", "s", token) < 0)
		return FALSE;
	switch (stage)
	{
		case REQUEST_CREATE:
			if (sd_bus_message_append(call, "{sv}", "session_handle_token", "s", token) < 0)
				return FALSE;
			break;
		case REQUEST_DEVICES:
			if (sd_bus_message_append(call, "{sv}", "types", "u", s->stream.devices) < 0)
				return FALSE;
			break;
		case REQUEST_SOURCES:
			/* KDE returns a composite of every monitor when multiple=false. */
			if (sd_bus_message_append(call, "{sv}", "types", "u",
			                          s->stream.dynamic && !s->stream.hyprland
			                              ? SOURCE_VIRTUAL
			                              : SOURCE_MONITOR) < 0 ||
			    sd_bus_message_append(call, "{sv}", "multiple", "b",
			                          (int)(s->stream.kde && !s->stream.dynamic)) < 0 ||
			    sd_bus_message_append(call, "{sv}", "cursor_mode", "u", s->stream.cursorMode) < 0)
				return FALSE;
			break;
		case REQUEST_START:
			break;
	}
	/* The creating portal owns the token. Never reuse a ScreenCast grant
	 * for a combined RemoteDesktop session, or vice versa. */
	if (s->registered && stage == (s->stream.hyprland ? REQUEST_SOURCES : REQUEST_DEVICES) &&
	    (sd_bus_message_append(call, "{sv}", "persist_mode", "u", 2u) < 0 ||
	     (restore && *restore &&
	      sd_bus_message_append(call, "{sv}", "restore_token", "s", restore) < 0)))
		return FALSE;
	return sd_bus_message_close_container(call) >= 0;
}

static sd_bus_message* request(PortalSession* s, RequestStage stage, const char* restore)
{
	static const char* const methods[] = { "CreateSession", "SelectDevices", "SelectSources",
		                                   "Start" };
	const char* method = methods[stage];
	const char* interface = stage == REQUEST_SOURCES || s->stream.hyprland ? CAST : REMOTE;
	sd_bus_message *call = nullptr, *reply = nullptr, *signal = nullptr;
	sd_bus_slot* slot = nullptr;
	sd_bus_error err = SD_BUS_ERROR_NULL;
	const char *unique = nullptr, *path = nullptr;
	char expected[256], sender[96], token[SD_ID128_STRING_MAX];
	sd_id128_t id;
	uint32_t code = 0;
	BOOL ok = FALSE;

	if (sd_bus_get_unique_name(s->bus, &unique) < 0 || unique[0] != ':' ||
	    !copy_string(sender, sizeof(sender), unique + 1) || sd_id128_randomize(&id) < 0)
		return nullptr;
	for (char* p = sender; *p; p++)
	{
		if (*p == '.')
			*p = '_';
	}
	sd_id128_to_string(id, token);
	snprintf(expected, sizeof(expected), DESKTOP "/request/%s/%s", sender, token);
	/* Subscribe before issuing the method, including the immediate restored
	 * response case. A private, unpredictable handle limits the match. */
	if (sd_bus_match_signal(s->bus, &slot, SERVICE, expected, PORTAL "Request", "Response",
	                        response_received, &signal) < 0 ||
	    sd_bus_message_new_method_call(s->bus, &call, SERVICE, DESKTOP, interface, method) < 0 ||
	    !request_options(s, call, stage, token, restore))
		goto out;
	if (sd_bus_call(s->bus, call, 0, &err, &reply) < 0)
	{
		if (sd_bus_error_has_name(&err, SD_BUS_ERROR_ACCESS_DENIED) ||
		    sd_bus_error_has_name(&err, PORTAL "Error.NotAllowed") ||
		    sd_bus_error_has_name(&err, PORTAL "Error.Cancelled"))
			lastDenied = TRUE;
		WLog_ERR(TAG, "Portal %s failed (%s)", method, err.name ? err.name : "D-Bus error");
		goto out;
	}
	if (sd_bus_message_read(reply, "o", &path) <= 0 || strcmp(path, expected))
		goto out;
	if (!wait_response(s, &signal))
	{
		close_object(s, path, PORTAL "Request");
		goto out;
	}
	if (sd_bus_message_rewind(signal, TRUE) < 0 || sd_bus_message_read(signal, "u", &code) <= 0)
		goto out;
	if (code)
	{
		lastDenied = TRUE;
		WLog_WARN(TAG, "Portal %s was declined or cancelled (response %u)", method, code);
		goto out;
	}
	ok = TRUE;
out:
	sd_bus_error_free(&err);
	sd_bus_message_unref(call);
	sd_bus_message_unref(reply);
	sd_bus_slot_unref(slot);
	if (!ok)
		return sd_bus_message_unref(signal);
	return signal;
}

static BOOL create_session(PortalSession* s)
{
	sd_bus_message* result = request(s, REQUEST_CREATE, nullptr);
	if (!result)
		return FALSE;
	/* session_handle is a string for historical reasons. */
	const char* path = nullptr;
	BOOL success = FALSE;
	const char* key = nullptr;
	const char* type = nullptr;
	if (sd_bus_message_enter_container(result, 'a', "{sv}") <= 0)
		goto out;
	while (sd_bus_message_enter_container(result, 'e', "sv") > 0)
	{
		if (sd_bus_message_read(result, "s", &key) <= 0)
			break;
		if (!strcmp(key, "session_handle"))
		{
			if (sd_bus_message_peek_type(result, nullptr, &type) > 0 && type &&
			    (!strcmp(type, "s") || !strcmp(type, "o")) &&
			    sd_bus_message_read(result, "v", type, &path) > 0 &&
			    !strncmp(path, DESKTOP "/session/", strlen(DESKTOP "/session/")) &&
			    sd_bus_object_path_is_valid(path) && copy_string(s->path, sizeof(s->path), path) &&
			    sd_bus_match_signal(s->bus, nullptr, SERVICE, s->path, PORTAL "Session", "Closed",
			                        session_closed, s) >= 0)
				success = TRUE;
			break;
		}
		if (sd_bus_message_skip(result, "v") < 0 || sd_bus_message_exit_container(result) < 0)
			break;
	}
out:
	sd_bus_message_unref(result);
	return success;
}

static BOOL select_resources(PortalSession* s, const char* token, BOOL clipboard)
{
	sd_bus_message* result = nullptr;
	if (!s->stream.hyprland)
	{
		result = request(s, REQUEST_DEVICES, token);
		if (!result)
			return FALSE;
		sd_bus_message_unref(result);
	}
	result = request(s, REQUEST_SOURCES, s->stream.hyprland ? token : nullptr);
	if (!result)
		return FALSE;
	sd_bus_message_unref(result);
	if (clipboard && !s->stream.hyprland)
	{
		s->clipboardRequested =
		    sd_bus_call_method(s->bus, SERVICE, DESKTOP, CLIP, "RequestClipboard", nullptr, nullptr,
		                       "oa{sv}", s->path, 0) >= 0;
		if (!s->clipboardRequested)
			WLog_WARN(TAG, "Clipboard portal unavailable");
	}
	return TRUE;
}

/* The compositor supplies logical geometry. PipeWire supplies the physical
 * pixel size independently, especially important with fractional scaling. */
static BOOL parse_stream(sd_bus_message* m, PortalStream* stream, BOOL* hasPosition, BOOL* hasSize)
{
	UINT32 source = SOURCE_MONITOR;
	if (sd_bus_message_read(m, "u", &stream->node) <= 0 || !stream->node ||
	    stream->node == UINT32_MAX || sd_bus_message_enter_container(m, 'a', "{sv}") <= 0)
		return FALSE;
	int rc = 0;
	while ((rc = sd_bus_message_enter_container(m, 'e', "sv")) > 0)
	{
		const char* key = nullptr;
		if (sd_bus_message_read(m, "s", &key) <= 0)
			return FALSE;
		if (!strcmp(key, "position"))
		{
			if (sd_bus_message_read(m, "v", "(ii)", &stream->x, &stream->y) <= 0)
				return FALSE;
			*hasPosition = TRUE;
		}
		else if (!strcmp(key, "size"))
		{
			if (sd_bus_message_read(m, "v", "(ii)", &stream->width, &stream->height) <= 0 ||
			    stream->width <= 0 || stream->height <= 0)
				return FALSE;
			*hasSize = TRUE;
		}
		else if (!strcmp(key, "source_type"))
		{
			if (sd_bus_message_read(m, "v", "u", &source) <= 0)
				return FALSE;
		}
		else if (!strcmp(key, "mapping_id"))
		{
			const char* mapping = nullptr;
			if (sd_bus_message_read(m, "v", "s", &mapping) <= 0 ||
			    !copy_string(stream->mapping, sizeof(stream->mapping), mapping))
				return FALSE;
		}
		else if (!strcmp(key, "pipewire-serial"))
		{
			if (sd_bus_message_read(m, "v", "t", &stream->serial) <= 0)
				return FALSE;
		}
		else if (sd_bus_message_skip(m, "v") < 0)
			return FALSE;
		if (sd_bus_message_exit_container(m) < 0)
			return FALSE;
	}
	return rc >= 0 && sd_bus_message_exit_container(m) >= 0 &&
	       source == (stream->dynamic ? SOURCE_VIRTUAL : SOURCE_MONITOR);
}

static BOOL select_stream(PortalSession* s, sd_bus_message* m, const PortalOutput* output)
{
	if (sd_bus_message_enter_container(m, 'v', "a(ua{sv})") <= 0 ||
	    sd_bus_message_enter_container(m, 'a', "(ua{sv})") <= 0)
		return FALSE;
	size_t count = 0;
	int rc = 0;
	while ((rc = sd_bus_message_enter_container(m, 'r', "ua{sv}")) > 0)
	{
		PortalStream candidate = { .dynamic = s->stream.dynamic && !s->stream.hyprland };
		BOOL hasPosition = FALSE, hasSize = FALSE;
		if (++count > MAX_OUTPUTS || !parse_stream(m, &candidate, &hasPosition, &hasSize) ||
		    sd_bus_message_exit_container(m) < 0)
			return FALSE;
		if (candidate.dynamic)
		{
			/* PipeWire negotiation creates the virtual monitor and determines its final
			 * dimensions. A portal may return no geometry, or a provisional 1920x1080. */
			if (count != 1 ||
			    !copy_string(s->stream.mapping, sizeof(s->stream.mapping), candidate.mapping))
				return FALSE;
			s->stream.node = candidate.node;
			s->stream.serial = candidate.serial;
			s->stream.singleOutput = FALSE;
			s->stream.width = (int)s->targetWidth;
			s->stream.height = (int)s->targetHeight;
			continue;
		}
		/* XDPH 1.5.0 identifies outputs by connector, but reports position
		 * (0,0) even on secondary displays and physical, not logical, size.
		 * Only xdg-output can supply geometry for virtual input here. */
		const BOOL named = s->stream.hyprland && candidate.mapping[0];
		if (s->stream.hyprland &&
		    (named ? strcmp(candidate.mapping, output->name) != 0 : !s->stream.singleOutput))
			return FALSE;
		if (!named && (!hasPosition || !hasSize) && !s->stream.singleOutput)
			return FALSE;
		if (!named && hasPosition && (candidate.x != output->x || candidate.y != output->y))
			continue;
		if (!named && hasSize &&
		    (candidate.width != output->width || candidate.height != output->height))
			continue;
		/* No index fallback: it might expose a different monitor after hotplug. */
		if (s->stream.node)
			return FALSE;
		s->stream.node = candidate.node;
		s->stream.serial = candidate.serial;
		s->stream.x = output->x;
		s->stream.y = output->y;
		s->stream.width = output->width;
		s->stream.height = output->height;
		if (!copy_string(s->stream.connector, sizeof(s->stream.connector), output->name) ||
		    !copy_string(s->stream.mapping, sizeof(s->stream.mapping), candidate.mapping))
			return FALSE;
	}
	return rc >= 0 && sd_bus_message_exit_container(m) >= 0 &&
	       sd_bus_message_exit_container(m) >= 0 && s->stream.node &&
	       (s->stream.kde && !s->stream.dynamic ? count == s->count : count == 1);
}

static BOOL start_session(PortalSession* s, const PortalOutput* output)
{
	sd_bus_message* result = request(s, REQUEST_START, nullptr);
	if (!result)
		return FALSE;
	const char* restore = nullptr;
	UINT32 granted = 0;
	int rc = 0;
	BOOL success = FALSE;
	if (sd_bus_message_enter_container(result, 'a', "{sv}") <= 0)
		goto out;
	while ((rc = sd_bus_message_enter_container(result, 'e', "sv")) > 0)
	{
		const char* key = nullptr;
		if (sd_bus_message_read(result, "s", &key) <= 0)
			goto out;
		if (!strcmp(key, "devices"))
		{
			if (sd_bus_message_read(result, "v", "u", &granted) <= 0)
				goto out;
		}
		else if (!strcmp(key, "clipboard_enabled"))
		{
			int enabled = 0;
			if (sd_bus_message_read(result, "v", "b", &enabled) <= 0)
				goto out;
			s->stream.clipboard = enabled && s->clipboardRequested;
		}
		else if (!strcmp(key, "restore_token"))
		{
			if (sd_bus_message_read(result, "v", "s", &restore) <= 0)
				goto out;
		}
		else if (!strcmp(key, "streams"))
		{
			if (!select_stream(s, result, output))
			{
				lastDenied = TRUE;
				WLog_ERR(TAG,
				         "Portal did not grant one unambiguous stream for the configured monitor");
				goto out;
			}
		}
		else if (sd_bus_message_skip(result, "v") < 0)
			goto out;
		if (sd_bus_message_exit_container(result) < 0)
			goto out;
	}
	if (rc < 0 || sd_bus_message_exit_container(result) < 0)
		goto out;
	if (s->stream.hyprland)
		s->stream.clipboard = s->clipboardRequested && s->native.clipboard;
	else
		s->stream.devices &= granted;
	if (!s->stream.node ||
	    (s->stream.devices & (DEV_KEYBOARD | DEV_POINTER)) != (DEV_KEYBOARD | DEV_POINTER))
	{
		lastDenied = TRUE;
		WLog_ERR(TAG, "Screen, keyboard and pointer permission are required");
		goto out;
	}
	if (!s->registered)
		restore = nullptr;
	if (!save_token(s, restore))
	{
		lastDenied = TRUE;
		WLog_ERR(TAG, "Could not persist the portal permission");
		goto out;
	}
	s->persisted = restore && *restore;
	if (!s->persisted)
		WLog_WARN(TAG, "Portal granted a temporary session. Another sign-in may need approval");
	success = TRUE;
out:
	sd_bus_message_unref(result);
	return success;
}

static int portal_fd(PortalSession* s, const char* interface, const char* method)
{
	sd_bus_message* reply = nullptr;
	int fd = -1, result = -1;
	if (sd_bus_call_method(s->bus, SERVICE, DESKTOP, interface, method, nullptr, &reply, "oa{sv}",
	                       s->path, 0) >= 0 &&
	    sd_bus_message_read(reply, "h", &fd) > 0)
		result = fcntl(fd, F_DUPFD_CLOEXEC, 3);
	sd_bus_message_unref(reply);
	return result;
}

static BOOL get_capabilities(PortalSession* s, const PortalSessionOptions* options)
{
	UINT32 devices = DEV_KEYBOARD | DEV_POINTER, modes = 0;
	if (sd_bus_get_property_trivial(s->bus, SERVICE, DESKTOP, CAST, "AvailableCursorModes", nullptr,
	                                'u', &modes) < 0 ||
	    (!s->stream.hyprland &&
	     sd_bus_get_property_trivial(s->bus, SERVICE, DESKTOP, REMOTE, "AvailableDeviceTypes",
	                                 nullptr, 'u', &devices) < 0))
		return FALSE;
	s->stream.devices = DEV_POINTER | DEV_KEYBOARD;
	/* A virtual display always creates a multi-monitor layout. On old
	 * libei versions omit touch on this grant only, so keyboard and mapped
	 * pointer still use EIS. Leave the physical session unchanged. */
	if (options->touch && (devices & DEV_TOUCH) &&
	    (!options->dynamic || dlsym(RTLD_DEFAULT, "ei_disconnect")))
		s->stream.devices |= DEV_TOUCH;
	if ((s->stream.devices & devices) != s->stream.devices)
		return FALSE;
	/* iPad touch mode can suppress native RDP pointer shapes. Ask the
	 * compositor to render its real cursor, including scale and hotspots. */
	if (options->dynamic && !(modes & CURSOR_EMBEDDED))
		return FALSE; /* The local copy must include the pointer. */
	if ((options->embedCursor || options->dynamic) && (modes & CURSOR_EMBEDDED))
		s->stream.cursorMode = CURSOR_EMBEDDED;
	else if (modes & CURSOR_METADATA)
		s->stream.cursorMode = CURSOR_METADATA;
	else if (modes & CURSOR_EMBEDDED)
		s->stream.cursorMode = CURSOR_EMBEDDED;
	else
		return FALSE;
	return TRUE;
}

PortalSession* portal_session_open(const PortalSessionOptions* options)
{
	lastDenied = FALSE;
	if (!options)
		return nullptr;
	if (options->hyprland && (!options->nativeInput || options->kde))
	{
		lastDenied = TRUE;
		WLog_ERR(TAG, "Hyprland remote control requires explicit local virtual input approval");
		return nullptr;
	}
	PortalSession* s = calloc(1, sizeof(*s));
	if (!s)
		return nullptr;
	s->stateDir = s->pipewireFd = s->eisFd = -1;
	s->cancelFd = options->cancelFd;
	s->stream.kde = options->kde;
	s->stream.dynamic = options->dynamic;
	s->authorize = options->authorize;
	s->targetWidth = options->width;
	s->targetHeight = options->height;
	s->stream.hyprland = options->hyprland;
	s->clipboardRequested = options->hyprland && options->clipboard && options->nativeClipboard;
	s->tokenName = options->hyprland ? "hyprland.token"
	               : options->kde    ? "kde.token"
	                                 : "gnome.token";

	char token[38] = { 0 };
	const PortalOutput* output = nullptr;
	if (!open_state(s, options->stateDir, token))
	{
		WLog_ERR(TAG, "Portal state must be a private, unlocked directory");
		goto fail;
	}
	if (options->dynamic && !options->authorize && !token[0])
	{
		WLog_WARN(TAG, "Dynamic display needs local approval");
		goto fail;
	}
	if (!output_init(s) || !(output = selected_output(s, options->monitor)))
	{
		WLog_ERR(TAG, "Configured Wayland output is missing or ambiguous");
		goto fail;
	}
	if (options->dynamic)
	{
		s->expecting = TRUE;
		if (options->hyprland)
			s->owned = output->global;
	}
	if (options->hyprland)
		s->native.output = output->output;
	if (!setup_bus(s) || !get_capabilities(s, options))
	{
		WLog_ERR(TAG, "Required Wayland portal capabilities unavailable");
		goto fail;
	}
	if (options->dynamic && !s->registered)
		goto fail;
	if (!wait_for_unlock(s) || !create_session(s) ||
	    !select_resources(s, token, options->clipboard) || !wait_for_unlock(s) ||
	    !start_session(s, output))
		goto fail;
	if (options->dynamic && !s->persisted)
	{
		WLog_WARN(TAG, "Dynamic display needs a restorable desktop grant");
		goto fail;
	}
	s->pipewireFd = portal_fd(s, CAST, "OpenPipeWireRemote");
	if (s->pipewireFd < 0)
	{
		WLog_ERR(TAG, "Portal failed to open the PipeWire remote");
		goto fail;
	}
	/* After a successful ConnectToEIS the portal forbids Notify* input.
	 * Require a stream mapping ID or known KWin output geometry first.
	 * libei through 1.2.1 rejects contacts outside ANY region on a device,
	 * making multi-monitor touch unusable. The fix shipped in 1.3, but
	 * libei has no version getter. Use the 1.4 ei_disconnect symbol as a
	 * conservative check on the loaded library, including distro upgrades. */
	const BOOL multiTouch = !s->stream.singleOutput && (s->stream.devices & DEV_TOUCH);
	if (!options->hyprland && options->useEis && (options->kde || s->stream.mapping[0]) &&
	    (!multiTouch || dlsym(RTLD_DEFAULT, "ei_disconnect")))
		s->eisFd = portal_fd(s, REMOTE, "ConnectToEIS");
	/* Notify* has no verifiable region for a virtual monitor. An
	 * unbound pointer could operate the physical desktop instead. */
	if (options->dynamic && !options->hyprland && s->eisFd < 0)
	{
		WLog_WARN(TAG, "Dynamic display requires mapped EIS input");
		goto fail;
	}
	if (!wait_events(s, 0))
		goto fail;
	WLog_INFO(TAG, "Wayland monitor %s, logical %dx%d, %s input, clipboard %s",
	          s->stream.connector[0] ? s->stream.connector : "virtual", s->stream.width,
	          s->stream.height,
	          options->hyprland ? "virtual"
	          : s->eisFd >= 0   ? "EIS"
	                            : "portal",
	          s->stream.clipboard ? "enabled" : "off");
	return s;
fail:
	if (portal_session_revoked(s))
		lastDenied = TRUE;
	else if (lastDenied)
		save_token(s, nullptr);
	portal_session_close(s);
	return nullptr;
}

void portal_session_close(PortalSession* s)
{
	if (!s)
		return;
	if (s->bus)
	{
		if (!s->closed)
			close_object(s, s->path, PORTAL "Session");
		sd_bus_flush_close_unref(s->bus);
	}
	if (s->pipewireFd >= 0)
		close(s->pipewireFd);
	if (s->eisFd >= 0)
		close(s->eisFd);
	if (s->stateDir >= 0)
	{
		if (portal_session_revoked(s))
			save_token(s, nullptr);
		close(s->stateDir);
	}
	output_clear(s);
	free(s);
}

BOOL portal_session_denied(void)
{
	return lastDenied;
}

BOOL portal_session_revoked(PortalSession* s)
{
	return s && s->closed && !s->suspended;
}

BOOL portal_session_suspended(PortalSession* s)
{
	return s && s->suspended;
}

BOOL portal_session_locked(PortalSession* s)
{
	return !s || s->lost || s->changed || s->closed || s->locked || s->suspended;
}

const PortalNative* portal_session_native(PortalSession* s)
{
	return s && s->stream.hyprland ? &s->native : nullptr;
}

sd_bus* portal_session_bus(PortalSession* s)
{
	return s ? s->bus : nullptr;
}

const char* portal_session_path(PortalSession* s)
{
	return s ? s->path : nullptr;
}

const PortalStream* portal_session_stream(PortalSession* s)
{
	return s ? &s->stream : nullptr;
}

int portal_session_take_pipewire_fd(PortalSession* s)
{
	if (!s)
		return -1;
	const int fd = s->pipewireFd;
	s->pipewireFd = -1;
	return fd;
}

int portal_session_take_eis_fd(PortalSession* s)
{
	if (!s)
		return -1;
	const int fd = s->eisFd;
	s->eisFd = -1;
	return fd;
}

int portal_session_wayland_fd(PortalSession* s)
{
	return s && s->display ? wl_display_get_fd(s->display) : -1;
}

struct wl_display* portal_session_display(PortalSession* s)
{
	return s ? s->display : nullptr;
}

struct wl_output* portal_session_output(PortalSession* s)
{
	const PortalOutput* o = s ? selected_output(s, s->stream.connector) : nullptr;
	return o ? o->output : nullptr;
}

BOOL portal_session_expect_head(PortalSession* s)
{
	if (!s || !portal_session_dispatch(s, FALSE) || portal_session_locked(s) || s->retiring)
		return FALSE;
	s->expecting = TRUE;
	return TRUE;
}

static const PortalOutput* owned_output(PortalSession* s)
{
	if (!s->owned || !s->expecting || !portal_session_dispatch(s, FALSE) ||
	    portal_session_locked(s))
		return nullptr;
	for (size_t i = 0; i < s->count; i++)
	{
		const PortalOutput* o = &s->outputs[i];
		if (o->global == s->owned && o->done && o->positioned && o->name[0] &&
		    o == selected_output(s, o->name))
			return o;
	}
	return nullptr;
}

/* Verify the single newly-created head independently on both compositor
 * connections. The original approved output and all other heads stay fixed.
 * Never infer the source from dimensions alone, including on a single screen. */
BOOL portal_session_commit_head(PortalSession* physical, PortalSession* child, UINT32 w, UINT32 h)
{
	const UINT64 deadline = GetTickCount64() + 1400;
	if (!physical || !child || !child->stream.dynamic || physical->stream.dynamic)
		return FALSE;
	while (GetTickCount64() < deadline)
	{
		if (!wait_events(physical, 5) || !wait_events(child, 5) ||
		    portal_session_locked(physical) || portal_session_locked(child))
			return FALSE;
		const PortalOutput* a = owned_output(physical);
		const PortalOutput* b = owned_output(child);
		if (!a || !b || physical->count != child->count || a->global != b->global ||
		    strcmp(a->name, b->name) || a->x != b->x || a->y != b->y || a->width != (int)w ||
		    a->height != (int)h || a->width != b->width || a->height != b->height)
			continue;
		if (child->stream.connector[0] && strcmp(child->stream.connector, b->name))
			return FALSE;
		if (!strcmp(physical->stream.connector, a->name))
			return FALSE;
		for (size_t i = 0; i < physical->count; i++)
		{
			const PortalOutput* o = &physical->outputs[i];
			if (o == a)
				continue;
			if ((INT64)o->x < (INT64)a->x + a->width && (INT64)a->x < (INT64)o->x + o->width &&
			    (INT64)o->y < (INT64)a->y + a->height && (INT64)a->y < (INT64)o->y + o->height)
				return FALSE;
		}
		child->stream.x = b->x;
		child->stream.y = b->y;
		child->stream.width = b->width;
		child->stream.height = b->height;
		child->stream.singleOutput = FALSE;
		physical->expecting = child->expecting = FALSE;
		return copy_string(child->stream.connector, sizeof(child->stream.connector), b->name);
	}
	WLog_WARN(TAG, "Virtual monitor did not match the authorized stream");
	return FALSE;
}

/* Called after the child session closes. Only the temporary head is allowed
 * to disappear. A hotplug of anything else still ends sharing. */
BOOL portal_session_retire_head(PortalSession* s)
{
	if (!s || !s->display)
		return FALSE;
	s->retiring = TRUE;
	const UINT64 deadline = GetTickCount64() + 1500;
	if (wl_display_roundtrip(s->display) < 0)
		return FALSE;
	s->expecting = FALSE;
	while (s->owned && GetTickCount64() < deadline)
	{
		struct pollfd fd = { .fd = wl_display_get_fd(s->display), .events = POLLIN };
		if (poll(&fd, 1, 30) > 0 && wl_display_dispatch(s->display) < 0)
			return FALSE;
	}
	s->retiring = FALSE;
	if (s->owned)
		s->changed = TRUE;
	return !s->changed && !s->lost;
}
