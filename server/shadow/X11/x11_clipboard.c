/* SPDX-License-Identifier: Apache-2.0 */
/* Opt-in Unicode text bridge between X11 CLIPBOARD and RDP CLIPRDR. */
#include <freerdp/config.h>
#include "x11_clipboard.h"

#if defined(CHANNEL_CLIPRDR_SERVER) && defined(WITH_SHADOW_X11_CLIPBOARD)

#include <stdlib.h>
#include <string.h>

#include <xcb/xcb.h>
#include <xcb/xfixes.h>
#include <winpr/string.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>
#include <winpr/thread.h>
#include <winpr/user.h>
#include <freerdp/server/cliprdr.h>
#include <freerdp/log.h>

#define TAG SERVER_TAG("shadow.x11.clipboard")
/* One direct X11 property. Never accept an INCR transfer or file formats. */
#define MAX_TEXT_BYTES (64u * 1024u)
#define REQUEST_TIMEOUT_MS 5000

struct x11_shadow_clipboard
{
	CliprdrServerContext* channel;
	HANDLE stop;
	HANDLE thread;
	xcb_connection_t* x;
	xcb_window_t window;
	xcb_atom_t clipboard;
	xcb_atom_t utf8;
	xcb_atom_t targets;
	xcb_atom_t targetProperty;
	xcb_timestamp_t ownerTime;
	xcb_atom_t property;
	uint8_t selectionEvent;
	BOOL ready;
	BOOL advertised;
	BOOL remoteOwns;
	BOOL stale;
	UINT64 localDeadline;
	UINT64 remoteDeadline;
	xcb_selection_request_event_t pending;
};

static xcb_atom_t atom(xcb_connection_t* x, const char* name)
{
	const xcb_intern_atom_cookie_t cookie = xcb_intern_atom(x, 0, (uint16_t)strlen(name), name);
	xcb_intern_atom_reply_t* reply = xcb_intern_atom_reply(x, cookie, nullptr);
	const xcb_atom_t value = reply ? reply->atom : XCB_ATOM_NONE;
	free(reply);
	return value;
}

static void notify(x11ShadowClipboard* clip, const xcb_selection_request_event_t* req,
                   xcb_atom_t type, uint8_t bits, uint32_t count, const void* data)
{
	xcb_selection_notify_event_t reply = { .response_type = XCB_SELECTION_NOTIFY,
		                                   .time = req->time,
		                                   .requestor = req->requestor,
		                                   .selection = req->selection,
		                                   .target = req->target };
	if (data)
	{
		reply.property = req->property ? req->property : req->target;
		xcb_change_property(clip->x, XCB_PROP_MODE_REPLACE, req->requestor, reply.property, type,
		                    bits, count, data);
	}
	/* SendEvent reads 32 bytes even for smaller event types. */
	char buffer[32] = { 0 };
	memcpy(buffer, &reply, sizeof(reply));
	xcb_send_event(clip->x, 0, req->requestor, XCB_EVENT_MASK_NO_EVENT, buffer);
}

static UINT send_text(x11ShadowClipboard* clip, const char* data, size_t count)
{
	CLIPRDR_FORMAT_DATA_RESPONSE response = { .common = { .msgType = CB_FORMAT_DATA_RESPONSE,
		                                                  .msgFlags = CB_RESPONSE_FAIL } };
	size_t length = 0;
	char* crlf = data ? ConvertLineEndingToCRLF(data, &count) : nullptr;
	WCHAR* text = crlf ? ConvertUtf8NToWCharAlloc(crlf, count, &length) : nullptr;
	if (text)
	{
		response.common.msgFlags = CB_RESPONSE_OK;
		response.common.dataLen = (UINT32)((length + 1) * sizeof(WCHAR));
		response.requestedFormatData = (const BYTE*)text;
	}
	const UINT rc = clip->channel->ServerFormatDataResponse(clip->channel, &response);
	free(text);
	free(crlf);
	return rc;
}

/* Only send the host clipboard in response to a client's paste request. */
static UINT remote_paste(CliprdrServerContext* channel, const CLIPRDR_FORMAT_DATA_REQUEST* req)
{
	x11ShadowClipboard* clip = channel->custom;
	if (!clip->advertised || clip->remoteOwns || clip->localDeadline ||
	    req->requestedFormatId != CF_UNICODETEXT)
		return send_text(clip, nullptr, 0);

	clip->localDeadline = GetTickCount64() + REQUEST_TIMEOUT_MS;
	xcb_delete_property(clip->x, clip->window, clip->property);
	xcb_convert_selection(clip->x, clip->window, clip->clipboard, clip->utf8, clip->property,
	                      XCB_CURRENT_TIME);
	return CHANNEL_RC_OK;
}

static UINT local_data(x11ShadowClipboard* clip, const xcb_selection_notify_event_t* event)
{
	if (!clip->localDeadline || event->selection != clip->clipboard ||
	    event->requestor != clip->window || event->target != clip->utf8)
		return CHANNEL_RC_OK;
	clip->localDeadline = 0;
	if (event->property != clip->property || clip->remoteOwns || !clip->advertised)
		return send_text(clip, nullptr, 0);

	const xcb_get_property_cookie_t cookie = xcb_get_property(
	    clip->x, 1, clip->window, clip->property, XCB_GET_PROPERTY_TYPE_ANY, 0, MAX_TEXT_BYTES / 4);
	xcb_get_property_reply_t* reply = xcb_get_property_reply(clip->x, cookie, nullptr);
	const BOOL valid = reply && reply->type == clip->utf8 && reply->format == 8 &&
	                   reply->bytes_after == 0 && reply->value_len <= MAX_TEXT_BYTES;
	const UINT rc = valid ? send_text(clip, xcb_get_property_value(reply), reply->value_len)
	                      : send_text(clip, nullptr, 0);
	free(reply);
	return rc;
}

static UINT remote_formats(CliprdrServerContext* channel, const CLIPRDR_FORMAT_LIST* list)
{
	x11ShadowClipboard* clip = channel->custom;
	BOOL unicode = FALSE;
	for (UINT32 i = 0; i < list->numFormats; i++)
	{
		if (list->formats[i].formatId == CF_UNICODETEXT)
			unicode = TRUE;
	}
	clip->ready = TRUE;
	clip->advertised = FALSE;
	clip->stale = TRUE;
	if (unicode || clip->remoteOwns)
		xcb_set_selection_owner(clip->x, unicode ? clip->window : XCB_WINDOW_NONE, clip->clipboard,
		                        XCB_CURRENT_TIME);
	clip->remoteOwns = unicode;
	const CLIPRDR_FORMAT_LIST_RESPONSE ack = { .common = { .msgType = CB_FORMAT_LIST_RESPONSE,
		                                                   .msgFlags = CB_RESPONSE_OK } };
	return channel->ServerFormatListResponse(channel, &ack);
}

static UINT local_paste(x11ShadowClipboard* clip, const xcb_selection_request_event_t* req)
{
	const xcb_atom_t targets[] = { clip->targets, clip->utf8 };
	if (clip->remoteOwns && req->selection == clip->clipboard)
	{
		if (req->target == clip->targets)
		{
			notify(clip, req, XCB_ATOM_ATOM, 32, ARRAYSIZE(targets), targets);
			return CHANNEL_RC_OK;
		}
		if (req->target == clip->utf8 && !clip->remoteDeadline)
		{
			const CLIPRDR_FORMAT_DATA_REQUEST request = {
				.common = { .msgType = CB_FORMAT_DATA_REQUEST }, .requestedFormatId = CF_UNICODETEXT
			};
			clip->pending = *req;
			clip->stale = FALSE;
			clip->remoteDeadline = GetTickCount64() + REQUEST_TIMEOUT_MS;
			return clip->channel->ServerFormatDataRequest(clip->channel, &request);
		}
	}
	notify(clip, req, XCB_ATOM_NONE, 0, 0, nullptr);
	return CHANNEL_RC_OK;
}

static UINT remote_data(CliprdrServerContext* channel, const CLIPRDR_FORMAT_DATA_RESPONSE* data)
{
	x11ShadowClipboard* clip = channel->custom;
	if (!clip->remoteDeadline)
		return CHANNEL_RC_OK;
	clip->remoteDeadline = 0;
	const UINT32 size = data->common.dataLen;
	char* text = nullptr;
	size_t length = 0;
	if (clip->remoteOwns && !clip->stale && data->common.msgFlags == CB_RESPONSE_OK &&
	    data->requestedFormatData && size >= 2 && !(size % 2) && size <= 2 * (MAX_TEXT_BYTES + 1))
	{
		text = ConvertWCharNToUtf8Alloc((const WCHAR*)data->requestedFormatData, size / 2, &length);
		if (text)
			length = ConvertLineEndingToLF(text, length);
	}
	notify(clip, &clip->pending, clip->utf8, 8, (UINT32)length,
	       length <= MAX_TEXT_BYTES ? text : nullptr);
	free(text);
	return CHANNEL_RC_OK;
}

/* Do not replace the client's clipboard when the host copied an image or
 * file list without a text representation. Ask only for the format list. */
static UINT local_targets(x11ShadowClipboard* clip, const xcb_selection_notify_event_t* event)
{
	if (clip->remoteOwns || !clip->ready || event->selection != clip->clipboard ||
	    event->time != clip->ownerTime || event->requestor != clip->window ||
	    event->property != clip->targetProperty)
		return CHANNEL_RC_OK;

	const xcb_get_property_cookie_t cookie =
	    xcb_get_property(clip->x, 1, clip->window, clip->targetProperty, XCB_ATOM_ATOM, 0, 1024);
	xcb_get_property_reply_t* reply = xcb_get_property_reply(clip->x, cookie, nullptr);
	if (reply && reply->type == XCB_ATOM_ATOM && reply->format == 32)
	{
		const xcb_atom_t* values = xcb_get_property_value(reply);
		for (uint32_t i = 0; i < reply->value_len; ++i)
		{
			if (values[i] == clip->utf8)
				clip->advertised = TRUE;
		}
	}
	free(reply);
	if (!clip->advertised)
		return CHANNEL_RC_OK;
	CLIPRDR_FORMAT format = { .formatId = CF_UNICODETEXT };
	const CLIPRDR_FORMAT_LIST list = { .common = { .msgType = CB_FORMAT_LIST },
		                               .numFormats = 1,
		                               .formats = &format };
	return clip->channel->ServerFormatList(clip->channel, &list);
}

static UINT local_event(x11ShadowClipboard* clip, const xcb_generic_event_t* event)
{
	const int type = event->response_type & 0x7f;
	if (type == XCB_SELECTION_REQUEST)
		return local_paste(clip, (const xcb_selection_request_event_t*)event);
	if (type == XCB_SELECTION_NOTIFY)
	{
		const xcb_selection_notify_event_t* ev = (const void*)event;
		return ev->target == clip->targets ? local_targets(clip, ev) : local_data(clip, ev);
	}
	if (type != clip->selectionEvent || !clip->ready)
		return CHANNEL_RC_OK;

	const xcb_xfixes_selection_notify_event_t* update = (const void*)event;
	if (update->owner == clip->window || update->selection != clip->clipboard)
		return CHANNEL_RC_OK;
	clip->remoteOwns = FALSE;
	clip->advertised = FALSE;
	clip->stale = TRUE;
	clip->ownerTime = update->selection_timestamp;
	if (update->owner)
		xcb_convert_selection(clip->x, clip->window, clip->clipboard, clip->targets,
		                      clip->targetProperty, clip->ownerTime);
	return CHANNEL_RC_OK;
}

/* Drive CLIPRDR and the private XCB connection on one worker so callbacks
 * never race ownership changes or block the display capture thread. */
static DWORD WINAPI clipboard_worker(LPVOID arg)
{
	x11ShadowClipboard* clip = arg;
	CliprdrServerContext* channel = clip->channel;
	const int fd = xcb_get_file_descriptor(clip->x);
	HANDLE xevent = CreateFileDescriptorEvent(nullptr, FALSE, FALSE, fd, WINPR_FD_READ);
	if (!xevent)
		return ERROR_INTERNAL_ERROR;
	HANDLE events[] = { clip->stop, channel->GetEventHandle(channel), xevent };
	CLIPRDR_GENERAL_CAPABILITY_SET cap = { .capabilitySetType = CB_CAPSTYPE_GENERAL,
		                                   .capabilitySetLength = CB_CAPSTYPE_GENERAL_LEN,
		                                   .version = CB_CAPS_VERSION_2,
		                                   .generalFlags = CB_USE_LONG_FORMAT_NAMES };
	const CLIPRDR_CAPABILITIES caps = { .common = { .msgType = CB_CLIP_CAPS },
		                                .cCapabilitiesSets = 1,
		                                .capabilitySets = (CLIPRDR_CAPABILITY_SET*)&cap };
	const CLIPRDR_MONITOR_READY ready = { .common = { .msgType = CB_MONITOR_READY } };
	UINT rc = channel->ServerCapabilities(channel, &caps);
	if (!rc)
		rc = channel->MonitorReady(channel, &ready);
	while (!rc && !xcb_connection_has_error(clip->x))
	{
		xcb_generic_event_t* event = nullptr;
		while ((event = xcb_poll_for_event(clip->x)) != nullptr)
		{
			rc = local_event(clip, event);
			free(event);
			if (rc)
				break;
		}
		if (rc)
			break;
		const UINT64 now = GetTickCount64();
		if (clip->remoteDeadline && clip->remoteDeadline <= now)
		{
			notify(clip, &clip->pending, XCB_ATOM_NONE, 0, 0, nullptr);
			clip->remoteDeadline = 0;
		}
		if (clip->localDeadline && clip->localDeadline <= now)
		{
			clip->localDeadline = 0;
			if ((rc = send_text(clip, nullptr, 0)) != CHANNEL_RC_OK)
				break;
		}
		xcb_flush(clip->x);
		const DWORD delay = (clip->remoteDeadline || clip->localDeadline) ? 100 : INFINITE;
		const DWORD wait = WaitForMultipleObjects(ARRAYSIZE(events), events, FALSE, delay);
		if (wait == WAIT_OBJECT_0 || wait == WAIT_FAILED)
			break;
		if (wait == WAIT_OBJECT_0 + 1)
			rc = channel->CheckEventHandle(channel);
	}
	(void)CloseHandle(xevent);
	if (rc)
		WLog_WARN(TAG, "CLIPRDR stopped with error %" PRIu32, rc);
	return rc;
}

static BOOL open_selection(x11ShadowClipboard* clip)
{
	clip->x = xcb_connect(nullptr, nullptr);
	if (xcb_connection_has_error(clip->x))
		return FALSE;
	const xcb_query_extension_reply_t* ext = xcb_get_extension_data(clip->x, &xcb_xfixes_id);
	if (!ext || !ext->present)
		return FALSE;
	xcb_xfixes_query_version_reply_t* version =
	    xcb_xfixes_query_version_reply(clip->x, xcb_xfixes_query_version(clip->x, 2, 0), nullptr);
	if (!version)
		return FALSE;
	free(version);
	clip->selectionEvent = ext->first_event + XCB_XFIXES_SELECTION_NOTIFY;
	clip->clipboard = atom(clip->x, "CLIPBOARD");
	clip->utf8 = atom(clip->x, "UTF8_STRING");
	clip->property = atom(clip->x, "FREERDP_SHADOW_CLIPBOARD");
	clip->targets = atom(clip->x, "TARGETS");
	clip->targetProperty = atom(clip->x, "FREERDP_SHADOW_TARGETS");
	if (!clip->clipboard || !clip->utf8 || !clip->property || !clip->targets ||
	    !clip->targetProperty)
		return FALSE;
	clip->window = xcb_generate_id(clip->x);
	const xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(clip->x)).data;
	xcb_create_window(clip->x, XCB_COPY_FROM_PARENT, clip->window, screen->root, 0, 0, 1, 1, 0,
	                  XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, 0, nullptr);
	xcb_xfixes_select_selection_input(clip->x, clip->window, clip->clipboard,
	                                  XCB_XFIXES_SELECTION_EVENT_MASK_SET_SELECTION_OWNER);
	return xcb_flush(clip->x) > 0;
}

x11ShadowClipboard* x11_clipboard_start(rdpShadowClient* client)
{
	if (!client->activated || !client->server->authentication || !client->server->mayView ||
	    !client->server->mayInteract || !client->mayView || !client->mayInteract ||
	    !WTSVirtualChannelManagerIsChannelJoined(client->vcm, CLIPRDR_SVC_CHANNEL_NAME))
		return nullptr;
	x11ShadowClipboard* clip = calloc(1, sizeof(*clip));
	if (!clip)
		return nullptr;
	clip->stop = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	clip->channel = cliprdr_server_context_new(client->vcm);
	if (!clip->stop || !clip->channel || !open_selection(clip))
		goto fail;
	clip->channel->custom = clip;
	clip->channel->rdpcontext = &client->context;
	clip->channel->useLongFormatNames = TRUE;
	clip->channel->ClientFormatList = remote_formats;
	clip->channel->ClientFormatDataRequest = remote_paste;
	clip->channel->ClientFormatDataResponse = remote_data;
	if (clip->channel->Open(clip->channel))
		goto fail;
	clip->thread = CreateThread(nullptr, 0, clipboard_worker, clip, 0, nullptr);
	if (!clip->thread)
		goto fail;
	WLog_INFO(TAG, "Unicode clipboard redirection enabled");
	return clip;
fail:
	WLog_WARN(TAG, "Could not start clipboard redirection");
	x11_clipboard_stop(clip);
	return nullptr;
}

void x11_clipboard_stop(x11ShadowClipboard* clip)
{
	if (!clip)
		return;
	if (clip->thread)
	{
		(void)SetEvent(clip->stop);
		(void)WaitForSingleObject(clip->thread, INFINITE);
		(void)CloseHandle(clip->thread);
	}
	if (clip->stop)
		(void)CloseHandle(clip->stop);
	if (clip->channel)
	{
		(void)clip->channel->Close(clip->channel);
		cliprdr_server_context_free(clip->channel);
	}
	if (clip->x)
		xcb_disconnect(clip->x);
	free(clip);
}

#else

x11ShadowClipboard* x11_clipboard_start(rdpShadowClient* client)
{
	(void)client;
	return nullptr;
}

void x11_clipboard_stop(x11ShadowClipboard* clip)
{
	(void)clip;
}

#endif
