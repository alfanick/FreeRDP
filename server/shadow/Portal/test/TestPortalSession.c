/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <sys/stat.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "portal_session.h"
extern void test_native(PortalSession* session);

/* MockPortal emits the requested signal before replying. Only the display
 * hotplug goes through the separate Wayland event loop. */
static BOOL transition(PortalSession* s, const char* event)
{
	const BOOL unplug =
	    !strcmp(event, "unplug") || !strcmp(event, "hypr_lock") || !strcmp(event, "hypr_lost");
	assert(sd_bus_call_method(portal_session_bus(s), "org.freedesktop.portal.Desktop",
	                          "/org/freedesktop/portal/desktop", "org.example.MockPortal",
	                          "Transition", nullptr, nullptr, "so", event,
	                          portal_session_path(s)) >= 0);
	if (!strcmp(event, "virtual"))
		return TRUE;
	if (unplug)
	{
		struct pollfd f = { .fd = portal_session_wayland_fd(s), .events = POLLIN };
		assert(poll(&f, 1, 3000) > 0);
	}
	return portal_session_dispatch(s, unplug);
}

static void test_dynamic(PortalSession* physical, PortalSessionOptions opts)
{
	assert(mkdir("virtual", 0700) == 0);
	char path[512];
	assert(snprintf(path, sizeof(path), "%s/virtual", getenv("XDG_RUNTIME_DIR")) > 0);
	opts.dynamic = TRUE;
	opts.clipboard = FALSE;
	opts.stateDir = path;
	opts.width = 2752;
	opts.height = 1976;
	/* Remote connect cannot use the existing physical token or request a
	 * new virtual grant. Obtain it only from a local approval. */
	assert(!portal_session_open(&opts));
	for (int trial = 0; trial < 2; trial++)
	{
		opts.authorize = trial == 0;
		assert(portal_session_expect_head(physical));
		PortalSession* child = portal_session_open(&opts);
		assert(child);
		assert(transition(physical, "virtual"));
		assert(portal_session_commit_head(physical, child, 2752, 1976));
		const PortalStream* stream = portal_session_stream(child);
		assert(stream->dynamic && stream->width == 2752 && stream->height == 1976 &&
		       stream->x == 5120);
		assert(stream->devices == (dlsym(RTLD_DEFAULT, "ei_disconnect") ? 7 : 3));
		assert(!strcmp(stream->connector, "Virtual-3"));
		assert(!strcmp(portal_session_stream(physical)->connector, "DP-2"));
		portal_session_close(child);
		assert(transition(physical, "virtual"));
		assert(portal_session_retire_head(physical));
	}
	/* A virtual stream with only legacy Notify* may not control an
	 * unverified region. This must leave the existing physical grant intact. */
	opts.useEis = FALSE;
	assert(!portal_session_open(&opts));
	assert(portal_session_dispatch(physical, FALSE) && !portal_session_locked(physical));
}

int main(int argc, char** argv)
{
	assert(argc == 3 && getenv("WAYLAND_DISPLAY") &&
	       !strcmp(getenv("WAYLAND_DISPLAY"), "wayland-mock0"));
	const char* mode = argv[1];
	if (!strcmp(mode, "list"))
		return portal_session_list_monitors();

	int cancel[2];
	assert(!pipe(cancel));
	const BOOL native = !strncmp(mode, "hypr", 4);
	const PortalSessionOptions opts = { .monitor = argv[2],
		                                .hyprland = native,
		                                .nativeInput = strcmp(mode, "hypr_no_input") != 0,
		                                .nativeClipboard = strcmp(mode, "hypr_no_clipboard") != 0,
		                                .embedCursor = native || !strcmp(mode, "gnome_resumed"),
		                                .stateDir = getenv("XDG_RUNTIME_DIR"),
		                                .kde = !native && strncmp(mode, "gnome", 5) != 0,
		                                .touch = TRUE,
		                                .clipboard = strcmp(mode, "no_clipboard") != 0,
		                                .useEis = TRUE,
		                                .cancelFd = cancel[0] };
	const BOOL cancelled = !strcmp(mode, "cancel") || !strcmp(mode, "gnome_cancel");
	if (cancelled)
		assert(write(cancel[1], "!", 1) == 1);
	PortalSession* s = portal_session_open(&opts);
	if (!strcmp(mode, "dynamic"))
		test_dynamic(s, opts);
	close(cancel[0]);
	close(cancel[1]);
	if (!strcmp(mode, "denied") || !strcmp(mode, "gnome_wrong") || !strcmp(mode, "ambiguous") ||
	    !strcmp(mode, "hypr_no_input") || !strcmp(mode, "hypr_wrong") ||
	    !strcmp(mode, "hypr_unnamed") || !strcmp(mode, "hypr_no_lock") ||
	    !strcmp(mode, "hypr_denied"))
	{
		assert(!s && portal_session_denied());
		return 0;
	}
	if (cancelled || !strcmp(mode, "unavailable") || !strcmp(mode, "invalid_identity"))
	{
		assert(!s && !portal_session_denied());
		return 0;
	}

	const PortalStream* st = portal_session_stream(s);
	const BOOL single = !strcmp(mode, "single");
	assert(st && st->singleOutput == single && st->kde == opts.kde);
	assert(st->width == 2560 && st->height == 1440 && st->x == (single ? 0 : 2560));
	assert(st->hyprland == native && st->devices == (native ? 3 : 7) &&
	       st->cursorMode == (opts.embedCursor ? 2 : 4) &&
	       st->clipboard == (opts.clipboard && opts.nativeClipboard));
	assert(st->node == (single ? 57 : 68) && st->serial == UINT64_C(12345678901) + st->node);
	assert(!strcmp(st->connector, single ? "DP-1" : "DP-2"));
	const int pw = portal_session_take_pipewire_fd(s);
	const int ei = portal_session_take_eis_fd(s);
	assert(pw >= 0 && (fcntl(pw, F_GETFD) & FD_CLOEXEC) && portal_session_take_pipewire_fd(s) < 0);
	const BOOL expectEis = !native && strcmp(mode, "gnome_legacy") != 0 &&
	                       (single || dlsym(RTLD_DEFAULT, "ei_disconnect"));
	assert((ei >= 0) == expectEis && portal_session_take_eis_fd(s) < 0);
	close(pw);
	if (ei >= 0)
		close(ei);
	assert(!portal_session_locked(s));
	if (!strcmp(mode, "hypr"))
		test_native(s);
	if (!strcmp(mode, "hypr_no_clipboard"))
		assert(!portal_session_native(s)->clipboard);
	if (!strcmp(mode, "hypr_lock") || !strcmp(mode, "hypr_lost"))
	{
		assert(!transition(s, mode) && portal_session_locked(s));
		assert(portal_session_suspended(s) == !strcmp(mode, "hypr_lock"));
	}
	if (!strcmp(mode, "lock"))
	{
		assert(transition(s, "lock") && portal_session_locked(s));
		assert(transition(s, "unlock") && !portal_session_locked(s));
	}
	const BOOL suspend = !strcmp(mode, "gnome_suspend");
	if (suspend || !strcmp(mode, "gnome_revoke") || !strcmp(mode, "gnome_temporary") ||
	    !strcmp(mode, "gnome_query_error") || !strcmp(mode, "revoke") ||
	    !strcmp(mode, "hypr_revoke"))
	{
		assert(!transition(s, "revoke") && portal_session_locked(s));
		assert(portal_session_revoked(s) == !suspend && portal_session_suspended(s) == suspend);
	}
	if (!strcmp(mode, "unplug"))
	{
		assert(!transition(s, "unplug"));
		assert(!portal_session_revoked(s) && !portal_session_suspended(s));
	}
	portal_session_close(s);
	return 0;
}
