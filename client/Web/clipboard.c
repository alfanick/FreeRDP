// SPDX-License-Identifier: Apache-2.0
// One opt-in CLIPRDR endpoint shared by the native viewer and WASM. Only
// browser actions initiate a transfer. Advertisements contain no data.
#include "devices.h"
#include "../../server/shadow/X11/x11_clipboard_formats.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <freerdp/client/cliprdr.h>
#include <winpr/endian.h>
#include <winpr/sysinfo.h>
#include <winpr/user.h>

enum
{
	CLIP_OFFER = 32, // desktop generation + mask
	CLIP_PUT,        // browser transaction + bundle
	CLIP_GET,        // browser transaction + desktop generation + mask
	CLIP_RESULT,     // browser transaction + bundle
	CLIP_SENT,       // desktop acknowledged the format list
	CLIP_CANCEL,
	CLIP_FAILED,
	CLIP_UNAVAILABLE
};

enum
{
	TEXT_PART,
	HTML_PART,
	PNG_PART,
	FORMATS
};
#define MAX_PNG (8U << 20)
#define REQUEST_MS 30000
#define IDLE_MS 120000
#define BUNDLE_HEADER (4 * FORMATS)

static const CLIPRDR_FORMAT formats[FORMATS] = { { CF_UNICODETEXT, NULL },
	                                             { 0xC001, "HTML Format" },
	                                             { 0xD011, "PNG" } };

typedef struct
{
	BYTE* data;
	UINT32 size;
} Part;

// The channel handler and RDP loop share a single outstanding transaction.
// CLIPRDR data responses carry no ID. A stale response must drain before
// another fetch, even when the browser canceled or the X11 owner changed.
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct
{
	CliprdrClientContext* channel;
	BOOL ready, awaitingList, withdraw;
	UINT32 generation, remote[FORMATS], transaction;
	UINT64 deadline, expires;
	BYTE wanted;
	int awaitingData; // index + 1
	Part local[FORMATS], result[FORMATS];
} clip;

static void wipe(BYTE* bytes, size_t size)
{
	if (bytes)
	{
		SecureZeroMemory(bytes, size);
		free(bytes);
	}
}

static void clear_parts(Part* parts)
{
	for (int i = 0; i < FORMATS; i++)
	{
		wipe(parts[i].data, parts[i].size);
		parts[i] = (Part){ 0 };
	}
}

static BOOL valid_png(const BYTE* data, UINT32 size)
{
	if (size < 45 || size > MAX_PNG || memcmp(data, "\x89PNG\r\n\x1a\n\0\0\0\rIHDR", 16) ||
	    memcmp(data + size - 12, "\0\0\0\0IEND\xae\x42\x60\x82", 12))
		return FALSE;
	const UINT32 w = winpr_Data_Get_UINT32_BE(data + 16);
	const UINT32 h = winpr_Data_Get_UINT32_BE(data + 20);
	return w && h && w <= 8192 && h <= 8192 && w * h <= 12U * 1024U * 1024U;
}

// Only the browser's attribute-free, inert formatting subset may be offered
// to the desktop. Reject noncanonical markup even from a custom viewer.
static BOOL safe_html(const BYTE* data, UINT32 size)
{
	static const char* const tags[] = {
		"b",     "strong", "i",     "em",    "u",  "s",  "br", "code", "pre", "p",   "blockquote",
		"ul",    "ol",     "li",    "h1",    "h2", "h3", "h4", "h5",   "h6",  "sub", "sup",
		"table", "thead",  "tbody", "tfoot", "tr", "th", "td", "hr",   "div"
	};
	for (UINT32 i = 0; i < size; i++)
	{
		if (data[i] != '<')
			continue;
		i++;
		if (i < size && data[i] == '/')
			i++;
		const UINT32 start = i;
		while (i < size && data[i] != '>')
			i++;
		if (i == size)
			return FALSE;
		size_t n = 0;
		for (; n < ARRAYSIZE(tags); n++)
			if (strlen(tags[n]) == i - start && !memcmp(tags[n], data + start, i - start))
				break;
		if (n == ARRAYSIZE(tags))
			return FALSE;
	}
	return TRUE;
}

static BOOL convert(Part* part, int i, const BYTE* data, UINT32 size, BOOL toDesktop)
{
	if (!data || !size)
		return FALSE;
	if (i == PNG_PART)
	{
		if (!valid_png(data, size))
			return FALSE;
		part->data = malloc(size);
		if (!part->data)
			return FALSE;
		memcpy(part->data, data, size);
		part->size = size;
		return TRUE;
	}
	const ShadowClipFormat browser = i == TEXT_PART ? CLIP_UTF8 : CLIP_HTML;
	const ShadowClipFormat wire = i == TEXT_PART ? CLIP_UNICODE : CLIP_MS_HTML;
	if (toDesktop && (size > x11_clipboard_limit(browser) || memchr(data, 0, size) ||
	                  (i == HTML_PART && !safe_html(data, size))))
		return FALSE;
	part->data = x11_clipboard_convert(toDesktop ? browser : wire, toDesktop ? wire : browser, data,
	                                   size, &part->size);
	return part->data && (toDesktop || !memchr(part->data, 0, part->size));
}

// Three LE32 lengths followed by UTF-8 text, HTML and PNG. Missing parts
// have zero length. No path names, arbitrary MIME types or file streams.
static BOOL unpack(Part* parts, const BYTE* data, size_t size)
{
	if (!data || size <= BUNDLE_HEADER)
		return FALSE;
	size_t pos = BUNDLE_HEADER;
	for (int i = 0; i < FORMATS; i++)
	{
		const UINT32 n = winpr_Data_Get_UINT32(data + 4 * i);
		if (n > size - pos || (n && !convert(&parts[i], i, data + pos, n, TRUE)))
			return FALSE;
		pos += n;
	}
	return pos == size;
}

static BOOL send_result(void)
{
	size_t size = BUNDLE_HEADER;
	for (int i = 0; i < FORMATS; i++)
		size += clip.result[i].size;
	BYTE* data = malloc(size);
	if (!data)
		return FALSE;
	size_t pos = BUNDLE_HEADER;
	for (int i = 0; i < FORMATS; i++)
	{
		const Part p = clip.result[i];
		winpr_Data_Write_UINT32(data + 4 * i, p.size);
		if (p.size)
			memcpy(data + pos, p.data, p.size);
		pos += p.size;
	}
	const BOOL ok = web_device_send(CLIP_RESULT, clip.transaction, data, size);
	wipe(data, size);
	return ok;
}

static void finish(BOOL ok)
{
	if (!ok && clip.transaction)
		web_device_send(CLIP_FAILED, clip.transaction, NULL, 0);
	clear_parts(clip.result);
	clip.transaction = 0;
	clip.deadline = 0;
	clip.wanted = 0;
}

static BYTE mask(void)
{
	BYTE bits = 0;
	for (int i = 0; i < FORMATS; i++)
		if (clip.remote[i])
			bits |= 1U << i;
	return bits;
}

static void offer(void)
{
	const BYTE bits = mask();
	if (++clip.generation == 0)
		clip.generation++;
	web_device_send(CLIP_OFFER, clip.generation, &bits, 1);
}

static BOOL announce(void)
{
	CLIPRDR_FORMAT list[FORMATS] = { 0 };
	CLIPRDR_FORMAT_LIST msg = { .common.msgType = CB_FORMAT_LIST, .formats = list };
	for (int i = 0; i < FORMATS; i++)
		if (clip.local[i].data)
			list[msg.numFormats++] = formats[i];
	clip.awaitingList = clip.channel->ClientFormatList(clip.channel, &msg) == CHANNEL_RC_OK;
	return clip.awaitingList;
}

static void drop_local(BOOL withdraw)
{
	if (clip.expires)
		clip.withdraw = withdraw;
	clip.expires = 0;
	clear_parts(clip.local);
}

static void cancel(void)
{
	finish(FALSE);
	drop_local(TRUE);
	if (clip.withdraw && !clip.awaitingList)
	{
		clip.withdraw = FALSE;
		announce();
	}
}

static UINT ready(CliprdrClientContext* ctx, const CLIPRDR_MONITOR_READY* msg)
{
	(void)msg;
	CLIPRDR_GENERAL_CAPABILITY_SET general = { .capabilitySetType = CB_CAPSTYPE_GENERAL,
		                                       .capabilitySetLength = CB_CAPSTYPE_GENERAL_LEN,
		                                       .version = CB_CAPS_VERSION_2,
		                                       .generalFlags = CB_USE_LONG_FORMAT_NAMES };
	const CLIPRDR_CAPABILITIES caps = { .common.msgType = CB_CLIP_CAPS,
		                                .cCapabilitiesSets = 1,
		                                .capabilitySets = (CLIPRDR_CAPABILITY_SET*)&general };
	pthread_mutex_lock(&lock);
	// An empty initial list enables X11 notifications without replacing
	// either clipboard or reading a pre-connection selection.
	if (ctx == clip.channel && (ctx->ClientCapabilities(ctx, &caps) || !announce()))
		web_device_send(CLIP_UNAVAILABLE, 0, NULL, 0);
	pthread_mutex_unlock(&lock);
	return CHANNEL_RC_OK;
}

static UINT list_ack(CliprdrClientContext* ctx, const CLIPRDR_FORMAT_LIST_RESPONSE* msg)
{
	pthread_mutex_lock(&lock);
	if (ctx == clip.channel && clip.awaitingList)
	{
		clip.awaitingList = FALSE;
		const BOOL ok = msg->common.msgFlags == CB_RESPONSE_OK;
		if (clip.withdraw)
			cancel();
		else if (!clip.ready)
		{
			clip.ready = ok;
			if (ok)
				offer();
			else
				web_device_send(CLIP_UNAVAILABLE, 0, NULL, 0);
		}
		else if (clip.transaction)
		{
			if (ok)
			{
				memset(clip.remote, 0, sizeof(clip.remote));
				offer();
				web_device_send(CLIP_SENT, clip.transaction, NULL, 0);
			}
			else
				drop_local(FALSE);
			finish(ok);
		}
	}
	pthread_mutex_unlock(&lock);
	return CHANNEL_RC_OK;
}

static UINT desktop_offer(CliprdrClientContext* ctx, const CLIPRDR_FORMAT_LIST* msg)
{
	pthread_mutex_lock(&lock);
	if (ctx == clip.channel)
	{
		finish(FALSE);
		drop_local(FALSE);
		clip.withdraw = FALSE;
		memset(clip.remote, 0, sizeof(clip.remote));
		for (UINT32 j = 0; j < msg->numFormats; j++)
		{
			const CLIPRDR_FORMAT* f = &msg->formats[j];
			if (!f->formatId)
				continue;
			if (f->formatId == CF_UNICODETEXT)
				clip.remote[TEXT_PART] = f->formatId;
			else if (f->formatName && !strcmp(f->formatName, "HTML Format"))
				clip.remote[HTML_PART] = f->formatId;
			else if ((f->formatName && !strcmp(f->formatName, "PNG")) ||
			         (f->formatId == formats[PNG_PART].formatId &&
			          (!f->formatName || !*f->formatName)))
				clip.remote[PNG_PART] = f->formatId;
		}
		const CLIPRDR_FORMAT_LIST_RESPONSE ack = { .common = { .msgType = CB_FORMAT_LIST_RESPONSE,
			                                                   .msgFlags = CB_RESPONSE_OK } };
		if (!ctx->ClientFormatListResponse(ctx, &ack) && clip.ready)
			offer();
	}
	pthread_mutex_unlock(&lock);
	return CHANNEL_RC_OK;
}

static UINT desktop_request(CliprdrClientContext* ctx, const CLIPRDR_FORMAT_DATA_REQUEST* msg)
{
	pthread_mutex_lock(&lock);
	if (ctx == clip.channel)
	{
		CLIPRDR_FORMAT_DATA_RESPONSE out = { .common = { .msgType = CB_FORMAT_DATA_RESPONSE,
			                                             .msgFlags = CB_RESPONSE_FAIL } };
		const UINT64 now = GetTickCount64();
		for (int i = 0; i < FORMATS; i++)
		{
			if (msg->requestedFormatId == formats[i].formatId && clip.local[i].data &&
			    now < clip.expires)
			{
				out.common.msgFlags = CB_RESPONSE_OK;
				out.common.dataLen = clip.local[i].size;
				out.requestedFormatData = clip.local[i].data;
				clip.expires = now + IDLE_MS;
			}
		}
		if (ctx->ClientFormatDataResponse(ctx, &out))
			drop_local(TRUE);
	}
	pthread_mutex_unlock(&lock);
	return CHANNEL_RC_OK;
}

static void fetch_next(void)
{
	for (int i = 0; i < FORMATS; i++)
	{
		if (!(clip.wanted & (1U << i)))
			continue;
		const CLIPRDR_FORMAT_DATA_REQUEST req = { .common.msgType = CB_FORMAT_DATA_REQUEST,
			                                      .requestedFormatId = clip.remote[i] };
		if (clip.channel->ClientFormatDataRequest(clip.channel, &req))
			finish(FALSE);
		else
			clip.awaitingData = i + 1;
		return;
	}
	finish(send_result());
}

static UINT desktop_data(CliprdrClientContext* ctx, const CLIPRDR_FORMAT_DATA_RESPONSE* msg)
{
	pthread_mutex_lock(&lock);
	if (ctx == clip.channel && clip.awaitingData)
	{
		const int i = clip.awaitingData - 1;
		clip.awaitingData = 0;
		if (clip.wanted && clip.transaction)
		{
			if (msg->common.msgFlags != CB_RESPONSE_OK || GetTickCount64() >= clip.deadline ||
			    !convert(&clip.result[i], i, msg->requestedFormatData, msg->common.dataLen, FALSE))
				finish(FALSE);
			else
			{
				clip.wanted &= ~(1U << i);
				fetch_next();
			}
		}
	}
	pthread_mutex_unlock(&lock);
	return CHANNEL_RC_OK;
}

void web_clipboard_receive(BYTE op, UINT32 id, const BYTE* data, size_t size)
{
	pthread_mutex_lock(&lock);
	if (op == CLIP_CANCEL && !size)
	{
		if (!id || id == clip.transaction)
			cancel();
	}
	else if (!id || !clip.ready || clip.transaction || clip.awaitingList ||
	         (op == CLIP_GET && clip.awaitingData))
		web_device_send(CLIP_FAILED, id, NULL, 0);
	else if (op == CLIP_PUT)
	{
		Part parts[FORMATS] = { 0 };
		if (!unpack(parts, data, size))
		{
			clear_parts(parts);
			web_device_send(CLIP_FAILED, id, NULL, 0);
		}
		else
		{
			drop_local(FALSE);
			memcpy(clip.local, parts, sizeof(parts));
			clip.transaction = id;
			clip.deadline = GetTickCount64() + REQUEST_MS;
			clip.expires = GetTickCount64() + IDLE_MS;
			if (!announce())
				cancel();
		}
	}
	else if (op == CLIP_GET && data && size == 5 &&
	         winpr_Data_Get_UINT32(data) == clip.generation && data[4] && !(data[4] & ~mask()))
	{
		clip.transaction = id;
		clip.deadline = GetTickCount64() + REQUEST_MS;
		clip.wanted = data[4];
		fetch_next();
	}
	else
		web_device_send(CLIP_FAILED, id, NULL, 0);
	pthread_mutex_unlock(&lock);
}

void web_clipboard_tick(void)
{
	pthread_mutex_lock(&lock);
	const UINT64 now = GetTickCount64();
	if ((clip.deadline && now >= clip.deadline) || (clip.expires && now >= clip.expires) ||
	    (clip.withdraw && !clip.awaitingList))
		cancel();
	pthread_mutex_unlock(&lock);
}

void web_clipboard_channel(void* iface)
{
	pthread_mutex_lock(&lock);
	clear_parts(clip.local);
	clear_parts(clip.result);
	memset(&clip, 0, sizeof(clip));
	CliprdrClientContext* ctx = iface;
	clip.channel = ctx;
	if (ctx)
	{
		ctx->MonitorReady = ready;
		ctx->ServerFormatListResponse = list_ack;
		ctx->ServerFormatList = desktop_offer;
		ctx->ServerFormatDataRequest = desktop_request;
		ctx->ServerFormatDataResponse = desktop_data;
	}
	pthread_mutex_unlock(&lock);
}

void web_clipboard_stop(void)
{
	web_clipboard_channel(NULL);
}

BOOL web_clipboard_load(rdpContext* ctx)
{
	return freerdp_settings_set_bool(ctx->settings, FreeRDP_RedirectClipboard, TRUE) &&
	       freerdp_settings_set_uint32(ctx->settings, FreeRDP_ClipboardFeatureMask,
	                                   CLIPRDR_FLAG_LOCAL_TO_REMOTE |
	                                       CLIPRDR_FLAG_REMOTE_TO_LOCAL) &&
	       web_load_static(ctx, CLIPRDR_SVC_CHANNEL_NAME);
}
