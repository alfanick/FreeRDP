/* SPDX-License-Identifier: Apache-2.0 */
/* Console RDP: a second accept socket, sharing the existing NLA and client limit.
 * Only the listener thread changes bindings. Never hold the stats lock while the
 * desktop owner is processing a request (it may be waiting for a frame ACK). */
#include <freerdp/config.h>
#include <freerdp/log.h>
#include <freerdp/settings.h>
#include <winpr/sysinfo.h>
#include <winpr/interlocked.h>
#include <winpr/synch.h>
#include "shadow.h"
#include "shadow_dynamic.h"
#include "shadow_fit.h"
#include "shadow_input.h"

#define TAG SERVER_TAG("shadow.dynamic")

#ifdef __linux__
#include <arpa/inet.h>
#include <net/if.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>

typedef struct shadow_dynamic
{
	CRITICAL_SECTION statsLock, operation;
	ShadowDynamicStats stats;
	rdpShadowServer* server;
	freerdp_listener* listener;
	int fd, lockFd;
	struct sockaddr_un path;
	HANDLE event;
	char binding[100];
	char *user, *domain;
	UINT64 deadline, started;
	BOOL owned;
} Dynamic;

ShadowDynamicStats shadow_dynamic_stats(const rdpShadowServer* server)
{
	Dynamic* d = server->dynamic;
	ShadowDynamicStats result = { .reason = "none" };
	if (d)
	{
		EnterCriticalSection(&d->statsLock);
		result = d->stats;
		LeaveCriticalSection(&d->statsLock);
	}
	return result;
}

static void listening(Dynamic* d, BOOL enabled)
{
	EnterCriticalSection(&d->statsLock);
	d->stats.listening = enabled;
	LeaveCriticalSection(&d->statsLock);
}

static void grace(Dynamic* d, UINT64 deadline)
{
	EnterCriticalSection(&d->statsLock);
	d->deadline = deadline;
	d->stats.grace = deadline != 0;
	LeaveCriticalSection(&d->statsLock);
}

/* operation is held. Keep a failed journal for a retry rather than replacing
 * it with a snapshot of a half-restored desktop. */
static BOOL restore(Dynamic* d)
{
	grace(d, 0);
	free(d->user);
	free(d->domain);
	d->user = d->domain = nullptr;
	if (!d->owned)
		return TRUE;
	rdpShadowSubsystem* sub = d->server->subsystem;
	BOOL ok = sub->DynamicRestore(sub);
	d->owned = !ok;
	EnterCriticalSection(&d->statsLock);
	d->stats.exact = FALSE;
	if (d->stats.aligned)
	{
		d->stats.aligned = FALSE;
		d->stats.reason = "none";
	}
	d->stats.failed = !ok;
	if (!ok)
	{
		d->stats.failures++;
		d->stats.reason = "restore_failed";
		WLog_ERR(TAG,
		         "Desktop restoration incomplete. Check the monitor layout and recovery journal.");
	}
	LeaveCriticalSection(&d->statsLock);
	return ok;
}

static void close_listener(Dynamic* d)
{
	listening(d, FALSE);
	if (d->listener)
	{
		d->listener->Close(d->listener);
		freerdp_listener_free(d->listener);
		d->listener = nullptr;
	}
	d->binding[0] = 0;
}

static const char* enable(Dynamic* d, const char* binding, BOOL approve)
{
	rdpShadowServer* server = d->server;
	rdpShadowSubsystem* sub = server->subsystem;
	char ip[46] = { 0 }, iface[16] = { 0 }, extra = 0;
	unsigned port = 0;
	if (!sub->DynamicResize || !sub->DynamicRestore)
		return "This desktop has no dynamic display provider";
	if (strlen(binding) >= sizeof(d->binding) ||
	    sscanf(binding, "%45[0-9a-fA-F.:] %5u %15[a-zA-Z0-9_.:-]%c", ip, &port, iface, &extra) !=
	        3 ||
	    port < 1024 || port > UINT16_MAX)
		return "Invalid dynamic address, port or interface";
	const BOOL same = d->listener && !strcmp(binding, d->binding);
	if (same && !(approve && sub->DynamicApprove))
		return nullptr;
	freerdp_listener* next = nullptr;
	if (!same)
	{
		next = freerdp_listener_new();
		if (!next)
			return "Cannot create dynamic listener";
		next->info = server;
		next->CheckPeerAcceptRestrictions = server->listener->CheckPeerAcceptRestrictions;
		next->PeerAccepted = server->listener->PeerAccepted;
		if (!server->OpenDynamic(next, ip, (UINT16)port, iface))
		{
			freerdp_listener_free(next);
			return "Cannot bind dynamic endpoint on the chosen local interface";
		}
	}
	if (approve && sub->DynamicApprove)
	{
		const BOOL busy = ArrayList_Count(server->clients) || shadow_dynamic_stats(server).grace;
		sub->dynamicApprovalError = nullptr;
		if (busy || !sub->DynamicApprove(sub))
		{
			if (next)
			{
				next->Close(next);
				freerdp_listener_free(next);
			}
			if (busy)
				return "Disconnect before approving a virtual display";
			return sub->dynamicApprovalError
			           ? sub->dynamicApprovalError
			           : "Virtual display setup failed. Check the Console RDP user service log.";
		}
	}
	if (!same)
	{
		close_listener(d);
		d->listener = next;
		memcpy(d->binding, binding, strlen(binding) + 1);
		listening(d, TRUE);
	}
	return nullptr;
}

static void disable(Dynamic* d)
{
	close_listener(d);
	wArrayList* clients = d->server->clients;
	ArrayList_Lock(clients);
	for (size_t i = 0; i < ArrayList_Count(clients); i++)
	{
		rdpShadowClient* c = ArrayList_GetItem(clients, i);
		if (c->dynamicPeer)
		{
			const LONG prior = InterlockedExchange(&c->dynamicClose, 1);
			WINPR_UNUSED(prior);
			(void)MessageQueue_PostQuit(c->MsgQueue, 0);
		}
	}
	ArrayList_Unlock(clients);
	EnterCriticalSection(&d->operation);
	if (d->deadline)
		(void)restore(d);
	LeaveCriticalSection(&d->operation);
}

static void command(Dynamic* d)
{
	char buf[160];
	struct sockaddr_un from = { 0 };
	socklen_t len = sizeof(from);
	const ssize_t n =
	    recvfrom(d->fd, buf, sizeof(buf), MSG_TRUNC | MSG_DONTWAIT, (struct sockaddr*)&from, &len);
	struct stat st = { 0 };
	if (n <= 0 || (size_t)n >= sizeof(buf) || memchr(buf, 0, (size_t)n) || len > sizeof(from) ||
	    from.sun_family != AF_UNIX || from.sun_path[0] != '/' ||
	    from.sun_path[sizeof(from.sun_path) - 1] || lstat(from.sun_path, &st) ||
	    !S_ISSOCK(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077))
		return;
	buf[n] = 0;
	const char* error = nullptr;
	if (!strncmp(buf, "yes ", 4))
		error = enable(d, buf + 4, TRUE);
	else if (!strcmp(buf, "no"))
		disable(d);
	else if (strcmp(buf, "status"))
		error = "Unknown dynamic command";
	char response[1024];
	const ShadowDynamicStats s = shadow_dynamic_stats(d->server);
	char angle[12] = "null";
	if (s.orientation != UINT32_MAX)
		snprintf(angle, sizeof(angle), "%" PRIu32, s.orientation);
	const int count =
	    error
	        ? snprintf(response, sizeof(response), "{\"error\":\"%s\"}", error)
	        : snprintf(response, sizeof(response),
	                   "{\"binding\":\"%s\",\"listening\":%s,\"exact\":%s,\"pending\":%s,"
	                   "\"grace\":%s,\"restore_failed\":%s,\"reason\":\"%s\","
	                   "\"requested_width\":%u,\"requested_height\":%u,\"resize_ms\":%" PRIu64
	                   ",\"resizes\":%" PRIu64 ",\"fallbacks\":%" PRIu64
	                   ",\"restore_failures\":%" PRIu64
	                   ",\"orientation\":%s,\"applied_width\":%u,\"applied_height\":%u,"
	                   "\"graphics_width\":%u,\"graphics_height\":%u,\"layouts\":%" PRIu64
	                   ",\"duplicates\":%" PRIu64 ",\"first_frame_ms\":%" PRIu64 "}",
	                   d->binding, s.listening ? "true" : "false", s.exact ? "true" : "false",
	                   s.pending ? "true" : "false", s.grace ? "true" : "false",
	                   s.failed ? "true" : "false", s.reason, s.width, s.height, s.elapsed,
	                   s.changes, s.fallbacks, s.failures, angle, s.appliedWidth, s.appliedHeight,
	                   s.graphicsWidth, s.graphicsHeight, s.layouts, s.duplicates, s.firstFrameMs);
	if (count > 0 && (size_t)count < sizeof(response))
		(void)sendto(d->fd, response, (size_t)count, MSG_DONTWAIT, (struct sockaddr*)&from, len);
}

void shadow_dynamic_start(rdpShadowServer* server)
{
	const char* path = getenv("XDG_RUNTIME_DIR");
	const char* enabled = getenv("FREERDP_SHADOW_DYNAMIC_CONTROL");
	struct stat st = { 0 };
	if (!enabled || strcmp(enabled, "1") || !server->OpenDynamic || !server->authentication ||
	    server->maxClientsConnected != 1 || !server->mayView || !server->mayInteract ||
	    !freerdp_settings_get_bool(server->settings, FreeRDP_NlaSecurity) || server->shareSubRect ||
	    !path || *path != '/' || lstat(path, &st) || !S_ISDIR(st.st_mode) ||
	    st.st_uid != geteuid() || (st.st_mode & 077))
		return;
	Dynamic* d = calloc(1, sizeof(*d));
	if (!d)
		return;
	d->server = server;
	d->fd = d->lockFd = -1;
	d->stats.reason = "none";
	d->stats.orientation = UINT32_MAX;
	InitializeCriticalSection(&d->operation);
	InitializeCriticalSection(&d->statsLock);
	server->dynamic = d;
	d->path.sun_family = AF_UNIX;
	const int n =
	    snprintf(d->path.sun_path, sizeof(d->path.sun_path), "%s/console-rdp-dynamic.sock", path);
	if (n < 0 || (size_t)n >= sizeof(d->path.sun_path))
		goto fail;
	char lock[128];
	snprintf(lock, sizeof(lock), "%s.lock", d->path.sun_path);
	d->lockFd = open(lock, O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_RDWR, 0600);
	if (d->lockFd < 0 || flock(d->lockFd, LOCK_EX | LOCK_NB))
		goto fail;
	if (lstat(d->path.sun_path, &st) == 0 &&
	    (!S_ISSOCK(st.st_mode) || st.st_uid != geteuid() || unlink(d->path.sun_path)))
		goto fail;
	d->fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (d->fd < 0 || bind(d->fd, (struct sockaddr*)&d->path, sizeof(d->path)) ||
	    chmod(d->path.sun_path, 0600))
		goto fail;
	d->event = CreateFileDescriptorEvent(nullptr, FALSE, FALSE, d->fd, WINPR_FD_READ);
	if (!d->event)
		goto fail;
	if (server->subsystem->DynamicRestore)
	{
		d->owned = TRUE;
		(void)restore(d);
	}
	const char* binding = getenv("FREERDP_SHADOW_DYNAMIC_BIND");
	if (binding && *binding)
	{
		const char* error = enable(d, binding, FALSE);
		if (error)
		{
			d->stats.reason = "bind_failed";
			WLog_WARN(TAG, "%s", error);
		}
	}
	return;
fail:
	WLog_WARN(TAG, "Cannot open private dynamic management endpoint");
	shadow_dynamic_stop(server);
}

DWORD shadow_dynamic_events(rdpShadowServer* server, HANDLE* events, DWORD available)
{
	Dynamic* d = server->dynamic;
	if (!d || !available)
		return 0;
	events[0] = d->event;
	return 1 +
	       (d->listener ? d->listener->GetEventHandles(d->listener, events + 1, available - 1) : 0);
}

DWORD shadow_dynamic_timeout(rdpShadowServer* server)
{
	Dynamic* d = server->dynamic;
	if (!d)
		return INFINITE;
	EnterCriticalSection(&d->statsLock);
	const UINT64 until = d->deadline;
	LeaveCriticalSection(&d->statsLock);
	if (until)
	{
		const UINT64 now = GetTickCount64();
		if (now >= until)
		{
			EnterCriticalSection(&d->operation);
			if (d->deadline && GetTickCount64() >= d->deadline)
				(void)restore(d);
			LeaveCriticalSection(&d->operation);
			return 0;
		}
		return (DWORD)(until - now);
	}
	/* A peer can enter the reconnect interval while accept is asleep. */
	return 1000;
}

void shadow_dynamic_dispatch(rdpShadowServer* server, DWORD index)
{
	Dynamic* d = server->dynamic;
	if (!d)
		return;
	if (!index)
		command(d);
	else if (d->listener && !d->listener->CheckFileDescriptor(d->listener))
		close_listener(d);
}

void shadow_dynamic_stop(rdpShadowServer* server)
{
	Dynamic* d = server->dynamic;
	if (!d)
		return;
	close_listener(d);
	(void)restore(d);
	if (d->event)
	{
		CloseHandle(d->event);
		unlink(d->path.sun_path);
	}
	if (d->fd >= 0)
		close(d->fd);
	if (d->lockFd >= 0)
		close(d->lockFd);
	DeleteCriticalSection(&d->operation);
	DeleteCriticalSection(&d->statsLock);
	server->dynamic = nullptr;
	free(d);
}

void shadow_dynamic_capture(rdpShadowClient* client)
{
	if (!client->dynamicPeer || client->requestedLayout)
		return;
	const rdpSettings* settings = client->context.settings;
	client->requestedLayout = TRUE;
	client->requestedWidth = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
	client->requestedHeight = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
	client->requestedMonitors = freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount);
}

static BOOL apply_layout(rdpShadowClient* client, UINT32 width, UINT32 height, UINT32 orientation,
                         BOOL initial)
{
	Dynamic* d = client->server->dynamic;
	if (!d || !client->dynamicPeer || !client->mayInteract || !client->mayView)
		return FALSE;
	EnterCriticalSection(&d->operation);
	const UINT64 start = GetTickCount64();
	const ShadowDynamicStats prev = shadow_dynamic_stats(client->server);
	if (!prev.listening || InterlockedCompareExchange(&client->dynamicClose, 0, 0))
	{
		LeaveCriticalSection(&d->operation);
		return FALSE;
	}
	/* DISP width/height are already pixel coordinates in the new orientation.
	 * Some clients always send orientation zero, including for portrait. */
	const BOOL reuse = (prev.exact || prev.aligned) && width == prev.width && height == prev.height;
	EnterCriticalSection(&d->statsLock);
	if (!initial)
		d->stats.layouts++;
	else
		d->stats.layouts = d->stats.duplicates = 0;
	if (initial || orientation != UINT32_MAX)
		d->stats.orientation = orientation;
	const BOOL repeatFit = width == prev.width && height == prev.height &&
	                       InterlockedCompareExchange(&client->fitSize, 0, 0) != 0;
	if (!initial && (reuse || repeatFit))
	{
		d->stats.duplicates++;
		LeaveCriticalSection(&d->statsLock);
		LeaveCriticalSection(&d->operation);
		return TRUE;
	}
	/* A frame queued before this point cannot finish a newer transaction.
	 * Never acquire the operation lock in the frame/capture path. */
	LONG prior = InterlockedExchange(&client->resizing, SHADOW_LAYOUT_APPLYING);
	prior = InterlockedIncrement(&client->layoutGeneration);
	d->started = start;
	d->stats.width = width;
	d->stats.height = height;
	d->stats.firstFrameMs = 0;
	d->stats.pending = TRUE;
	if (initial)
		d->stats.graphicsWidth = d->stats.graphicsHeight = 0;
	LeaveCriticalSection(&d->statsLock);
	if (!initial && !shadow_input_release_buttons(client))
		WLog_WARN(TAG, "Could not release all pointer buttons before resize");
	const BOOL valid = width >= 200 && height >= 200 && width <= 8192 && height <= 8192 &&
	                   !(width & 1) && (UINT64)width * height <= 16777216;
	rdpShadowSubsystem* sub = client->subsystem;
	BOOL matched = reuse;
	if (valid && !reuse)
	{
		d->owned = TRUE;
		matched = sub->DynamicResize(sub, width, height);
		if (matched)
		{
			rdpShadowSurface* surface = client->server->surface;
			EnterCriticalSection(&surface->lock);
			matched = surface->width == width && surface->height == height;
			LeaveCriticalSection(&surface->lock);
		}
	}
	const BOOL ok = matched || restore(d);
	BOOL fitted = FALSE;
	if (ok && valid && !matched)
		fitted = shadow_fit_set(client, width, height);
	else
		(void)shadow_fit_set(client, 0, 0);
	rdpShadowSurface* applied = client->server->surface;
	EnterCriticalSection(&applied->lock);
	/* An aligned mode owns a real, resized desktop. Its unscaled picture
	 * occupies all but a few pixels in the requested RDP surface. */
	const UINT32 cw = sub->captureWidth;
	const UINT32 ch = sub->captureHeight;
	const BOOL aligned = matched && cw && ch && (cw != width || ch != height);
	const UINT32 appliedWidth = aligned ? cw : applied->width;
	const UINT32 appliedHeight = aligned ? ch : applied->height;
	LeaveCriticalSection(&applied->lock);
	const UINT64 elapsed = GetTickCount64() - start;
	EnterCriticalSection(&d->statsLock);
	d->stats.elapsed = elapsed;
	d->stats.pending = ok;
	d->stats.appliedWidth = appliedWidth;
	d->stats.appliedHeight = appliedHeight;
	d->stats.exact = matched && !aligned;
	d->stats.aligned = aligned;
	if (ok)
		d->stats.reason = aligned   ? "aligned"
		                  : matched ? "none"
		                  : valid   ? "provider_rejected"
		                            : "unsupported_size";
	if (!matched)
		d->stats.fallbacks++;
	else if (!reuse)
		d->stats.changes++;
	LeaveCriticalSection(&d->statsLock);
	/* Publish both axes together for the pointer and RDPEI workers. Exact
	 * layouts need no client-side grid correction. */
	UINT32 input = 0;
	const char* grid = getenv("FREERDP_SHADOW_INPUT");
	if (!matched && !fitted && grid && width > 1 && height > 1 && width <= UINT16_MAX &&
	    height <= UINT16_MAX)
	{
		char size[32] = { 0 };
		snprintf(size, sizeof(size), "%ux%u", width, height);
		if (!strcmp(grid, size) || !strcmp(grid, "client"))
			input = (height << 16) | width;
	}
	prior = InterlockedExchange(&client->dynamicInput, (LONG)input);
	prior = InterlockedExchange(&client->resizing, SHADOW_LAYOUT_REPAINT);
	WINPR_UNUSED(prior);
	WLog_INFO(TAG, "Requested %ux%u: %s after %" PRIu64 " ms", width, height,
	          aligned   ? "aligned"
	          : matched ? "exact"
	          : fitted  ? "fitted fallback"
	          : ok      ? "fixed fallback"
	                    : "restoration failed",
	          elapsed);
	LeaveCriticalSection(&d->operation);
	/* Capture may already have consumed the only damage from the layout
	 * change. Explicitly wake it after publishing both dimensions. */
	return ok && (initial || shadow_client_refresh_request(client));
}

BOOL shadow_dynamic_layout(rdpShadowClient* client, UINT32 width, UINT32 height, UINT32 orientation)
{
	return apply_layout(client, width, height, orientation, FALSE);
}

void shadow_dynamic_frame(rdpShadowClient* client, LONG generation, UINT32 width, UINT32 height)
{
	Dynamic* d = client->server->dynamic;
	EnterCriticalSection(&d->statsLock);
	if (generation == InterlockedCompareExchange(&client->layoutGeneration, 0, 0) &&
	    InterlockedCompareExchange(&client->resizing, SHADOW_LAYOUT_STABLE,
	                               SHADOW_LAYOUT_REPAINT) == SHADOW_LAYOUT_REPAINT)
	{
		d->stats.graphicsWidth = width;
		d->stats.graphicsHeight = height;
		d->stats.firstFrameMs = GetTickCount64() - d->started;
		d->stats.pending = FALSE;
		WLog_INFO(TAG, "First frame sent at %ux%u after %" PRIu64 " ms", width, height,
		          d->stats.firstFrameMs);
	}
	LeaveCriticalSection(&d->statsLock);
}

BOOL shadow_dynamic_connect(rdpShadowClient* client)
{
	Dynamic* d = client->server->dynamic;
	if (!d)
		return !client->dynamicPeer;
	EnterCriticalSection(&d->operation);
	const char* user = client->dynamicUser;
	const char* domain = client->dynamicDomain;
	if (!domain)
		domain = "";
	const BOOL resume = d->deadline && GetTickCount64() < d->deadline && client->dynamicPeer &&
	                    d->user && user && !strcmp(user, d->user) &&
	                    !strcmp(domain, d->domain ? d->domain : "");
	BOOL ok = resume || restore(d);
	grace(d, 0);
	if (ok && client->dynamicPeer)
	{
		shadow_dynamic_capture(client);
		client->dynamicPrepared = TRUE;
		ok = apply_layout(client, client->requestedMonitors > 1 ? 0 : client->requestedWidth,
		                  client->requestedHeight, UINT32_MAX, TRUE);
	}
	LeaveCriticalSection(&d->operation);
	return ok;
}

void shadow_dynamic_disconnect(rdpShadowClient* client)
{
	Dynamic* d = client->server->dynamic;
	if (!d || !client->dynamicPrepared)
		return;
	EnterCriticalSection(&d->operation);
	EnterCriticalSection(&d->statsLock);
	d->stats.pending = FALSE;
	LeaveCriticalSection(&d->statsLock);
	(void)shadow_fit_set(client, 0, 0);
	if (d->owned && client->transportLost && client->dynamicUser && *client->dynamicUser &&
	    !client->context.disconnectUltimatum && shadow_dynamic_stats(client->server).listening &&
	    !InterlockedCompareExchange(&client->dynamicClose, 0, 0) &&
	    WaitForSingleObject(client->server->StopEvent, 0) == WAIT_TIMEOUT)
	{
		free(d->user);
		free(d->domain);
		d->user = client->dynamicUser;
		d->domain = client->dynamicDomain;
		client->dynamicUser = client->dynamicDomain = nullptr;
		grace(d, GetTickCount64() + 10000);
	}
	else
		(void)restore(d);
	LeaveCriticalSection(&d->operation);
}
#else
void shadow_dynamic_start(rdpShadowServer* server)
{
	(void)server;
}
void shadow_dynamic_stop(rdpShadowServer* server)
{
	(void)server;
}
DWORD shadow_dynamic_events(rdpShadowServer* server, HANDLE* events, DWORD available)
{
	(void)server;
	(void)events;
	(void)available;
	return 0;
}
DWORD shadow_dynamic_timeout(rdpShadowServer* server)
{
	(void)server;
	return INFINITE;
}
void shadow_dynamic_dispatch(rdpShadowServer* server, DWORD index)
{
	(void)server;
	(void)index;
}
void shadow_dynamic_capture(rdpShadowClient* client)
{
	(void)client;
}
BOOL shadow_dynamic_connect(rdpShadowClient* client)
{
	(void)client;
	return TRUE;
}
void shadow_dynamic_frame(rdpShadowClient* client, LONG generation, UINT32 width, UINT32 height)
{
	(void)client;
	(void)generation;
	(void)width;
	(void)height;
}
BOOL shadow_dynamic_layout(rdpShadowClient* client, UINT32 width, UINT32 height, UINT32 orientation)
{
	(void)orientation;
	(void)client;
	(void)width;
	(void)height;
	return FALSE;
}
void shadow_dynamic_disconnect(rdpShadowClient* client)
{
	(void)client;
}
ShadowDynamicStats shadow_dynamic_stats(const rdpShadowServer* server)
{
	(void)server;
	const ShadowDynamicStats s = { .reason = "none" };
	return s;
}
#endif
