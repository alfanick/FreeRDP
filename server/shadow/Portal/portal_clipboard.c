/* Modified by the Console RDP project, 2026. */
/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 *
 * Copyright 2026 Cong Zhang
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <freerdp/config.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <winpr/assert.h>
#include <winpr/crt.h>
#include <winpr/collections.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>
#include <freerdp/server/server-common.h>
#include <freerdp/log.h>

#include <signal.h>
#include "portal_clipboard.h"
#include "portal_data_control.h"

#define TAG SERVER_TAG("shadow.portal.clipboard")
#define SERVICE "org.freedesktop.portal.Desktop"
#define DESKTOP "/org/freedesktop/portal/desktop"
#define CLIPBOARD "org.freedesktop.portal.Clipboard"

struct portal_clipboard
{
	PortalShadow* owner;
	sd_bus* bus;
	const char* session;
	sd_bus_slot* selectionOwnerSlot;
	sd_bus_slot* selectionTransferSlot;
	wMessageQueue* clipboardJobs;
	HANDLE clipboardThread;
	HANDLE stopEvent;
	BOOL rich;
	PortalDataControl* native;
};

/* Session signals may have changed the lock state earlier in the same
 * dispatch cycle. Only the bus owner thread may access PortalSession. */
static BOOL session_active(PortalClipboard* c)
{
	return portal_shadow_interactive(c->owner) && !portal_session_locked(c->owner->session) &&
	       !portal_session_revoked(c->owner->session);
}

static BOOL allowed_mime(PortalClipboard* c, const char* mime)
{
	return c->rich || !strcmp(mime, "text/plain;charset=utf-8") || !strcmp(mime, "UTF8_STRING") ||
	       !strcmp(mime, "text/plain");
}

#define PORTAL_MSG_CLIPBOARD_OFFER 0x10001
#define PORTAL_MSG_CLIPBOARD_READ 0x10002
#define PORTAL_MSG_CLIPBOARD_PROVIDE 0x10003
#define PORTAL_MSG_CLIPBOARD_WRITE_DONE 0x10004
#define PORTAL_CLIPBOARD_STALL_MS 5000
#define PORTAL_CLIPBOARD_CALL_USEC (2ull * 1000ull * 1000ull)
#define PORTAL_CLIPBOARD_MAX_MIMES 64

typedef struct
{
	char** mimes; /* nullptr terminated */
	char* mime;
	UINT32 serial;
	BYTE* data;
	size_t size;
	BOOL ok;
	int fd;
} ClipboardJob;

static void portal_clipboard_job_free(ClipboardJob* job)
{
	if (!job)
		return;
	if (job->mimes)
	{
		for (char** mime = job->mimes; *mime; mime++)
			free(*mime);
	}
	free((void*)job->mimes);
	free(job->mime);
	free(job->data);
	if (job->fd >= 0)
		(void)close(job->fd);
	free(job);
}

WINPR_ATTR_MALLOC(portal_clipboard_job_free, 1)
static ClipboardJob* portal_clipboard_job_new(void)
{
	ClipboardJob* job = calloc(1, sizeof(ClipboardJob));
	if (job)
		job->fd = -1;
	return job;
}

static void portal_clipboard_message_free(wMessage* message)
{
	WINPR_ASSERT(message);
	portal_clipboard_job_free(message->context);
}

WINPR_ATTR_NODISCARD
static BOOL portal_clipboard_post(wMessageQueue* queue, UINT32 id, ClipboardJob* job)
{
	WINPR_ASSERT(queue);
	WINPR_ASSERT(job);

	wMessage message = WINPR_C_ARRAY_INIT;
	message.context = job;
	message.id = id;
	message.Free = portal_clipboard_message_free;
	if (MessageQueue_Dispatch(queue, &message))
		return TRUE;
	portal_clipboard_job_free(job);
	return FALSE;
}

/* The hooks of shadow_cliprdr.c: any thread, so the work goes to the subsystem's */
WINPR_ATTR_NODISCARD
static BOOL portal_clipboard_offer(rdpShadowSubsystem* subsystem, const char* const* mimeTypes,
                                   size_t count)
{
	WINPR_ASSERT(subsystem);
	WINPR_ASSERT(subsystem->MsgPipe);

	ClipboardJob* job = portal_clipboard_job_new();
	if (!job)
		return FALSE;

	job->mimes = (char**)calloc(count + 1, sizeof(char*));
	if (!job->mimes)
		goto fail;
	size_t accepted = 0;
	for (size_t x = 0; x < count; x++)
	{
		if (!allowed_mime(((PortalShadow*)subsystem)->clipboard, mimeTypes[x]))
			continue;
		job->mimes[accepted] = _strdup(mimeTypes[x]);
		if (!job->mimes[accepted++])
			goto fail;
	}
	return portal_clipboard_post(subsystem->MsgPipe->In, PORTAL_MSG_CLIPBOARD_OFFER, job);

fail:
	portal_clipboard_job_free(job);
	return FALSE;
}

WINPR_ATTR_NODISCARD
static BOOL portal_clipboard_read(rdpShadowSubsystem* subsystem, const char* mimeType)
{
	WINPR_ASSERT(subsystem);
	WINPR_ASSERT(subsystem->MsgPipe);
	WINPR_ASSERT(mimeType);

	ClipboardJob* job = portal_clipboard_job_new();
	if (!job)
		return FALSE;

	job->mime = _strdup(mimeType);
	if (!job->mime)
	{
		portal_clipboard_job_free(job);
		return FALSE;
	}
	return portal_clipboard_post(subsystem->MsgPipe->In, PORTAL_MSG_CLIPBOARD_READ, job);
}

WINPR_ATTR_NODISCARD
static BOOL portal_clipboard_provide(rdpShadowSubsystem* subsystem, UINT32 request,
                                     const BYTE* data, size_t size)
{
	WINPR_ASSERT(subsystem);
	WINPR_ASSERT(subsystem->MsgPipe);

	ClipboardJob* job = portal_clipboard_job_new();
	if (!job)
		return FALSE;

	job->serial = request;
	if (data)
	{
		job->data = malloc(size);
		if (!job->data)
		{
			portal_clipboard_job_free(job);
			return FALSE;
		}
		memcpy(job->data, data, size);
		job->size = size;
		job->ok = TRUE;
	}
	return portal_clipboard_post(subsystem->MsgPipe->In, PORTAL_MSG_CLIPBOARD_PROVIDE, job);
}

/* @return the pipe the portal answers with, ours to close, or -1 */
WINPR_ATTR_NODISCARD
static int portal_clipboard_call_for_fd(PortalClipboard* c, const char* method, const char* types,
                                        ...)
{
	WINPR_ASSERT(c);

	sd_bus_error err = SD_BUS_ERROR_NULL;
	sd_bus_message* call = nullptr;
	sd_bus_message* reply = nullptr;
	int fd = -1;

	if (sd_bus_message_new_method_call(c->bus, &call, SERVICE, DESKTOP, CLIPBOARD, method) < 0)
		return -1;

	if (sd_bus_message_append(call, "o", c->session) < 0)
	{
		sd_bus_message_unref(call);
		return -1;
	}
	va_list ap = WINPR_C_ARRAY_INIT;
	va_start(ap, types);
	const int appended = sd_bus_message_appendv(call, types, ap);
	va_end(ap);

	if ((appended >= 0) &&
	    (sd_bus_call(c->bus, call, PORTAL_CLIPBOARD_CALL_USEC, &err, &reply) >= 0) &&
	    (sd_bus_message_read(reply, "h", &fd) >= 0))
		fd = fcntl(fd, F_DUPFD_CLOEXEC, 3); /* the reply owns the fd */
	else
	{
		WLog_WARN(TAG, "clipboard: %s failed: %s", method, err.message ? err.message : "bad reply");
		fd = -1;
	}

	sd_bus_error_free(&err);
	sd_bus_message_unref(reply);
	sd_bus_message_unref(call);
	return fd;
}

static void portal_clipboard_write_done(PortalClipboard* c, UINT32 serial, BOOL ok)
{
	WINPR_ASSERT(c);
	if (c->native)
	{
		const int fd = portal_data_control_write(c->native, serial);
		if (fd >= 0)
			close(fd);
		return;
	}

	const int rc = sd_bus_call_method(c->bus, SERVICE, DESKTOP, CLIPBOARD, "SelectionWriteDone",
	                                  nullptr, nullptr, "oub", c->session, serial, ok ? 1 : 0);
	if (rc < 0)
	{
		char buffer[128] = WINPR_C_ARRAY_INIT;
		WLog_WARN(TAG, "clipboard: SelectionWriteDone failed: %s",
		          winpr_strerror(-rc, buffer, sizeof(buffer)));
	}
}

/* subsystem thread: a client's clipboard becomes the session's selection */
static void portal_clipboard_set_selection(PortalClipboard* c, const ClipboardJob* job)
{
	WINPR_ASSERT(c);
	WINPR_ASSERT(job);
	WINPR_ASSERT(job->mimes);
	if (c->native)
	{
		portal_data_control_offer(c->native, job->mimes);
		return;
	}

	sd_bus_error err = SD_BUS_ERROR_NULL;
	sd_bus_message* call = nullptr;

	/* without mime types, the portal ends the session's ownership */
	int rc =
	    sd_bus_message_new_method_call(c->bus, &call, SERVICE, DESKTOP, CLIPBOARD, "SetSelection");
	if (rc >= 0)
		rc = sd_bus_message_append(call, "o", c->session);
	if (rc >= 0)
		rc = sd_bus_message_open_container(call, 'a', "{sv}");
	if ((rc >= 0) && job->mimes[0])
	{
		rc = sd_bus_message_open_container(call, 'e', "sv");
		if (rc >= 0)
			rc = sd_bus_message_append(call, "s", "mime_types");
		if (rc >= 0)
			rc = sd_bus_message_open_container(call, 'v', "as");
		if (rc >= 0)
			rc = sd_bus_message_append_strv(call, job->mimes);
		if (rc >= 0)
			rc = sd_bus_message_close_container(call);
		if (rc >= 0)
			rc = sd_bus_message_close_container(call);
	}
	if (rc >= 0)
		rc = sd_bus_message_close_container(call);
	if (rc >= 0)
		rc = sd_bus_call(c->bus, call, PORTAL_CLIPBOARD_CALL_USEC, &err, nullptr);
	if (rc < 0)
	{
		char buffer[128] = WINPR_C_ARRAY_INIT;
		WLog_WARN(TAG, "clipboard: SetSelection failed: %s",
		          err.message ? err.message : winpr_strerror(-rc, buffer, sizeof(buffer)));
	}

	sd_bus_error_free(&err);
	sd_bus_message_unref(call);
}

/* subsystem thread: a client pastes */
static void portal_clipboard_start_read(PortalClipboard* c, wMessage* message)
{
	WINPR_ASSERT(c);
	WINPR_ASSERT(message);

	ClipboardJob* job = message->context;
	WINPR_ASSERT(job);

	if (session_active(c) && allowed_mime(c, job->mime))
		job->fd = c->native ? portal_data_control_read(c->native, job->mime)
		                    : portal_clipboard_call_for_fd(c, "SelectionRead", "s", job->mime);
	if ((job->fd >= 0) && c->clipboardJobs)
	{
		message->Free = nullptr; /* the data thread has it now */
		if (portal_clipboard_post(c->clipboardJobs, PORTAL_MSG_CLIPBOARD_READ, job))
			return;
	}
	if (!shadow_clipboard_session_data(c->owner->common.server, nullptr, 0))
		WLog_DBG(TAG, "clipboard: no read was waiting");
}

/* subsystem thread: the session pastes, here is the client's data */
static void portal_clipboard_start_write(PortalClipboard* c, wMessage* message)
{
	WINPR_ASSERT(c);
	WINPR_ASSERT(message);

	ClipboardJob* job = message->context;
	WINPR_ASSERT(job);

	if (job->ok && session_active(c))
	{
		job->fd = c->native ? portal_data_control_write(c->native, job->serial)
		                    : portal_clipboard_call_for_fd(c, "SelectionWrite", "u", job->serial);
		if ((job->fd >= 0) && c->clipboardJobs)
		{
			const UINT32 serial = job->serial;
			message->Free = nullptr; /* the data thread has it now */
			if (portal_clipboard_post(c->clipboardJobs, PORTAL_MSG_CLIPBOARD_PROVIDE, job))
				return;
			portal_clipboard_write_done(c, serial, FALSE);
			return;
		}
	}
	portal_clipboard_write_done(c, job->serial, FALSE);
}

/* @return the revents of fd, 0 on a stall or a stop */
WINPR_ATTR_NODISCARD
static short portal_clipboard_wait(PortalClipboard* c, int fd, short events)
{
	WINPR_ASSERT(c);

	struct pollfd fds[2] = { { fd, events, 0 },
		                     { GetEventFileDescriptor(c->stopEvent), POLLIN, 0 } };
	int ready = 0;
	do
	{
		ready = poll(fds, ARRAYSIZE(fds), PORTAL_CLIPBOARD_STALL_MS);
	} while ((ready < 0) && (errno == EINTR));

	if ((ready <= 0) || (fds[1].revents != 0) || !portal_shadow_interactive(c->owner))
		return 0;
	return fds[0].revents;
}

/* data thread: everything the session's application writes to the pipe */
WINPR_ATTR_NODISCARD
static BOOL portal_clipboard_read_all(PortalClipboard* c, ClipboardJob* job)
{
	WINPR_ASSERT(c);
	WINPR_ASSERT(job);

	if (fcntl(job->fd, F_SETFL, fcntl(job->fd, F_GETFL) | O_NONBLOCK) < 0)
		return FALSE;

	size_t capacity = 0;
	while (1)
	{
		if (job->size + 4096 > capacity)
		{
			const size_t wanted = capacity ? capacity * 2 : 64ull * 1024ull;
			if (wanted > SHADOW_CLIPBOARD_MAX_SIZE)
			{
				WLog_WARN(TAG, "clipboard: the selection is too large");
				return FALSE;
			}
			BYTE* grown = realloc(job->data, wanted);
			if (!grown)
				return FALSE;
			job->data = grown;
			capacity = wanted;
		}

		if (portal_clipboard_wait(c, job->fd, POLLIN) == 0)
			return FALSE;

		const ssize_t got = read(job->fd, &job->data[job->size], capacity - job->size);
		if (got == 0)
			return TRUE;
		if (got > 0)
			job->size += (size_t)got;
		else if ((errno != EAGAIN) && (errno != EINTR))
			return FALSE;
	}
}

/* data thread: all of the client's data into the pipe to the session's application */
WINPR_ATTR_NODISCARD
static BOOL portal_clipboard_write_all(PortalClipboard* c, ClipboardJob* job)
{
	WINPR_ASSERT(c);
	WINPR_ASSERT(job);

	if (fcntl(job->fd, F_SETFL, fcntl(job->fd, F_GETFL) | O_NONBLOCK) < 0)
		return FALSE;

	size_t done = 0;
	while (done < job->size)
	{
		if (portal_clipboard_wait(c, job->fd, POLLOUT) == 0)
			return FALSE;

		const ssize_t put = write(job->fd, &job->data[done], job->size - done); /* SIGPIPE: off */
		if (put > 0)
			done += (size_t)put;
		else if ((errno != EAGAIN) && (errno != EINTR))
			return FALSE;
	}
	return TRUE;
}

WINPR_ATTR_NODISCARD
static DWORD WINAPI portal_clipboard_thread(LPVOID arg)
{
	PortalClipboard* c = arg;
	WINPR_ASSERT(c);

	/* A paste target may close the pipe before requesting the full payload. */
	sigset_t mask;
	sigemptyset(&mask);
	sigaddset(&mask, SIGPIPE);
	pthread_sigmask(SIG_BLOCK, &mask, nullptr);
	while (MessageQueue_Wait(c->clipboardJobs))
	{
		wMessage message = WINPR_C_ARRAY_INIT;
		if (!MessageQueue_Peek(c->clipboardJobs, &message, TRUE))
			continue;
		if (message.id == WMQ_QUIT)
			break;

		ClipboardJob* job = message.context;
		WINPR_ASSERT(job);

		if (message.id == PORTAL_MSG_CLIPBOARD_READ)
		{
			const BOOL ok = portal_clipboard_read_all(c, job);
			if (!ok)
				WLog_WARN(TAG, "clipboard: reading %s failed", job->mime);
			if (!shadow_clipboard_session_data(c->owner->common.server, ok ? job->data : nullptr,
			                                   job->size))
				WLog_DBG(TAG, "clipboard: no read was waiting");
			portal_clipboard_job_free(job);
		}
		else
		{
			job->ok = portal_clipboard_write_all(c, job);
			if (!job->ok)
				WLog_WARN(TAG, "clipboard: writing to the session failed");
			(void)close(job->fd); /* the end of the data to the application */
			job->fd = -1;
			if (!portal_clipboard_post(c->owner->common.MsgPipe->In,
			                           PORTAL_MSG_CLIPBOARD_WRITE_DONE, job))
				WLog_WARN(TAG, "clipboard: cannot finish a transfer");
		}
	}

	ExitThread(0);
	return 0;
}

/* The mime types are documented as "as"; GNOME Shell 50 sends "(as)". */
WINPR_ATTR_NODISCARD
static size_t portal_clipboard_read_mimes(sd_bus_message* msg,
                                          const char* mimes[PORTAL_CLIPBOARD_MAX_MIMES])
{
	WINPR_ASSERT(msg);

	const char* contents = nullptr;
	char type = 0;
	if ((sd_bus_message_peek_type(msg, &type, &contents) <= 0) || !contents)
		return 0;

	const BOOL inStruct = contents[0] == '(';
	if ((strcmp(contents, "as") != 0) && (strcmp(contents, "(as)") != 0))
	{
		(void)sd_bus_message_skip(msg, "v");
		return 0;
	}

	size_t count = 0;
	if (sd_bus_message_enter_container(msg, 'v', contents) <= 0)
		return 0;
	if (inStruct && (sd_bus_message_enter_container(msg, 'r', "as") <= 0))
		return 0;
	if (sd_bus_message_enter_container(msg, 'a', "s") > 0)
	{
		const char* mime = nullptr;
		while (sd_bus_message_read(msg, "s", &mime) > 0)
		{
			if (count < PORTAL_CLIPBOARD_MAX_MIMES)
				mimes[count++] = mime;
		}
		(void)sd_bus_message_exit_container(msg);
	}
	if (inStruct)
		(void)sd_bus_message_exit_container(msg);
	(void)sd_bus_message_exit_container(msg);
	return count;
}

WINPR_ATTR_NODISCARD
static int portal_on_selection_owner_changed(sd_bus_message* msg, void* data,
                                             WINPR_ATTR_UNUSED sd_bus_error* err)
{
	PortalClipboard* c = data;
	WINPR_ASSERT(c);

	const char* mimes[PORTAL_CLIPBOARD_MAX_MIMES] = WINPR_C_ARRAY_INIT;
	size_t count = 0;
	int sessionIsOwner = 0;

	const char* session = nullptr;
	if (sd_bus_message_read(msg, "o", &session) <= 0 || strcmp(session, c->session) ||
	    !session_active(c))
		return 0;
	if (sd_bus_message_enter_container(msg, 'a', "{sv}") <= 0)
		return 0;
	while (sd_bus_message_enter_container(msg, 'e', "sv") > 0)
	{
		const char* key = nullptr;
		if (sd_bus_message_read(msg, "s", &key) < 0)
			break;

		if (strcmp(key, "mime_types") == 0)
			count = portal_clipboard_read_mimes(msg, mimes);
		else if (strcmp(key, "session_is_owner") == 0)
			(void)sd_bus_message_read(msg, "v", "b", &sessionIsOwner);
		else
			(void)sd_bus_message_skip(msg, "v");
		(void)sd_bus_message_exit_container(msg);
	}

	/* that is what a client copied, coming back */
	if (sessionIsOwner)
		return 0;

	WLog_DBG(TAG, "clipboard: the session offers %" PRIuz " mime types", count);
	size_t filtered = 0;
	for (size_t i = 0; i < count; i++)
	{
		if (allowed_mime(c, mimes[i]))
			mimes[filtered++] = mimes[i];
	}
	if (!shadow_clipboard_session_changed(c->owner->common.server, mimes, filtered))
		WLog_WARN(TAG, "clipboard: cannot announce the session's clipboard");
	return 0;
}

WINPR_ATTR_NODISCARD
static int portal_on_selection_transfer(sd_bus_message* msg, void* data,
                                        WINPR_ATTR_UNUSED sd_bus_error* err)
{
	PortalClipboard* c = data;
	WINPR_ASSERT(c);

	const char* mime = nullptr;
	uint32_t serial = 0;
	const char* session = nullptr;
	if (sd_bus_message_read(msg, "osu", &session, &mime, &serial) <= 0 ||
	    strcmp(session, c->session))
		return 0;

	if (!session_active(c) || !allowed_mime(c, mime) ||
	    !shadow_clipboard_session_request(c->owner->common.server, serial, mime))
		portal_clipboard_write_done(c, serial, FALSE);
	return 0;
}

BOOL portal_clipboard_init(PortalShadow* p)
{
	PortalClipboard* c = calloc(1, sizeof(*c));
	if (!c)
		return FALSE;
	p->clipboard = c;
	c->owner = p;
	c->bus = portal_session_bus(p->session);
	c->session = portal_session_path(p->session);
	const char* mode = getenv("FREERDP_SHADOW_CLIPBOARD");
	const BOOL native = portal_session_native(p->session) != nullptr;
	c->rich = !native && mode && !strcmp(mode, "rich");
	c->stopEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	c->clipboardJobs = MessageQueue_New(nullptr);
	if (!c->clipboardJobs || !c->stopEvent ||
	    (native && !(c->native = portal_data_control_new(p))) ||
	    (!native &&
	     (sd_bus_match_signal(c->bus, &c->selectionOwnerSlot, SERVICE, DESKTOP, CLIPBOARD,
	                          "SelectionOwnerChanged", portal_on_selection_owner_changed, c) < 0 ||
	      sd_bus_match_signal(c->bus, &c->selectionTransferSlot, SERVICE, DESKTOP, CLIPBOARD,
	                          "SelectionTransfer", portal_on_selection_transfer, c) < 0)) ||
	    !(c->clipboardThread = CreateThread(nullptr, 0, portal_clipboard_thread, c, 0, nullptr)))
	{
		portal_clipboard_uninit(p);
		return FALSE;
	}
	p->common.ClipboardOffer = portal_clipboard_offer;
	p->common.ClipboardRead = portal_clipboard_read;
	p->common.ClipboardProvide = portal_clipboard_provide;
	return TRUE;
}

BOOL portal_clipboard_dispatch(PortalShadow* p)
{
	return !p->clipboard || portal_data_control_dispatch(p->clipboard->native);
}

void portal_clipboard_message(PortalShadow* p, wMessage* message)
{
	PortalClipboard* c = p->clipboard;
	const ClipboardJob* job = message->context;
	switch (message->id)
	{
		case PORTAL_MSG_CLIPBOARD_OFFER:
			if (session_active(c) || !job->mimes[0])
				portal_clipboard_set_selection(c, job);
			break;
		case PORTAL_MSG_CLIPBOARD_READ:
			portal_clipboard_start_read(c, message);
			break;
		case PORTAL_MSG_CLIPBOARD_PROVIDE:
			portal_clipboard_start_write(c, message);
			break;
		case PORTAL_MSG_CLIPBOARD_WRITE_DONE:
			portal_clipboard_write_done(c, job->serial, job->ok);
			break;
		default:
			break;
	}
}

void portal_clipboard_uninit(PortalShadow* p)
{
	PortalClipboard* c = p->clipboard;
	if (!c)
		return;
	sd_bus_slot_unref(c->selectionOwnerSlot);
	sd_bus_slot_unref(c->selectionTransferSlot);
	if (c->clipboardThread)
	{
		(void)SetEvent(c->stopEvent);
		if (!MessageQueue_PostQuit(c->clipboardJobs, 0))
			WLog_WARN(TAG, "Cannot post clipboard shutdown");
		(void)WaitForSingleObject(c->clipboardThread, INFINITE);
		(void)CloseHandle(c->clipboardThread);
	}
	if (c->stopEvent)
		(void)CloseHandle(c->stopEvent);
	MessageQueue_Free(c->clipboardJobs);
	portal_data_control_free(c->native);
	free(c);
	p->clipboard = nullptr;
}
