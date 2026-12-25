/* SPDX-License-Identifier: Apache-2.0 */
/* Console RDP Wayland subsystem. Only the owner thread dispatches desktop
 * protocols. After initialization ownership passes to the event loop and
 * returns to the caller only after it has joined all peer threads. */
#include <freerdp/config.h>
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <freerdp/log.h>
#include <freerdp/server/server-common.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>

#include "portal_shadow.h"
#include "../shadow_scheduler.h"
#include "portal_input.h"
#include "portal_clipboard.h"
#include "portal_video.h"
#include "portal_mirror.h"
#include "portal_dynamic.h"

#define TAG SERVER_TAG("shadow.portal")

static volatile LONG denied;
static volatile LONG retry;

static void store(volatile LONG* field, LONG update)
{
	const LONG old = InterlockedExchange(field, update);
	WINPR_UNUSED(old);
}

BOOL portal_needs_retry(void)
{
	return InterlockedCompareExchange(&retry, 0, 0) != 0;
}

BOOL portal_needs_approval(void)
{
	return InterlockedCompareExchange(&denied, 0, 0) != 0;
}

static LONG value(volatile LONG* field)
{
	return InterlockedCompareExchange(field, 0, 0);
}

static BOOL is_setting(const char* key, const char* expected)
{
	const char* setting = getenv(key);
	return setting && !strcmp(setting, expected);
}

static BOOL desktop_has(const char* desktop, const char* name)
{
	while (desktop && *desktop)
	{
		const size_t len = strcspn(desktop, ":");
		if (len == strlen(name) && !strncasecmp(desktop, name, len))
			return TRUE;
		desktop = desktop[len] ? desktop + len + 1 : nullptr;
	}
	return FALSE;
}

BOOL portal_shadow_interactive(PortalShadow* p)
{
	return !value(&p->changing) && value(&p->interactive) > 0 && !value(&p->locked) &&
	       !value(&p->stopping);
}

void portal_shadow_wake(PortalShadow* p)
{
	while (eventfd_write(p->wakeFd, 1) < 0 && errno == EINTR)
	{
	}
}

/* No tokens, device identifiers or credentials cross this interface. */
static void report(PortalShadow* p, const char* state)
{
	const char* path = getenv("FREERDP_SHADOW_PORTAL_STATUS");
	if (!path || !*path)
		return;
	char* tmp = malloc(strlen(path) + sizeof(".XXXXXX"));
	if (!tmp)
		return;
	strcpy(tmp, path);
	strcat(tmp, ".XXXXXX");
	const int fd = mkstemp(tmp);
	if (fd >= 0)
	{
		const PortalStream* s = p->session ? portal_session_stream(p->session) : nullptr;
		const int written = dprintf(
		    fd,
		    "state=%s\nmonitor=%s\nwidth=%u\nheight=%u\nlogical_width=%d\nlogical_height=%d\n"
		    "input=%s\nclipboard=%d\ntouch=%d\n",
		    state, s ? s->connector : "", p->width, p->height, s ? s->width : 0, s ? s->height : 0,
		    s && s->hyprland ? "virtual"
		    : p->eis         ? "eis"
		                     : "portal",
		    p->clipboard != nullptr, s && (s->devices & 4) && p->common.touchBackend);
		if (close(fd) || written < 0 || rename(tmp, path))
			unlink(tmp);
	}
	free(tmp);
}

static BOOL activated(rdpShadowSubsystem* sub, rdpShadowClient* client)
{
	PortalShadow* p = (PortalShadow*)sub;
	if (value(&p->locked) || value(&p->stopping))
		return FALSE;
	/* Keyboard modifiers, buttons and touch slots belong to one seat. */
	if (client->mayInteract && InterlockedCompareExchange(&p->interactive, 1, 0) != 0)
	{
		WLog_WARN(TAG, "Another client is already controlling the desktop");
		return FALSE;
	}
	const LONG count = InterlockedIncrement(&p->active);
	WINPR_UNUSED(count);
	portal_shadow_wake(p);
	return TRUE;
}

static void deactivated(rdpShadowSubsystem* sub, rdpShadowClient* client)
{
	PortalShadow* p = (PortalShadow*)sub;
	if (client->mayInteract && InterlockedDecrement(&p->interactive) == 0)
		portal_input_disconnect(p);
	const LONG count = InterlockedDecrement(&p->active);
	WINPR_UNUSED(count);
	portal_shadow_wake(p);
}

static BOOL can_connect(rdpShadowSubsystem* sub, rdpShadowClient* client)
{
	PortalShadow* p = (PortalShadow*)sub;
	return client->mayView && sub->server->authentication && !value(&p->locked) &&
	       !value(&p->stopping);
}

static DWORD WINAPI run(LPVOID arg)
{
	PortalShadow* p = arg;
	sd_bus* bus = portal_session_bus(p->session);
	wMessageQueue* queue = p->common.MsgPipe->In;
	UINT64 dismissUntil = 0;
	shadow_capture_thread(p->common.server, TRUE);
	while (!value(&p->stopping))
	{
		PortalShadow* virtualHead = p->virtualOutput;
		sd_bus* virtualBus = virtualHead ? portal_session_bus(virtualHead->session) : nullptr;
		struct pollfd fds[] = {
			{ p->wakeFd, POLLIN, 0 },
			{ portal_session_wayland_fd(p->session), POLLIN, 0 },
			{ sd_bus_get_fd(bus), (short)sd_bus_get_events(bus), 0 },
			{ portal_input_fd(p), POLLIN, 0 },
			{ portal_video_fd(p), POLLIN, 0 },
			{ GetEventFileDescriptor(MessageQueue_Event(queue)), POLLIN, 0 },
			{ virtualHead ? portal_session_wayland_fd(virtualHead->session) : -1, POLLIN, 0 },
			{ virtualBus ? sd_bus_get_fd(virtualBus) : -1,
			  virtualBus ? (short)sd_bus_get_events(virtualBus) : 0, 0 },
			{ virtualHead ? portal_input_fd(virtualHead) : -1, POLLIN, 0 },
			{ virtualHead ? portal_video_fd(virtualHead) : -1, POLLIN, 0 }
		};
		int rc = poll(fds, ARRAYSIZE(fds), 500);
		if (rc < 0 && errno == EINTR)
			continue;
		if (rc < 0 || (fds[1].revents & (POLLHUP | POLLERR | POLLNVAL)) ||
		    !portal_session_dispatch(p->session, (fds[1].revents & POLLIN) != 0))
			break;
		if (fds[0].revents)
		{
			eventfd_t count = 0;
			(void)eventfd_read(p->wakeFd, &count);
		}
		if (value(&p->stopping))
			break;
		if (virtualHead &&
		    ((fds[6].revents & (POLLERR | POLLHUP | POLLNVAL)) ||
		     !portal_session_dispatch(virtualHead->session, (fds[6].revents & POLLIN) != 0) ||
		     portal_session_locked(virtualHead->session) || portal_session_locked(p->session)))
		{
			/* Lock or revocation withdraws both sessions. */
			break;
		}
		if (virtualHead && !dismissUntil && !portal_mirror_visible(virtualHead->mirror))
		{
			/* A local dismissal ends the controlling peer. Stop input and
			 * capture immediately, then wait for the peer's serialized restore
			 * after it leaves the encoder. Keep the physical grant alive only
			 * if this completes promptly, never when either grant is lost. */
			store(&p->changing, 1);
			portal_input_disconnect(p);
			if (value(&p->active) < 1 || !portal_input_dispatch(p) ||
			    !portal_video_dispatch(virtualHead, FALSE, FALSE) ||
			    shadow_client_boardcast_quit(p->common.server, 0) < 1)
				break;
			dismissUntil = GetTickCount64() + 2500;
		}
		portal_dynamic_process(p);
		if (dismissUntil)
		{
			if (p->virtualOutput && GetTickCount64() < dismissUntil)
				continue;
			if (p->virtualOutput || p->haveSnapshot)
				break;
			dismissUntil = 0;
		}
		if (!portal_session_dispatch(p->session, FALSE))
			break;
		const BOOL locked = portal_session_locked(p->session);
		if (locked && p->virtualOutput)
			break;
		if (InterlockedExchange(&p->locked, locked) != locked)
		{
			/* No compositor-independent unlock API or input bypass. When
			 * locked withdraw all redirections, including open drive handles. */
			if (locked)
			{
				portal_input_disconnect(p);
				const int closed = shadow_client_boardcast_quit(p->common.server, 0);
				WINPR_UNUSED(closed);
			}
			report(p, locked ? "locked" : "ready");
		}
		if (!portal_input_dispatch(p) || !portal_clipboard_dispatch(p))
			break;
		BOOL refresh = FALSE;
		wMessage message = WINPR_C_ARRAY_INIT;
		while (MessageQueue_Peek(queue, &message, TRUE))
		{
			if (message.id == SHADOW_MSG_IN_REFRESH_REQUEST_ID)
				refresh = TRUE;
			else if (message.id == WMQ_QUIT)
				store(&p->stopping, 1);
			else if (p->clipboard)
				portal_clipboard_message(p, &message);
			if (message.Free)
				message.Free(&message);
		}
		/* The inactive physical remote remains subscribed to PipeWire
		 * lifecycle notifications. Drain it without publishing its pixels. */
		if (!portal_clipboard_dispatch(p) ||
		    (p->virtualOutput && fds[4].revents && !portal_video_dispatch(p, FALSE, FALSE)) ||
		    !portal_video_dispatch(p->virtualOutput ? p->virtualOutput : p,
		                           !locked && (p->virtualOutput || value(&p->active) > 0), refresh))
			break;
	}

	if (!InterlockedExchange(&p->stopping, 1))
	{
		const BOOL suspended = portal_session_suspended(p->session);
		if (!suspended && portal_session_revoked(p->session))
			store(&denied, 1);
		else
			store(&retry, 1);
		p->failed = TRUE;
		report(p, suspended ? "locked" : portal_needs_approval() ? "denied" : "disconnected");
		WLog_WARN(TAG, "Desktop sharing session ended");
		(void)SetEvent(p->common.server->StopEvent);
	}
	portal_input_disconnect(p);
	(void)portal_input_dispatch(p);
	portal_dynamic_shutdown(p);
	shadow_capture_thread(p->common.server, FALSE);
	return 0;
}

static int portal_init(rdpShadowSubsystem* sub)
{
	PortalShadow* p = (PortalShadow*)sub;
	store(&denied, 0);
	store(&retry, 0);
	const char* desktop = getenv("XDG_CURRENT_DESKTOP");
	const BOOL hyprland = desktop_has(desktop, "Hyprland");
	const BOOL kde = !hyprland && desktop_has(desktop, "KDE");
	const BOOL gnome = desktop_has(desktop, "GNOME");
	if (!sub->server->authentication || (!kde && !gnome && !hyprland) || !getenv("WAYLAND_DISPLAY"))
	{
		WLog_ERR(TAG, "An authenticated KDE, GNOME or Hyprland Wayland session is required");
		goto fail;
	}
	const PortalSessionOptions options = {
		.kde = kde,
		.hyprland = hyprland,
		.nativeInput = is_setting("FREERDP_SHADOW_HYPRLAND_INPUT", "1"),
		.nativeClipboard = is_setting("FREERDP_SHADOW_HYPRLAND_CLIPBOARD", "1"),
		.touch = is_setting("FREERDP_SHADOW_TOUCH", "1"),
		.clipboard = is_setting("FREERDP_SHADOW_CLIPBOARD", "1") ||
		             is_setting("FREERDP_SHADOW_CLIPBOARD", "text") ||
		             is_setting("FREERDP_SHADOW_CLIPBOARD", "rich"),
		.useEis = TRUE,
		.embedCursor = !is_setting("FREERDP_SHADOW_CURSOR", "0"),
		.monitor = getenv("FREERDP_SHADOW_PORTAL_MONITOR"),
		.stateDir = getenv("FREERDP_SHADOW_PORTAL_STATE"),
		.cancelFd = GetEventFileDescriptor(sub->server->StopEvent)
	};
	report(p, "authorizing");
	p->options = options;
	p->session = portal_session_open(&options);
	if (!p->session)
	{
		if (portal_session_denied())
			store(&denied, 1);
		goto fail;
	}
	const PortalStream* stream = portal_session_stream(p->session);

	if (!portal_video_init(p) || !portal_input_init(p) || !portal_dynamic_init(p))
	{
		if (portal_session_revoked(p->session) && !portal_session_suspended(p->session))
			store(&denied, 1);
		goto fail;
	}
	p->locked = portal_session_locked(p->session);
	if (options.clipboard && stream->clipboard && !portal_clipboard_init(p))
		WLog_WARN(TAG, "Clipboard bridge unavailable");
	sub->captureBackend = hyprland      ? "Wayland (Hyprland)"
	                      : stream->kde ? "Wayland (KDE)"
	                                    : "Wayland (GNOME)";
	sub->inputBackend = hyprland ? "virtual" : p->eis ? "EIS" : "portal";
	sub->captureWidth = p->width;
	sub->captureHeight = p->height;
	sub->captureContent = p->content;
	sub->logicalWidth = (UINT32)stream->width;
	sub->logicalHeight = (UINT32)stream->height;
	sub->captureFrameRate = 60;
	sub->numMonitors = 1;
	sub->selectedMonitor = 0;
	sub->monitors[0].right = (INT32)p->paddedWidth - 1;
	sub->monitors[0].bottom = (INT32)p->paddedHeight - 1;
	sub->monitors[0].flags = 1;
	sub->virtualScreen = sub->monitors[0];
	return 1;
fail:
	p->failed = TRUE;
	report(p, portal_needs_approval() ? "denied" : "failed");
	return -1;
}

static int portal_start(rdpShadowSubsystem* sub)
{
	PortalShadow* p = (PortalShadow*)sub;
	report(p, value(&p->locked) ? "locked" : "ready");
	p->thread = CreateThread(nullptr, 0, run, p, 0, nullptr);
	if (!p->thread)
	{
		report(p, "failed");
		store(&retry, 1);
		return -1;
	}
	p->started = TRUE;
	return 1;
}

static int portal_stop(rdpShadowSubsystem* sub)
{
	PortalShadow* p = (PortalShadow*)sub;
	if (p->thread)
	{
		store(&p->stopping, 1);
		portal_shadow_wake(p);
		(void)WaitForSingleObject(p->thread, INFINITE);
		(void)CloseHandle(p->thread);
		p->thread = nullptr;
	}
	return 1;
}

static int portal_uninit(rdpShadowSubsystem* sub)
{
	PortalShadow* p = (PortalShadow*)sub;
	portal_stop(sub);
	if (p->started && !p->failed)
		report(p, "inactive");
	portal_dynamic_uninit(p);
	portal_clipboard_uninit(p);
	portal_input_uninit(p);
	portal_video_uninit(p);
	portal_session_close(p->session);
	p->session = nullptr;
	return 1;
}

static void portal_free(rdpShadowSubsystem* sub)
{
	PortalShadow* p = (PortalShadow*)sub;
	if (p)
	{
		close(p->wakeFd);
		free(p);
	}
}

static rdpShadowSubsystem* portal_new(void)
{
	PortalShadow* p = calloc(1, sizeof(*p));
	if (!p)
		return nullptr;
	p->wakeFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	if (p->wakeFd < 0)
	{
		free(p);
		return nullptr;
	}
	p->common.deferClipboard = TRUE;
	p->common.ClientConnect = can_connect;
	p->common.ClientActivated = activated;
	p->common.ClientDeactivated = deactivated;
	return &p->common;
}

/* The probe must never prompt or open a capture stream. /portal-monitors
 * provides the connector inventory. Only the approved stream sets geometry. */
static UINT32 probe(WINPR_ATTR_UNUSED MONITOR_DEF* monitors, WINPR_ATTR_UNUSED UINT32 max)
{
	return getenv("WAYLAND_DISPLAY") && is_setting("XDG_SESSION_TYPE", "wayland") ? 1 : 0;
}

FREERDP_ENTRY_POINT(WINPR_ATTR_NODISCARD const char* PortalShadowSubsystemName(void))
{
	return "portal";
}

FREERDP_ENTRY_POINT(
    WINPR_ATTR_NODISCARD int PortalShadowSubsystemEntry(RDP_SHADOW_ENTRY_POINTS* ep))
{
	ep->New = portal_new;
	ep->Free = portal_free;
	ep->Init = portal_init;
	ep->Uninit = portal_uninit;
	ep->Start = portal_start;
	ep->Stop = portal_stop;
	ep->EnumMonitors = probe;
	return 1;
}
