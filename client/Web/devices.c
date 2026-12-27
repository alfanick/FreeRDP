// SPDX-License-Identifier: Apache-2.0
// One RDP endpoint per process. Callbacks enqueue copies, the RDP loop
// drains them without calling across threads while holding a device lock.
#include "devices.h"
#include <freerdp/addin.h>
#include <freerdp/channels/channels.h>
#include <freerdp/client/channels.h>
#include <freerdp/client/cmdline.h>
#include <freerdp/client/cliprdr.h>
#include <freerdp/client/location.h>
#include <winpr/endian.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#else
#include <errno.h>
#include <sys/socket.h>
#endif

enum
{
	AUDIO,
	VIDEO,
	TRANSFER,
	LANES,
	HEADER = 5,
	PREFIX = 4,
	FIRST_FD = 4
};
enum
{
	REQUEST = 48,
	CANCEL,
	FIX
};
static const size_t limits[] = { 2048, (2u << 20) + 4, 10u << 20 };
static atomic_uchar features;

typedef struct packet
{
	struct packet* next;
	size_t length, offset;
	BYTE wire[];
} Packet;

typedef struct
{
	Packet *head, *tail;
	size_t count, bytes;
} Queue;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static Queue output[LANES];
#ifdef __EMSCRIPTEN__
static Queue input[LANES];
#else
static struct
{
	BYTE prefix[PREFIX];
	size_t have;
	Packet* packet;
	BOOL closed;
} input[LANES];
#endif

static BOOL enqueue(Queue* queue, BYTE op, UINT32 id, const void* data, size_t size)
{
	const unsigned lane = op >= 32 ? TRANSFER : op / 16;
	if (size > limits[lane] || (size && !data) || !atomic_load(&features))
		return FALSE;
	BOOL ok = FALSE;
	pthread_mutex_lock(&lock);
	Queue* q = &queue[lane];
	if (atomic_load(&features) && q->count < 48 && q->bytes + size <= 2 * limits[lane] + 65536 &&
	    ((op != 3 && op != 6) || q->count < 10))
	{
		const size_t length = PREFIX + HEADER + size;
		Packet* p = malloc(sizeof(Packet) + length);
		if (p)
		{
			*p = (Packet){ .length = length };
			winpr_Data_Write_UINT32(p->wire, (UINT32)(size + HEADER));
			p->wire[4] = op;
			winpr_Data_Write_UINT32(p->wire + 5, id);
			if (size)
				memcpy(p->wire + PREFIX + HEADER, data, size);
			if (q->tail)
				q->tail->next = p;
			else
				q->head = p;
			q->tail = p;
			q->bytes += length;
			q->count++;
			ok = TRUE;
		}
	}
	pthread_mutex_unlock(&lock);
	return ok;
}

static Packet* peek(Queue* q)
{
	pthread_mutex_lock(&lock);
	Packet* p = q->head;
	pthread_mutex_unlock(&lock);
	return p;
}

static void pop(Queue* q)
{
	pthread_mutex_lock(&lock);
	Packet* p = q->head;
	q->bytes -= p->length;
	q->count--;
	if (!(q->head = p->next))
		q->tail = NULL;
	pthread_mutex_unlock(&lock);
	free(p);
}

BOOL web_device_send(BYTE op, UINT32 id, const void* data, size_t size)
{
	return enqueue(output, op, id, data, size);
}

BOOL web_device_camera_avc(void)
{
	return (atomic_load(&features) & WEB_CAMERA_AVC) != 0;
}

static pthread_mutex_t geoLock = PTHREAD_MUTEX_INITIALIZER;
static LocationClientContext* geo;
static UINT32 serial, pending;

static UINT location_stop(LocationClientContext* ctx)
{
	pthread_mutex_lock(&geoLock);
	if (ctx == geo && pending)
	{
		web_device_send(CANCEL, pending, NULL, 0);
		pending = 0;
	}
	pthread_mutex_unlock(&geoLock);
	return CHANNEL_RC_OK;
}

static UINT location_start(LocationClientContext* ctx, UINT32 version, UINT32 flags)
{
	(void)version;
	(void)flags;
	pthread_mutex_lock(&geoLock);
	if (ctx == geo)
	{
		pending = ++serial;
		web_device_send(REQUEST, pending, NULL, 0);
	}
	pthread_mutex_unlock(&geoLock);
	return CHANNEL_RC_OK;
}

static void fix(UINT32 id, const BYTE* data, size_t size)
{
	if (!id || size != 20)
		return;
	double lat, lon;
	memcpy(&lat, data, 8);
	memcpy(&lon, data + 8, 8);
	INT32 alt = (INT32)winpr_Data_Get_UINT32(data + 16);
	if (!isfinite(lat) || !isfinite(lon) || fabs(lat) > 90 || fabs(lon) > 180 || alt < -12000 ||
	    alt > 100000)
		return;
	pthread_mutex_lock(&geoLock);
	if (geo && pending == id)
	{
		pending = 0;
		const UINT rc = geo->LocationSend(geo, PDUTYPE_BASE_LOCATION3D, 3, lat, lon, alt);
		(void)rc;
	}
	pthread_mutex_unlock(&geoLock);
}

static void receive(unsigned lane, const BYTE* b, size_t n)
{
	if (n < HEADER)
		return;
	const BYTE op = b[0];
	const UINT32 id = winpr_Data_Get_UINT32(b + 1);
	b += HEADER;
	n -= HEADER;
	if (lane == AUDIO && (op == 1 || op == 2 || op == 6 || op == 7))
		web_audio_receive(op, id, b, n);
	else if (lane == VIDEO && (op == 18 || op == 19))
		web_camera_receive(op, id, b, n);
	else if (lane == TRANSFER && (op == 33 || op == 34 || op == 37))
		web_clipboard_receive(op, id, b, n);
	else if (lane == TRANSFER && op == FIX)
		fix(id, b, n);
}

#ifdef __EMSCRIPTEN__
EMSCRIPTEN_KEEPALIVE int web_device_receive(int op, UINT32 id, const BYTE* b, size_t n)
{
	return op >= 0 && op <= FIX && enqueue(input, (BYTE)op, id, b, n);
}

static void pump(unsigned lane)
{
	for (int i = 0; i < 12; i++)
	{
		Packet* p = peek(&input[lane]);
		if (!p)
			break;
		receive(lane, p->wire + PREFIX, p->length - PREFIX);
		pop(&input[lane]);
	}
	for (int i = 0; i < 12; i++)
	{
		Packet* p = peek(&output[lane]);
		if (!p)
			break;
		MAIN_THREAD_EM_ASM(
		    { Module.webDevice($0, $1 >>> 0, HEAPU8.slice($2, $2 + $3)); }, p->wire[4],
		    winpr_Data_Get_UINT32(p->wire + 5), p->wire + 9, p->length - 9);
		pop(&output[lane]);
	}
}
#else
static BOOL pump_native(unsigned lane)
{
	const int fd = FIRST_FD + (int)lane;
	for (int i = 0; i < 16; i++)
	{
		Packet* p = peek(&output[lane]);
		if (!p)
			break;
		ssize_t n =
		    send(fd, p->wire + p->offset, p->length - p->offset, MSG_DONTWAIT | MSG_NOSIGNAL);
		if (n <= 0)
		{
			if (n < 0 && (errno == EAGAIN || errno == EINTR))
				break;
			return FALSE;
		}
		if ((p->offset += (size_t)n) == p->length)
			pop(&output[lane]);
	}

	for (int i = 0; i < 24; ++i)
	{
		Packet* p = input[lane].packet;
		BYTE* dst = p ? p->wire : input[lane].prefix;
		size_t len = p ? p->length : PREFIX;
		size_t* have = &input[lane].have;
		ssize_t n = recv(fd, dst + *have, len - *have, MSG_DONTWAIT);
		if (n <= 0)
			return n < 0 && (errno == EAGAIN || errno == EINTR);
		if ((*have += (size_t)n) < len)
			continue;
		*have = 0;
		if (!p)
		{
			len = winpr_Data_Get_UINT32(dst);
			if (len < HEADER || len > HEADER + limits[lane])
				return FALSE;
			input[lane].packet = malloc(sizeof(Packet) + len);
			if (!input[lane].packet)
				return FALSE;
			input[lane].packet->length = len;
		}
		else
		{
			receive(lane, dst, len);
			free(p);
			input[lane].packet = NULL;
		}
	}
	return TRUE;
}

static void pump(unsigned lane)
{
	if (!input[lane].closed && !pump_native(lane))
	{
		input[lane].closed = TRUE;
		// Revoke the selection even if the browser lost only this socket.
		if (lane == TRANSFER)
			web_clipboard_receive(37, 0, NULL, 0);
		shutdown(FIRST_FD + (int)lane, SHUT_RDWR);
	}
	if (input[lane].closed)
		while (peek(&output[lane]))
			pop(&output[lane]);
}
#endif

BOOL web_load_static(rdpContext* ctx, const char* name)
{
	PVIRTUALCHANNELENTRY entry = freerdp_channels_load_static_addin_entry(
	    name, NULL, NULL, FREERDP_ADDIN_CHANNEL_STATIC | FREERDP_ADDIN_CHANNEL_ENTRYEX);
	return entry &&
	       freerdp_channels_client_load_ex(ctx->channels, ctx->settings,
	                                       WINPR_FUNC_PTR_CAST(entry, PVIRTUALCHANNELENTRYEX),
	                                       ctx->settings) == CHANNEL_RC_OK;
}

BOOL web_devices_load(rdpContext* ctx, BYTE flags)
{
	if (!(flags & WEB_DEVICES))
		return TRUE;
	atomic_store(&features, flags);
	const char* location[] = { LOCATION_CHANNEL_NAME };
	return web_audio_load(ctx) && web_camera_load(ctx) && web_clipboard_load(ctx) &&
	       freerdp_client_add_dynamic_channel(ctx->settings, 1, location);
}

void web_devices_channel(const char* name, void* iface)
{
	if (!atomic_load(&features) || !name)
		return;
	if (!strcmp(name, CLIPRDR_SVC_CHANNEL_NAME))
		web_clipboard_channel(iface);
	else if (!strcmp(name, LOCATION_DVC_CHANNEL_NAME))
	{
		pthread_mutex_lock(&geoLock);
		if (pending)
			web_device_send(CANCEL, pending, NULL, 0);
		pending = 0;
		geo = iface;
		if (geo)
		{
			geo->LocationStart = location_start;
			geo->LocationStop = location_stop;
		}
		pthread_mutex_unlock(&geoLock);
	}
}

void web_devices_tick(void)
{
	if (!atomic_load(&features))
		return;
	web_audio_tick();
	web_camera_tick();
	web_clipboard_tick();
	for (unsigned i = 0; i < LANES; i++)
		pump(i);
}

void web_devices_stop(void)
{
	if (!atomic_exchange(&features, 0))
		return;
	pthread_mutex_lock(&geoLock);
	geo = NULL;
	pending = 0;
	pthread_mutex_unlock(&geoLock);
	web_audio_stop();
	web_camera_stop();
	web_clipboard_stop();
	for (unsigned i = 0; i < LANES; ++i)
	{
		while (peek(&output[i]))
			pop(&output[i]);
#ifdef __EMSCRIPTEN__
		while (peek(&input[i]))
			pop(&input[i]);
#else
		free(input[i].packet);
#endif
	}
}
