/* SPDX-License-Identifier: Apache-2.0 */
/* Opt-in on-demand bridge between X11 CLIPBOARD and RDP CLIPRDR. */
#include <freerdp/config.h>
#include "x11_clipboard.h"

#if defined(CHANNEL_CLIPRDR_SERVER) && defined(WITH_SHADOW_X11_CLIPBOARD)

#include <stdlib.h>
#include <string.h>

#include <xcb/xcb.h>
#include <xcb/xfixes.h>
#include <winpr/image.h>
#include <winpr/endian.h>
#include <winpr/stream.h>
#include <winpr/string.h>
#include "x11_clipboard_formats.h"
#include <winpr/synch.h>
#include <winpr/sysinfo.h>
#include <winpr/thread.h>
#include <winpr/user.h>
#include <freerdp/server/cliprdr.h>
#include <freerdp/log.h>
#include "../shadow_encoder.h"

#define TAG SERVER_TAG("shadow.x11.clipboard")
#define REQUEST_TIMEOUT_MS 5000
#define IMAGE_TIMEOUT_MS 30000
#define X_CHUNK_BYTES (64U * 1024U)

/* Registered IDs are private to the sender. Always request the peer's ID.
 * Remmina also offers PNG using the unnamed 0xD011 convention. */
#define REMMINA_PNG 0xD011
enum
{
	X_UTF8,
	X_HTML,
	X_RTF,
	X_APP_RTF,
	X_PNG,
	X_BMP,
	X_TARGET_COUNT
};
static const struct
{
	const char* name;
	ShadowClipFormat format;
} x_types[] = { { "UTF8_STRING", CLIP_UTF8 }, { "text/html", CLIP_HTML },
	            { "text/rtf", CLIP_RTF },     { "application/rtf", CLIP_RTF },
	            { "image/png", CLIP_PNG },    { "image/bmp", CLIP_BMP } };

static const struct
{
	UINT32 id;
	char* name;
	ShadowClipFormat format;
	size_t preferred;
	size_t fallback;
} wire_types[] = { { CF_UNICODETEXT, nullptr, CLIP_UNICODE, X_UTF8, X_UTF8 },
	               { 0xC001, "HTML Format", CLIP_MS_HTML, X_HTML, X_HTML },
	               { 0xC002, "Rich Text Format", CLIP_MS_RTF, X_RTF, X_APP_RTF },
	               { REMMINA_PNG, "PNG", CLIP_PNG, X_PNG, X_BMP },
	               { CF_DIB, nullptr, CLIP_DIB, X_BMP, X_PNG } };

typedef struct x11_shadow_clipboard
{
	CliprdrServerContext* channel;
	ShadowDeviceMetrics* metrics;
	HANDLE stop;
	HANDLE thread;
	xcb_connection_t* x;
	xcb_window_t window;
	xcb_atom_t clipboard;
	xcb_atom_t targets;
	xcb_atom_t targetProperty;
	xcb_timestamp_t ownerTime;
	xcb_window_t localOwner;
	xcb_atom_t property;
	xcb_atom_t incr;
	uint8_t selectionEvent;
	BOOL ready;
	BOOL rich;
	BOOL remoteOwns;
	xcb_atom_t atoms[X_TARGET_COUNT];
	/* Per-wire-format local target index (X_TARGET_COUNT means unavailable). */
	size_t advertised[ARRAYSIZE(wire_types)];
	UINT32 remote[ARRAYSIZE(wire_types)];

	/* Local X11 owner -> RDP. Each request gets a distinct window so a
	 * delayed SelectionNotify or INCR cannot be mistaken for a new paste. */
	xcb_window_t fetch;
	size_t fetchTarget;
	size_t fetchFormat;
	UINT64 localDeadline;
	wStream* chunks;

	/* RDP -> X11. CLIPRDR replies have no request IDs. Drain any stale
	 * reply before issuing a new request, including after a timeout. */
	BOOL awaiting;
	UINT64 remoteDeadline;
	xcb_selection_request_event_t pending;
	size_t receiveTarget;
	size_t receiveFormat;
	BYTE* outgoing;
	UINT32 total;
	UINT32 sent;
	UINT32 chunkSize;
} x11ShadowClipboard;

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

static xcb_window_t new_window(x11ShadowClipboard* clip)
{
	const xcb_window_t window = xcb_generate_id(clip->x);
	const xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(clip->x)).data;
	const uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
	xcb_create_window(clip->x, XCB_COPY_FROM_PARENT, window, screen->root, 0, 0, 1, 1, 0,
	                  XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, XCB_CW_EVENT_MASK, &mask);
	return window;
}

static BOOL owner_is(x11ShadowClipboard* clip, xcb_window_t window)
{
	const xcb_get_selection_owner_cookie_t ck = xcb_get_selection_owner(clip->x, clip->clipboard);
	xcb_get_selection_owner_reply_t* reply = xcb_get_selection_owner_reply(clip->x, ck, nullptr);
	const BOOL valid = window && reply && reply->owner == window;
	free(reply);
	return valid;
}

static UINT send_data(x11ShadowClipboard* clip, const BYTE* data, UINT32 length)
{
	const CLIPRDR_FORMAT_DATA_RESPONSE response = { .common = { .msgType = CB_FORMAT_DATA_RESPONSE,
		                                                        .msgFlags = data ? CB_RESPONSE_OK
		                                                                         : CB_RESPONSE_FAIL,
		                                                        .dataLen = length },
		                                            .requestedFormatData = data };
	const UINT rc = clip->channel->ServerFormatDataResponse(clip->channel, &response);
	if (rc == CHANNEL_RC_OK && data)
		shadow_device_add(clip->metrics, SD_CLIPBOARD_TO_CLIENT, 1);
	return rc;
}

static UINT finish_fetch(x11ShadowClipboard* clip, const BYTE* data, UINT32 size)
{
	UINT32 length = 0;
	BYTE* out = nullptr;
	if (data && !clip->remoteOwns && owner_is(clip, clip->localOwner))
		out = x11_clipboard_convert(x_types[clip->fetchTarget].format,
		                            wire_types[clip->fetchFormat].format, data, size, &length);
	xcb_destroy_window(clip->x, clip->fetch);
	clip->fetch = XCB_WINDOW_NONE;
	clip->localDeadline = 0;
	Stream_Free(clip->chunks, TRUE);
	clip->chunks = nullptr;
	const UINT rc = send_data(clip, out, length);
	free(out);
	return rc;
}

/* Ask for data only on a paste request, never when the owner changes. */
static UINT remote_paste(CliprdrServerContext* channel, const CLIPRDR_FORMAT_DATA_REQUEST* req)
{
	x11ShadowClipboard* clip = channel->custom;
	if (!clip->localOwner || clip->remoteOwns || clip->fetch)
		return send_data(clip, nullptr, 0);
	for (size_t i = 0; i < ARRAYSIZE(wire_types); i++)
	{
		const size_t target = clip->advertised[i];
		if (req->requestedFormatId != wire_types[i].id || target == X_TARGET_COUNT)
			continue;
		if (!owner_is(clip, clip->localOwner))
			break;
		clip->fetch = new_window(clip);
		clip->fetchTarget = target;
		clip->fetchFormat = i;
		clip->localDeadline = GetTickCount64() + REQUEST_TIMEOUT_MS;
		xcb_convert_selection(clip->x, clip->fetch, clip->clipboard, clip->atoms[target],
		                      clip->property, clip->ownerTime);
		return CHANNEL_RC_OK;
	}
	return send_data(clip, nullptr, 0);
}

static UINT read_property(x11ShadowClipboard* clip)
{
	const UINT32 limit = x11_clipboard_limit(x_types[clip->fetchTarget].format);
	const size_t used = clip->chunks ? Stream_GetPosition(clip->chunks) : 0;
	/* Deleting each property acknowledges it to an ICCCM INCR sender. */
	const xcb_get_property_cookie_t cookie =
	    xcb_get_property(clip->x, 1, clip->fetch, clip->property, XCB_GET_PROPERTY_TYPE_ANY, 0,
	                     (UINT32)((limit - used + 3) / 4));
	xcb_get_property_reply_t* reply = xcb_get_property_reply(clip->x, cookie, nullptr);
	if (!reply || reply->bytes_after)
		goto fail;
	const BYTE* data = xcb_get_property_value(reply);
	const UINT32 n = reply->value_len;
	if (!clip->chunks && clip->rich && reply->type == clip->incr && reply->format == 32 && n == 1 &&
	    winpr_Data_Get_UINT32_NE(data) <= limit)
	{
		clip->chunks = Stream_New(nullptr, MIN(limit, X_CHUNK_BYTES));
		if (!clip->chunks)
			goto fail;
	}
	else if (reply->type != clip->atoms[clip->fetchTarget] || reply->format != 8 ||
	         n > limit - used)
		goto fail;
	else if (!clip->chunks || !n)
	{
		const UINT rc = clip->chunks ? finish_fetch(clip, Stream_Buffer(clip->chunks), (UINT32)used)
		                             : finish_fetch(clip, data, n);
		free(reply);
		return rc;
	}
	else
	{
		if (!Stream_EnsureRemainingCapacity(clip->chunks, n))
			goto fail;
		Stream_Write(clip->chunks, data, n);
	}
	clip->localDeadline = GetTickCount64() + REQUEST_TIMEOUT_MS;
	free(reply);
	return CHANNEL_RC_OK;
fail:
	free(reply);
	return finish_fetch(clip, nullptr, 0);
}

static UINT local_data(x11ShadowClipboard* clip, const xcb_selection_notify_event_t* ev)
{
	if (!clip->fetch || clip->chunks || ev->selection != clip->clipboard ||
	    ev->requestor != clip->fetch || ev->target != clip->atoms[clip->fetchTarget])
		return CHANNEL_RC_OK;
	return ev->property == clip->property ? read_property(clip) : finish_fetch(clip, nullptr, 0);
}

static xcb_atom_t output_property(const x11ShadowClipboard* clip)
{
	return clip->pending.property ? clip->pending.property : clip->pending.target;
}

static void clear_output(x11ShadowClipboard* clip)
{
	if (clip->outgoing)
	{
		const uint32_t mask = XCB_EVENT_MASK_NO_EVENT;
		xcb_change_window_attributes(clip->x, clip->pending.requestor, XCB_CW_EVENT_MASK, &mask);
		free(clip->outgoing);
		clip->outgoing = nullptr;
	}
	else if (clip->remoteDeadline)
		notify(clip, &clip->pending, XCB_ATOM_NONE, 0, 0, nullptr);
	clip->remoteDeadline = 0;
}

static void write_chunk(x11ShadowClipboard* clip)
{
	const UINT32 n = MIN(clip->total - clip->sent, clip->chunkSize);
	xcb_change_property(clip->x, XCB_PROP_MODE_REPLACE, clip->pending.requestor,
	                    output_property(clip), clip->pending.target, 8, n,
	                    clip->outgoing + clip->sent);
	clip->sent += n;
	clip->remoteDeadline = GetTickCount64() + REQUEST_TIMEOUT_MS;
	if (!n)
	{
		shadow_device_add(clip->metrics, SD_CLIPBOARD_FROM_CLIENT, 1);
		clear_output(clip);
	}
}

static UINT owner_changed(x11ShadowClipboard* clip)
{
	clear_output(clip);
	for (size_t i = 0; i < ARRAYSIZE(clip->advertised); i++)
		clip->advertised[i] = X_TARGET_COUNT;
	memset(clip->remote, 0, sizeof(clip->remote));
	clip->localOwner = XCB_WINDOW_NONE;
	return clip->fetch ? finish_fetch(clip, nullptr, 0) : CHANNEL_RC_OK;
}

static UINT remote_formats(CliprdrServerContext* channel, const CLIPRDR_FORMAT_LIST* list)
{
	x11ShadowClipboard* clip = channel->custom;
	const UINT rc = owner_changed(clip);
	if (rc)
		return rc;
	BOOL available = FALSE;
	for (UINT32 j = 0; j < list->numFormats; j++)
	{
		const CLIPRDR_FORMAT* f = &list->formats[j];
		if (!f->formatId)
			continue;
		for (size_t i = 0; i < ARRAYSIZE(wire_types); i++)
		{
			if (!clip->atoms[wire_types[i].preferred])
				continue;
			const char* name = wire_types[i].name;
			if (name)
			{
				if (f->formatName && f->formatName[0])
				{
					if (_stricmp(f->formatName, name) != 0)
						continue;
				}
				else if (wire_types[i].id != REMMINA_PNG || f->formatId != REMMINA_PNG)
					continue;
			}
			else if (wire_types[i].id != f->formatId)
				continue;
			clip->remote[i] = f->formatId;
			available = TRUE;
			break;
		}
	}
	clip->ready = TRUE;
	if (available || (clip->remoteOwns && owner_is(clip, clip->window)))
		xcb_set_selection_owner(clip->x, available ? clip->window : XCB_WINDOW_NONE,
		                        clip->clipboard, XCB_CURRENT_TIME);
	clip->remoteOwns = available;
	const CLIPRDR_FORMAT_LIST_RESPONSE ack = { .common = { .msgType = CB_FORMAT_LIST_RESPONSE,
		                                                   .msgFlags = CB_RESPONSE_OK } };
	return channel->ServerFormatListResponse(channel, &ack);
}

static size_t wire_format(const x11ShadowClipboard* clip, size_t target)
{
	size_t choice = ARRAYSIZE(wire_types);
	for (size_t i = 0; i < ARRAYSIZE(wire_types); i++)
	{
		if (!clip->remote[i])
			continue;
		if (wire_types[i].preferred == target)
			return i;
		if (wire_types[i].fallback == target)
			choice = i;
	}
	return choice;
}

static UINT local_paste(x11ShadowClipboard* clip, const xcb_selection_request_event_t* req)
{
	if (clip->remoteOwns && req->selection == clip->clipboard && req->owner == clip->window &&
	    req->requestor != clip->window && req->requestor != clip->fetch)
	{
		xcb_atom_t targets[1 + X_TARGET_COUNT] = { clip->targets };
		UINT32 n = 1;
		for (size_t i = 0; i < X_TARGET_COUNT; i++)
		{
			const size_t format = wire_format(clip, i);
			if (!clip->atoms[i] || format == ARRAYSIZE(wire_types))
				continue;
			targets[n++] = clip->atoms[i];
			if (req->target == clip->atoms[i] && !clip->awaiting && !clip->outgoing)
			{
				const CLIPRDR_FORMAT_DATA_REQUEST request = {
					.common = { .msgType = CB_FORMAT_DATA_REQUEST },
					.requestedFormatId = clip->remote[format]
				};
				clip->pending = *req;
				clip->awaiting = TRUE;
				clip->receiveTarget = i;
				clip->receiveFormat = format;
				const ShadowClipFormat wire = wire_types[format].format;
				clip->remoteDeadline = GetTickCount64() + ((wire == CLIP_PNG || wire == CLIP_DIB)
				                                               ? IMAGE_TIMEOUT_MS
				                                               : REQUEST_TIMEOUT_MS);
				return clip->channel->ServerFormatDataRequest(clip->channel, &request);
			}
		}
		if (req->target == clip->targets)
		{
			notify(clip, req, XCB_ATOM_ATOM, 32, n, targets);
			return CHANNEL_RC_OK;
		}
	}
	notify(clip, req, XCB_ATOM_NONE, 0, 0, nullptr);
	return CHANNEL_RC_OK;
}

static UINT remote_data(CliprdrServerContext* channel, const CLIPRDR_FORMAT_DATA_RESPONSE* data)
{
	x11ShadowClipboard* clip = channel->custom;
	if (!clip->awaiting)
		return CHANNEL_RC_OK;
	clip->awaiting = FALSE;
	if (!clip->remoteDeadline)
		return CHANNEL_RC_OK;
	BYTE* out = nullptr;
	UINT32 size = 0;
	if (clip->remoteOwns && data->common.msgFlags == CB_RESPONSE_OK && owner_is(clip, clip->window))
		out = x11_clipboard_convert(wire_types[clip->receiveFormat].format,
		                            x_types[clip->receiveTarget].format, data->requestedFormatData,
		                            data->common.dataLen, &size);
	if (out && size > clip->chunkSize && clip->rich)
	{
		const uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_STRUCTURE_NOTIFY;
		xcb_change_window_attributes(clip->x, clip->pending.requestor, XCB_CW_EVENT_MASK, &mask);
		clip->outgoing = out;
		clip->total = size;
		clip->sent = 0;
		clip->remoteDeadline = GetTickCount64() + REQUEST_TIMEOUT_MS;
		notify(clip, &clip->pending, clip->incr, 32, 1, &clip->total);
	}
	else
	{
		notify(clip, &clip->pending, clip->pending.target, 8, size,
		       size <= clip->chunkSize ? out : nullptr);
		if (out && size <= clip->chunkSize)
			shadow_device_add(clip->metrics, SD_CLIPBOARD_FROM_CLIENT, 1);
		clip->remoteDeadline = 0;
		free(out);
	}
	return CHANNEL_RC_OK;
}

static UINT local_targets(x11ShadowClipboard* clip, const xcb_selection_notify_event_t* event)
{
	if (clip->remoteOwns || !clip->ready || !clip->localOwner ||
	    event->selection != clip->clipboard || event->time != clip->ownerTime ||
	    event->requestor != clip->window || event->property != clip->targetProperty)
		return CHANNEL_RC_OK;
	const xcb_get_property_cookie_t cookie =
	    xcb_get_property(clip->x, 1, clip->window, clip->targetProperty, XCB_ATOM_ATOM, 0, 1024);
	xcb_get_property_reply_t* reply = xcb_get_property_reply(clip->x, cookie, nullptr);
	BOOL offered[X_TARGET_COUNT] = { FALSE };
	if (reply && reply->type == XCB_ATOM_ATOM && reply->format == 32)
	{
		const xcb_atom_t* values = xcb_get_property_value(reply);
		for (uint32_t i = 0; i < reply->value_len; ++i)
			for (size_t j = 0; j < X_TARGET_COUNT; j++)
				if (clip->atoms[j] && values[i] == clip->atoms[j])
					offered[j] = TRUE;
	}
	free(reply);
	CLIPRDR_FORMAT formats[ARRAYSIZE(wire_types)] = { 0 };
	UINT32 n = 0;
	for (size_t i = 0; i < ARRAYSIZE(wire_types); i++)
	{
		const size_t preferred = wire_types[i].preferred;
		const size_t fallback = wire_types[i].fallback;
		if (!clip->atoms[preferred] || (!offered[preferred] && !offered[fallback]))
			continue;
		clip->advertised[i] = offered[preferred] ? preferred : fallback;
		formats[n++] =
		    (CLIPRDR_FORMAT){ .formatId = wire_types[i].id, .formatName = wire_types[i].name };
	}
	/* Never replace the client's clipboard with an unsupported format. */
	if (!n)
		return CHANNEL_RC_OK;
	const CLIPRDR_FORMAT_LIST list = { .common = { .msgType = CB_FORMAT_LIST },
		                               .numFormats = n,
		                               .formats = formats };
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
	if (type == XCB_PROPERTY_NOTIFY)
	{
		const xcb_property_notify_event_t* ev = (const void*)event;
		if (clip->chunks && ev->window == clip->fetch && ev->atom == clip->property &&
		    ev->state == XCB_PROPERTY_NEW_VALUE)
			return read_property(clip);
		if (clip->outgoing && ev->window == clip->pending.requestor &&
		    ev->atom == output_property(clip) && ev->state == XCB_PROPERTY_DELETE)
			write_chunk(clip);
	}
	if (type == XCB_DESTROY_NOTIFY && clip->outgoing)
	{
		const xcb_destroy_notify_event_t* ev = (const void*)event;
		if (ev->window == clip->pending.requestor)
			clear_output(clip);
	}
	if (type != clip->selectionEvent || !clip->ready)
		return CHANNEL_RC_OK;

	const xcb_xfixes_selection_notify_event_t* update = (const void*)event;
	if (update->owner == clip->window || update->selection != clip->clipboard)
		return CHANNEL_RC_OK;
	const UINT rc = owner_changed(clip);
	if (rc)
		return rc;
	clip->remoteOwns = FALSE;
	clip->ownerTime = update->selection_timestamp;
	clip->localOwner = update->owner;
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
	if (!rc)
		shadow_device_set(clip->metrics, SD_CLIPBOARD_AVAILABLE, 1);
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
			clear_output(clip);
		if (clip->localDeadline && clip->localDeadline <= now)
		{
			if ((rc = finish_fetch(clip, nullptr, 0)) != CHANNEL_RC_OK)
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
	shadow_device_set(clip->metrics, SD_CLIPBOARD_AVAILABLE, 0);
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
	clip->incr = atom(clip->x, "INCR");
	clip->property = atom(clip->x, "FREERDP_SHADOW_CLIPBOARD");
	clip->targets = atom(clip->x, "TARGETS");
	clip->targetProperty = atom(clip->x, "FREERDP_SHADOW_TARGETS");
	if (!clip->clipboard || !clip->incr || !clip->property || !clip->targets ||
	    !clip->targetProperty)
		return FALSE;
	const BOOL png = winpr_image_format_is_supported(WINPR_IMAGE_PNG);
	for (size_t i = 0; i < ARRAYSIZE(x_types); i++)
	{
		if ((!clip->rich && i != X_UTF8) || (!png && i == X_PNG))
			continue;
		clip->atoms[i] = atom(clip->x, x_types[i].name);
		if (!clip->atoms[i])
			return FALSE;
	}
	const uint32_t maxWords = xcb_get_maximum_request_length(clip->x);
	if (maxWords <= 8)
		return FALSE;
	clip->chunkSize = MIN((maxWords - 8) * 4U, X_CHUNK_BYTES);
	clip->window = new_window(clip);
	xcb_xfixes_select_selection_input(clip->x, clip->window, clip->clipboard,
	                                  XCB_XFIXES_SELECTION_EVENT_MASK_SET_SELECTION_OWNER |
	                                      XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_WINDOW_DESTROY |
	                                      XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_CLIENT_CLOSE);
	return xcb_flush(clip->x) > 0;
}

BOOL x11_clipboard_start(CliprdrServerContext* channel, BOOL rich)
{
	rdpShadowClient* client = (rdpShadowClient*)channel->rdpcontext;
	if (!client || !client->encoder)
		return FALSE;
	x11ShadowClipboard* clip = calloc(1, sizeof(*clip));
	if (!clip)
		return FALSE;
	clip->metrics = &client->encoder->perf.devices;
	clip->rich = rich;
	clip->channel = channel;
	channel->custom = clip;
	channel->autoInitializationSequence = FALSE;
	channel->ClientFormatList = remote_formats;
	channel->ClientFormatDataRequest = remote_paste;
	channel->ClientFormatDataResponse = remote_data;
	clip->stop = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	if (!clip->stop || !open_selection(clip) || channel->Open(channel) ||
	    !cliprdr_server_set_max_pdu(channel, 8U + x11_clipboard_limit(rich ? CLIP_DIB : CLIP_UNICODE)))
		goto fail;
	clip->thread = CreateThread(nullptr, 0, clipboard_worker, clip, 0, nullptr);
	if (!clip->thread)
		goto fail;
	WLog_INFO(TAG, "%s clipboard redirection enabled", clip->rich ? "Rich" : "Unicode");
	return TRUE;
fail:
	WLog_WARN(TAG, "Could not start clipboard redirection");
	const BOOL stopped = x11_clipboard_stop(channel);
	WINPR_ASSERT(stopped);
	return FALSE;
}

BOOL x11_clipboard_stop(CliprdrServerContext* channel)
{
	if (!channel || channel->ClientFormatList != remote_formats || !channel->custom)
		return FALSE;
	x11ShadowClipboard* clip = channel->custom;
	if (clip->thread)
	{
		(void)SetEvent(clip->stop);
		(void)WaitForSingleObject(clip->thread, INFINITE);
		(void)CloseHandle(clip->thread);
	}
	if (clip->stop)
		(void)CloseHandle(clip->stop);
	channel->custom = nullptr;
	if (clip->x)
		xcb_disconnect(clip->x);
	Stream_Free(clip->chunks, TRUE);
	free(clip->outgoing);
	free(clip);
	return TRUE;
}

#endif
