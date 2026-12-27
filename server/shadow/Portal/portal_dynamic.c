/* SPDX-License-Identifier: Apache-2.0 */
/* Only the portal owner may negotiate, replace, dispatch, or destroy a stream.
 * Physical authorization and the virtual monitor have independent sessions,
 * restore tokens, PipeWire remotes and input devices. */
#include <freerdp/config.h>
#include <freerdp/log.h>
#include <freerdp/server/server-common.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>
#include "portal_dynamic.h"
#include "portal_input.h"
#include "portal_mirror.h"
#include "portal_video.h"

#define TAG SERVER_TAG("shadow.portal.dynamic")

enum
{
	IDLE,
	APPROVE,
	RESIZE,
	RESTORE
};

struct portal_dynamic
{
	HANDLE done;
	volatile LONG command;
	UINT32 width, height;
	BOOL success;
	BOOL rollbackFailed;
};

/* This is the installed, application-specific window manager adapter. None of
 * the selectors supplied by RDP can select a command, monitor, or executable. */
static BOOL helper(const char* verb, const char* connector, const char* target, UINT32 w, UINT32 h,
                   char* answer)
{
	const char* path = getenv("FREERDP_SHADOW_DYNAMIC_HELPER");
	if (!path || *path != '/' || !connector || !*connector)
		return FALSE;
	char width[16], height[16];
	snprintf(width, sizeof(width), "%u", w);
	snprintf(height, sizeof(height), "%u", h);
	char* argv[] = {
		(char*)path, (char*)verb, (char*)connector, nullptr, nullptr, nullptr, nullptr
	};
	size_t pos = 3;
	if (target)
		argv[pos++] = (char*)target;
	if (w && h)
	{
		argv[pos++] = width;
		argv[pos++] = height;
	}
	posix_spawn_file_actions_t actions;
	if (posix_spawn_file_actions_init(&actions) != 0)
		return FALSE;
	pid_t pid = -1;
	int fd[2] = { -1, -1 };
	if (answer && (pipe2(fd, O_CLOEXEC | O_NONBLOCK) < 0 ||
	               posix_spawn_file_actions_adddup2(&actions, fd[1], STDOUT_FILENO) != 0))
		goto fail;
	if (posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0) != 0 ||
	    posix_spawn(&pid, path, &actions, nullptr, argv, environ) != 0)
		goto fail;
	posix_spawn_file_actions_destroy(&actions);
	if (fd[1] != -1)
		close(fd[1]);
	int status = 0;
	BOOL success = FALSE;
	const UINT64 end = GetTickCount64() + 5200;
	for (;;)
	{
		const pid_t done = waitpid(pid, &status, WNOHANG);
		if (done == pid)
		{
			success = WIFEXITED(status) && WEXITSTATUS(status) == 0;
			break;
		}
		if (done < 0 && errno != EINTR)
			break;
		if (GetTickCount64() >= end)
		{
			kill(pid, SIGKILL);
			while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
			{
			}
			break;
		}
		Sleep(10);
	}
	if (answer)
	{
		const ssize_t n = read(fd[0], answer, 255);
		close(fd[0]);
		if (n < 1 || n >= 255)
			return FALSE;
		answer[n] = '\0';
		answer[strcspn(answer, "\n")] = '\0';
		if (!*answer || strpbrk(answer, "\r\t/ "))
			return FALSE;
	}
	if (!success)
		WLog_WARN(TAG, "Desktop operation %s failed", verb);
	return success;
fail:
	posix_spawn_file_actions_destroy(&actions);
	if (fd[0] != -1)
		close(fd[0]);
	if (fd[1] != -1)
		close(fd[1]);
	return FALSE;
}

static BOOL configure(PortalShadow* p, PortalShadow* head)
{
	rdpShadowSubsystem* sub = &p->common;
	const PortalStream* stream = portal_session_stream(head->session);
	sub->inputBackend = stream->hyprland ? "virtual" : head->eis ? "EIS" : "portal";
	sub->captureWidth = head->width;
	sub->captureHeight = head->height;
	sub->logicalWidth = (UINT32)stream->width;
	sub->logicalHeight = (UINT32)stream->height;
	sub->monitors[0].right = (INT32)head->paddedWidth - 1;
	sub->monitors[0].bottom = (INT32)head->paddedHeight - 1;
	sub->virtualScreen = sub->monitors[0];
	portal_input_set_layout(p, head);
	return shadow_screen_resize(sub->server->screen);
}

static BOOL journal_present(void)
{
	const char* dir = getenv("XDG_RUNTIME_DIR");
	char path[PATH_MAX];
	if (!dir || *dir != '/')
		return FALSE;
	const int count = snprintf(path, sizeof(path), "%s/console-rdp-windows/layout.json", dir);
	if (count < 1 || (size_t)count >= sizeof(path))
		return FALSE;
	struct stat st = { 0 };
	return lstat(path, &st) == 0 || errno != ENOENT;
}

static BOOL restore(PortalShadow* p, PortalShadow* head)
{
	if (!head && !p->haveSnapshot && !journal_present())
		return TRUE;
	const PortalStream* src = portal_session_stream(p->session);
	BOOL orderRestored = TRUE;
	if (head)
	{
		portal_mirror_close(head->mirror);
		head->mirror = nullptr;
		portal_input_uninit(head);
		/* The original panel must reserve its work area again before KWin
		 * places normal and maximized windows back on the physical monitor. */
		if (src->kde && head->kdeOrder.changed)
		{
			const char* child = portal_session_stream(head->session)->connector;
			(void)portal_session_expect_head(p->session);
			(void)portal_session_expect_head(head->session);
			orderRestored = portal_kde_order(&head->kdeOrder, src->connector, child, TRUE) ||
			                portal_kde_order(&head->kdeOrder, src->connector, child, TRUE);
			if (!orderRestored)
				WLog_WARN(TAG, "Could not restore the Plasma output order");
		}
		/* Hyprland's head is owned by the helper, not by the portal. Stop
		 * screencopy and close the child grant before the helper can remove
		 * the output. A pending capture of a removed output disconnects
		 * XDPH and invalidates unrelated streams, including the fixed one. */
		if (src->hyprland)
		{
			portal_video_uninit(head);
			portal_session_close(head->session);
			head->session = nullptr;
		}
	}
	p->virtualOutput = nullptr;
	/* The KDE and GNOME grants own their outputs. Keep them alive until
	 * the original windows have moved back to the physical screen. */
	BOOL ok = (!p->haveSnapshot && !journal_present()) ||
	          helper("restore", src->connector, nullptr, 0, 0, nullptr);
	p->haveSnapshot = !ok;
	ok = ok && orderRestored;
	if (head)
	{
		if (head->kdeMode.changed)
		{
			/* Restore only the owned temporary output, while both grants are
			 * still live. The physical head may observe its geometry change. */
			(void)portal_session_expect_head(p->session);
			(void)portal_session_expect_head(head->session);
			const char* connector = portal_session_stream(head->session)->connector;
			/* An apply can finish after its acknowledgement times out.
			 * Reinspect the same output once before giving up the grant. */
			if (!portal_kde_mode(&head->kdeMode, connector, 0, 0, TRUE) &&
			    !portal_kde_mode(&head->kdeMode, connector, 0, 0, TRUE))
			{
				WLog_WARN(TAG, "Could not restore the temporary Plasma mode");
				ok = FALSE;
			}
		}
		portal_video_uninit(head);
		portal_session_close(head->session);
		free(head);
		if (!portal_session_retire_head(p->session))
			ok = FALSE;
	}
	if (p->common.server->screen && !InterlockedCompareExchange(&p->stopping, 0, 0) &&
	    !configure(p, p))
		ok = FALSE;
	return ok;
}

static BOOL valid(PortalShadow* p, PortalShadow* head)
{
	return !InterlockedCompareExchange(&p->stopping, 0, 0) &&
	       portal_session_dispatch(p->session, FALSE) && !portal_session_locked(p->session) &&
	       portal_session_dispatch(head->session, FALSE) && !portal_session_locked(head->session);
}

static BOOL failure(PortalShadow* p, const char* message)
{
	WLog_WARN(TAG, "%s", message);
	if (InterlockedCompareExchange(&p->dynamic->command, IDLE, IDLE) == APPROVE)
		p->common.dynamicApprovalError = message;
	return FALSE;
}

static BOOL mode(PortalShadow* p, PortalShadow* head, UINT32 w, UINT32 h)
{
	const PortalStream* child = portal_session_stream(head->session);
	if (!child->dynamic || !child->kde || !valid(p, head) ||
	    !portal_kde_mode(&head->kdeMode, child->connector, w, h, FALSE))
		return failure(p, "Plasma could not set an exact mode on the approved virtual display. "
		                  "Check KWin custom mode support.");
	return TRUE;
}

/* KWin advertises the pixel mode to PipeWire and the scaled logical
 * rectangle to xdg-output and EIS. Verify both before accepting input.
 * Other portals keep their existing one-to-one geometry checks. */
static BOOL commit_head(PortalShadow* p, PortalShadow* head, UINT32 w, UINT32 h, INT32 scale)
{
	if (portal_session_stream(head->session)->kde)
	{
		if (head->width != w || head->height != h)
			return FALSE;
		w = portal_kde_logical(w, scale);
		h = portal_kde_logical(h, scale);
		if (!w || !h)
			return FALSE;
	}
	return portal_session_commit_head(p->session, head->session, w, h);
}

static BOOL acquire(PortalShadow* p, PortalShadow* head, UINT32 w, UINT32 h, BOOL approve)
{
	const PortalStream* src = portal_session_stream(p->session);
	char path[PATH_MAX];
	const int n = snprintf(path, sizeof(path), "%s/dynamic", p->options.stateDir);
	if (n < 1 || (size_t)n >= sizeof(path) || (mkdir(path, 0700) < 0 && errno != EEXIST))
		return FALSE;
	char reserved[256] = { 0 };
	/* Approval only tests the portal. It must never move the Plasma shell. */
	if (src->kde && !approve && !portal_kde_snapshot(&head->kdeOrder, src->connector))
		return failure(p, "Could not identify the selected monitor in Plasma's output order.");
	if (!helper("snapshot", src->connector, nullptr, 0, 0, src->hyprland ? reserved : nullptr))
		return failure(p,
		               "Could not save the window layout. Check local window management access.");
	p->haveSnapshot = TRUE;
	if (!portal_session_expect_head(p->session))
		return FALSE;
	if (src->hyprland && !helper("create", src->connector, nullptr, w, h, nullptr))
		return FALSE;

	head->common.server = p->common.server;
	head->physical = p;
	head->wakeFd = p->wakeFd;
	head->options = p->options;
	head->options.dynamic = TRUE;
	head->options.authorize = approve;
	head->options.width = w;
	head->options.height = h;
	/* The original clipboard stays attached to its own approved bus. */
	head->options.clipboard = FALSE;
	head->options.nativeClipboard = FALSE;
	head->options.monitor = src->hyprland ? reserved : src->connector;
	head->options.stateDir = path;
	head->session = portal_session_open(&head->options);
	head->options.stateDir = nullptr;
	head->options.monitor = nullptr;
	if (!head->session)
		return failure(p, "The desktop portal could not open a persistent virtual display and "
		                  "input session. Check the local sharing prompt and portal support.");
	if (!valid(p, head))
		return failure(p, "The desktop locked or changed during virtual display setup.");
	if (!portal_video_init(head))
		return failure(p, "PipeWire could not negotiate the virtual display stream. Check "
		                  "compositor support for virtual screens.");
	INT32 scale = 256;
	/* A previous session may have left KWin a saved virtual scale. */
	if (src->kde && !portal_kde_scale(nullptr, &scale))
		return failure(p, "KWin did not report a unique virtual display scale.");
	if (head->fixedVirtual)
	{
		/* Confirm the newly added output on both connections before asking
		 * KWin to resize anything. Its initial pixels are never published. */
		if (!commit_head(p, head, head->width, head->height, scale) ||
		    !portal_session_expect_head(p->session) || !portal_session_expect_head(head->session))
			return failure(p, "Could not identify the temporary Plasma display unambiguously.");
		if (!mode(p, head, w, h))
			return FALSE;
		if (!portal_video_resize(head, w, h))
			return failure(p, "PipeWire did not switch to the requested Plasma display size.");
	}
	if (!commit_head(p, head, w, h, scale))
		return failure(p, "Virtual monitor geometry did not match the selected desktop.");
	if (src->kde && !approve)
	{
		const char* name = portal_session_stream(head->session)->connector;
		if (!valid(p, head) || !portal_session_expect_head(p->session) ||
		    !portal_session_expect_head(head->session) ||
		    !portal_kde_order(&head->kdeOrder, src->connector, name, FALSE) ||
		    !commit_head(p, head, w, h, head->kdeOrder.scale))
			return failure(p, "Could not move the Plasma desktop at the selected monitor's scale.");
	}
	if (!portal_input_init(head) || !portal_input_rebind(head))
		return failure(p, "Could not map remote input to the virtual display.");
	return valid(p, head);
}

static BOOL change(PortalShadow* p, UINT32 w, UINT32 h, BOOL approve)
{
	const PortalStream* src = portal_session_stream(p->session);
	PortalShadow* head = p->virtualOutput;
	const BOOL first = !head;
	const char* stage = "monitor setup";
	if (first)
	{
		head = calloc(1, sizeof(*head));
		if (!head)
			return FALSE;
		const BOOL ok = acquire(p, head, w, h, approve);
		if (!ok || approve)
		{
			if (!restore(p, head))
			{
				p->dynamic->rollbackFailed = !approve;
				return failure(p, "Could not restore the desktop after testing the virtual "
				                  "display. Check the Console RDP user service log.");
			}
			return ok;
		}
	}
	else
	{
		if (approve || !portal_session_expect_head(p->session) ||
		    !portal_session_expect_head(head->session) ||
		    !helper("resize", src->connector, nullptr, w, h, nullptr))
			goto rollback;
		stage = "Plasma virtual display mode";
		if (head->fixedVirtual)
		{
			if (!mode(p, head, w, h))
				goto rollback;
		}
		else if (src->kde && head->width == 1920 && head->height == 1080)
		{
			/* An initial 1080p request can match both a fixed and a
			 * negotiable source. Only switch paths if KWin accepts the
			 * mode on the verified child. Never continue after a partial apply. */
			const PortalStream* child = portal_session_stream(head->session);
			if (!child->dynamic || !child->kde || !valid(p, head))
				goto rollback;
			if (portal_kde_mode(&head->kdeMode, child->connector, w, h, FALSE))
				head->fixedVirtual = TRUE;
			else if (head->kdeMode.changed)
				goto rollback;
		}
		stage = "PipeWire format";
		if (!portal_video_resize(head, w, h))
			goto rollback;
		stage = "layout";
		if (!commit_head(p, head, w, h, head->kdeOrder.scale))
			goto rollback;
		stage = "input";
		if (!portal_input_rebind(head))
			goto rollback;
	}

	const char* name = portal_session_stream(head->session)->connector;
	if (src->kde && !first)
	{
		/* Verify the original order and scale after each live mode change. */
		stage = "Plasma desktop and panels";
		if (!valid(p, head) || !portal_kde_order(&head->kdeOrder, src->connector, name, FALSE))
			goto rollback;
	}
	stage = "window placement";
	if (!valid(p, head) || !helper("apply", src->connector, name, w, h, nullptr) || !valid(p, head))
		goto rollback;
	stage = "mirror";
	if (first)
	{
		head->mirror = portal_mirror_open(p->session, w, h);
		/* Mapping a fullscreen surface may have transferred keyboard focus.
		 * Reapply the original focused toplevel after the compositor maps it. */
		if (!head->mirror || !valid(p, head) ||
		    !helper("apply", src->connector, name, w, h, nullptr))
			goto rollback;
	}
	else if (!portal_mirror_resize(head->mirror, p->session, w, h))
		goto rollback;
	stage = "screen configuration";
	if (!valid(p, head) || !configure(p, head) || (first && !portal_input_center(head)))
		goto rollback;
	stage = "first frame";
	if (!portal_video_prime(head) || !valid(p, head))
		goto rollback;
	p->virtualOutput = head;
	return TRUE;
rollback:
	WLog_WARN(TAG, "Dynamic mode rollback during %s", stage);
	p->dynamic->rollbackFailed = !restore(p, head);
	return FALSE;
}

static BOOL request(rdpShadowSubsystem* sub, LONG op, UINT32 w, UINT32 h)
{
	PortalShadow* p = (PortalShadow*)sub;
	PortalDynamic* d = p->dynamic;
	if (!d || !p->thread || InterlockedCompareExchange(&p->stopping, 0, 0))
		return FALSE;
	/* Serialized by the server's desktop operation lock. The owner never waits
	 * for a peer callback while it is changing the stream. */
	d->width = w;
	d->height = h;
	(void)ResetEvent(d->done);
	if (InterlockedCompareExchange(&d->command, op, IDLE) != IDLE)
		return FALSE;
	HANDLE wait[2] = { d->done, p->thread };
	portal_shadow_wake(p);
	return WaitForMultipleObjects(2, wait, FALSE, INFINITE) == WAIT_OBJECT_0 && d->success;
}

static BOOL resize(rdpShadowSubsystem* sub, UINT32 w, UINT32 h)
{
	return request(sub, RESIZE, w, h);
}
static BOOL approve(rdpShadowSubsystem* sub)
{
	return request(sub, APPROVE, 1280, 720);
}
static BOOL recover(rdpShadowSubsystem* sub)
{
	if (request(sub, RESTORE, 0, 0))
		return TRUE;
	/* After session loss the owner may already have rolled back the
	 * display and exited. Never start a second restore concurrently. */
	PortalShadow* p = (PortalShadow*)sub;
	if (!InterlockedCompareExchange(&p->stopping, 0, 0))
		return FALSE;
	if (p->thread && WaitForSingleObject(p->thread, INFINITE) != WAIT_OBJECT_0)
		return FALSE;
	return !journal_present();
}

void portal_dynamic_process(PortalShadow* p)
{
	PortalDynamic* d = p->dynamic;
	const LONG op = InterlockedCompareExchange(&d->command, IDLE, IDLE);
	if (op == IDLE)
		return;
	const LONG dismissing = InterlockedExchange(&p->changing, 1);
	portal_input_disconnect(p);
	const BOOL released = portal_input_dispatch(p);
	PortalShadow* current = p->virtualOutput ? p->virtualOutput : p;
	if (op == RESTORE)
	{
		/* A failed resize immediately triggers a second restore from
		 * the server. Don't report success just because the head is gone. */
		d->success = restore(p, p->virtualOutput) && !d->rollbackFailed;
		d->rollbackFailed = FALSE;
	}
	else
		d->success = !dismissing && released && !portal_session_locked(p->session) &&
		             portal_video_dispatch(current, FALSE, FALSE) &&
		             change(p, d->width, d->height, op == APPROVE);
	const LONG changing = InterlockedExchange(&p->changing, dismissing && p->virtualOutput);
	const LONG command = InterlockedExchange(&d->command, IDLE);
	WINPR_UNUSED(changing);
	WINPR_UNUSED(command);
	(void)SetEvent(d->done);
}

void portal_dynamic_shutdown(PortalShadow* p)
{
	if (p->virtualOutput || p->haveSnapshot)
		(void)restore(p, p->virtualOutput);
}

BOOL portal_dynamic_init(PortalShadow* p)
{
	p->dynamic = calloc(1, sizeof(*p->dynamic));
	if (!p->dynamic)
		return FALSE;
	p->dynamic->done = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	if (!p->dynamic->done)
		return FALSE;
	p->common.DynamicResize = resize;
	p->common.DynamicApprove = approve;
	p->common.DynamicRestore = recover;
	return TRUE;
}

void portal_dynamic_uninit(PortalShadow* p)
{
	if (p->dynamic)
	{
		if (p->dynamic->done)
			(void)CloseHandle(p->dynamic->done);
		free(p->dynamic);
		p->dynamic = nullptr;
	}
}
