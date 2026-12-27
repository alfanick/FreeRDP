/* SPDX-License-Identifier: Apache-2.0 */
/**
 * FreeRDP over a pair of WebRTC data channels. The ordered channel carries TCP
 * bytes, the unordered, unreliable channel carries individual RDP-UDP datagrams.
 * TLS, CredSSP and the reliable multitransport tunnel all terminate in FreeRDP.
 */

#include "transport.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

#include <emscripten.h>
#include <emscripten/threading.h>
#include <winpr/handle.h>
#include <winpr/synch.h>
#include <freerdp/transport_io.h>

/* Each queue has one producer (the browser) and one consumer (its RDP worker).
 * Positions are unsigned, monotonically increasing modulo 2^32. Capacities
 * must be powers of two. No browser callback waits for a worker or takes a
 * lock that a worker might hold while dispatching a send to the main thread. */
#define STREAM_BYTES (4u * 1024u * 1024u)
#define UDP_SLOTS 1024u
#define UDP_BYTES 2048u

typedef struct
{
	UINT16 length;
	BYTE bytes[UDP_BYTES];
} WebPacket;

typedef struct
{
	atomic_uint produced;
	atomic_uint consumed;
	atomic_uint generation;
	atomic_bool closed;
} WebQueue;

static struct
{
	WebQueue stream;
	WebQueue datagrams;
	BYTE bytes[STREAM_BYTES];
	WebPacket packets[UDP_SLOTS];
	_Atomic(HANDLE) readable;
	atomic_uint signaling;
	atomic_bool signaled;
	BOOL udp;
} web;

static void wake_queue(WebQueue* queue)
{
	atomic_fetch_add(&queue->generation, 1);
	emscripten_futex_wake(&queue->generation, 1);
}

static BOOL queue_ready(const WebQueue* queue)
{
	return atomic_load(&queue->closed) ||
	       (atomic_load(&queue->produced) != atomic_load(&queue->consumed));
}

static void wait_queue(WebQueue* queue, DWORD timeout)
{
	const unsigned generation = atomic_load(&queue->generation);
	if (timeout && !queue_ready(queue))
		emscripten_futex_wait(&queue->generation, generation, timeout);
}

static void signal_stream(void)
{
	wake_queue(&web.stream);
	/* A WinPR event is also needed by freerdp_get_event_handles(). Coalesce
	 * writes until the stream drains. Only the worker can close this handle. */
	atomic_fetch_add(&web.signaling, 1);
	const HANDLE event = atomic_load(&web.readable);
	if (event && !atomic_exchange(&web.signaled, TRUE))
		(void)SetEvent(event);
	atomic_fetch_sub(&web.signaling, 1);
}

EMSCRIPTEN_KEEPALIVE void web_udp_eof(void)
{
	atomic_store(&web.datagrams.closed, TRUE);
	wake_queue(&web.datagrams);
}

EMSCRIPTEN_KEEPALIVE void web_eof(void)
{
	atomic_store(&web.stream.closed, TRUE);
	signal_stream();
	web_udp_eof();
}

EMSCRIPTEN_KEEPALIVE void web_receive(int udp, const void* data, int length)
{
	if (!data || (length <= 0))
		return;

	WebQueue* queue = udp ? &web.datagrams : &web.stream;
	if (atomic_load(&queue->closed))
		return;
	const unsigned size = (unsigned)length;
	const unsigned head = atomic_load(&queue->produced);
	const unsigned used = head - atomic_load(&queue->consumed);
	if (udp)
	{
		/* Let RDP-UDP handle a lost datagram. Never truncate or join packets. */
		if ((size > UDP_BYTES) || (used >= UDP_SLOTS))
			return;
		WebPacket* packet = &web.packets[head % UDP_SLOTS];
		packet->length = (UINT16)size;
		memcpy(packet->bytes, data, size);
		atomic_store(&queue->produced, head + 1);
		wake_queue(queue);
		return;
	}

	if (size > STREAM_BYTES - used)
	{
		/* Missing stream bytes would corrupt the TLS record sequence. */
		EM_ASM({ Module.webDiagnostic("wasm-stream-full"); });
		web_eof();
		return;
	}
	const unsigned offset = head % STREAM_BYTES;
	const unsigned first = MIN(size, STREAM_BYTES - offset);
	memcpy(&web.bytes[offset], data, first);
	memcpy(web.bytes, (const BYTE*)data + first, size - first);
	atomic_store(&queue->produced, head + size);
	signal_stream();
}

static BOOL web_send(BOOL udp, const void* data, size_t length)
{
	/* The worker owns data until webSend returns. Copy out of shared WASM
	 * memory since RTCDataChannel.send does not accept SharedArrayBuffer. */
	// clang-format off
	return MAIN_THREAD_EM_ASM_INT({
		try {
			return Module['webSend'](!!$0, HEAPU8.slice($1, $1 + $2)) ? 1 : 0;
		} catch (e) {
			return 0;
		}
	}, udp, data, length);
// clang-format on
}

static int stream_read(WINPR_ATTR_UNUSED void* ctx, void* data, int length)
{
	WebQueue* queue = &web.stream;
	const unsigned tail = atomic_load(&queue->consumed);
	const unsigned available = atomic_load(&queue->produced) - tail;
	if (!available)
	{
		if (atomic_load(&queue->closed))
			return 0;
		errno = EAGAIN;
		return -1;
	}

	const unsigned count = MIN(available, (unsigned)length);
	const unsigned offset = tail % STREAM_BYTES;
	const unsigned first = MIN(count, STREAM_BYTES - offset);
	memcpy(data, &web.bytes[offset], first);
	memcpy((BYTE*)data + first, web.bytes, count - first);
	atomic_store(&queue->consumed, tail + count);
	if (count == available)
	{
		(void)ResetEvent(atomic_load(&web.readable));
		atomic_store(&web.signaled, FALSE);
		/* Close the race with a producer that saw an already signaled event. */
		if (queue_ready(queue))
			signal_stream();
		errno = 0;
	}
	return (int)count;
}

static int stream_write(WINPR_ATTR_UNUSED void* ctx, const void* data, int length)
{
	if (!atomic_load(&web.stream.closed) && web_send(FALSE, data, (size_t)length))
		return length;
	web_eof();
	errno = EPIPE;
	return -1;
}

static BOOL stream_wait(WINPR_ATTR_UNUSED void* ctx, BOOL write, DWORD timeout)
{
	if (write)
		return !atomic_load(&web.stream.closed);
	wait_queue(&web.stream, timeout);
	return queue_ready(&web.stream);
}

static HANDLE stream_event(WINPR_ATTR_UNUSED void* ctx)
{
	return atomic_load(&web.readable);
}

static BOOL stream_close(WINPR_ATTR_UNUSED void* ctx)
{
	web_eof();
	const HANDLE event = atomic_exchange(&web.readable, nullptr);
	/* A concurrent producer may already have loaded the event. Only the RDP
	 * worker waits, never the browser thread. */
	while (atomic_load(&web.signaling))
		Sleep(1);
	return !event || CloseHandle(event);
}

// The reliable UDP worker sends many small acknowledgements. Never stall
// that worker behind a frame presentation on the browser thread.
static atomic_uint outstanding;

EMSCRIPTEN_KEEPALIVE void web_sent(void* data)
{
	free(data);
	atomic_fetch_sub(&outstanding, 1);
}

static BOOL datagram_send(WINPR_ATTR_UNUSED void* ctx, const BYTE* data, size_t length)
{
	if (atomic_load(&web.datagrams.closed) || length > UDP_BYTES)
		return FALSE;
	// A saturated queue is packet loss. The inner transport can retransmit.
	if (atomic_fetch_add(&outstanding, 1) >= 256)
	{
		atomic_fetch_sub(&outstanding, 1);
		return TRUE;
	}
	void* copy = malloc(length);
	if (!copy)
	{
		atomic_fetch_sub(&outstanding, 1);
		return FALSE;
	}
	memcpy(copy, data, length);
	// clang-format off
	MAIN_THREAD_ASYNC_EM_ASM({
		try {
			if (!Module['webSend'](true, HEAPU8.slice($0, $0 + $1)))
				_web_udp_eof();
		} finally { _web_sent($0); }
	}, copy, length);
// clang-format on
return TRUE;
}

static int datagram_receive(WINPR_ATTR_UNUSED void* ctx, BYTE* data, size_t capacity)
{
	WebQueue* queue = &web.datagrams;
	if (atomic_load(&queue->closed))
		return -1;
	const unsigned tail = atomic_load(&queue->consumed);
	if (tail == atomic_load(&queue->produced))
		return 0;
	const WebPacket* packet = &web.packets[tail % UDP_SLOTS];
	const UINT16 length = packet->length;
	if (length > capacity)
		return -1;
	memcpy(data, packet->bytes, length);
	atomic_store(&queue->consumed, tail + 1);
	return length;
}

static void datagram_wait(WINPR_ATTR_UNUSED void* ctx, DWORD timeout)
{
	wait_queue(&web.datagrams, timeout);
}

static rdpTransportLayer* stream_connect(rdpTransport* transport,
                                         WINPR_ATTR_UNUSED const char* hostname,
                                         WINPR_ATTR_UNUSED int port,
                                         WINPR_ATTR_UNUSED DWORD timeout)
{
	if (atomic_load(&web.readable) || atomic_load(&web.stream.closed))
		return nullptr;
	if (web.udp)
	{
		/* Keep each RDP-UDP packet within one Pion SCTP DATA chunk (MTU 1191
		 * including the SCTP headers). 1132 is the RDPEUDP protocol minimum. */
		const rdpTransportDatagramIo io = { .Send = datagram_send,
			                                .Receive = datagram_receive,
			                                .Wait = datagram_wait,
			                                .maxMtu = 1132 };
		if (!freerdp_set_datagram_io(transport, &io))
			return nullptr;
	}
	rdpTransportLayer* layer = transport_layer_new(transport, 0);
	if (!layer)
		return nullptr;
	const HANDLE event = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	if (!event)
	{
		transport_layer_free(layer);
		return nullptr;
	}
	atomic_store(&web.readable, event);
	if (queue_ready(&web.stream))
		signal_stream();
	layer->Read = stream_read;
	layer->Write = stream_write;
	layer->Wait = stream_wait;
	layer->Close = stream_close;
	layer->GetEvent = stream_event;
	return layer;
}

BOOL web_transport_install(freerdp* instance, BOOL udp)
{
	if (!instance || !instance->context || atomic_load(&web.stream.closed))
		return FALSE;
	rdpContext* context = instance->context;
	const rdpTransportIo* defaults = freerdp_get_io_callbacks(context);
	if (!defaults)
		return FALSE;

	web.udp = udp;
	rdpTransportIo io = *defaults;
	io.ConnectLayer = stream_connect;
	const UINT32 flags = udp ? TRANSPORT_TYPE_UDP_FECR | SOFTSYNC_TCP_TO_UDP : 0;
	return freerdp_set_io_callbacks(context, &io) &&
	       freerdp_settings_set_bool(context->settings, FreeRDP_SupportMultitransport, udp) &&
	       freerdp_settings_set_bool(context->settings, FreeRDP_SupportMultitransportUdp, udp) &&
	       freerdp_settings_set_uint32(context->settings, FreeRDP_MultitransportFlags, flags);
}
