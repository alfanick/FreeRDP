/* Modified by the Console RDP project, 2026. Based on FreeRDP 3.33.1. */
/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * MULTITRANSPORT PDUs
 *
 * Copyright 2014 Dell Software <Mike.McDonald@software.dell.com>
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

#include <winpr/assert.h>
#include <winpr/atexit.h>
#include <winpr/sysinfo.h>
#include <winpr/collections.h>
#include <winpr/synch.h>
#include <winpr/winsock.h>
#include <freerdp/config.h>

#if !defined(_WIN32)
#include <netdb.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#endif
#include <freerdp/log.h>
#include <freerdp/multitransport.h>
#include <freerdp/channels/drdynvc.h>

#include "settings.h"
#include "rdp.h"
#include "transport.h"
#include "rdpemt.h"
#include "multitransport.h"

typedef enum
{
	MT_EVENT_READY,
	MT_EVENT_FAILED,
	MT_EVENT_DATA,
	MT_EVENT_AUTODETECT_REQUEST
} MT_EVENT_TYPE;

/* Tunnel events travel from the tunnel thread to the thread that runs the main loop, which is
 * where the Initiate Multitransport Response goes out and where the dynamic channel code is
 * called. */
typedef struct
{
	MT_EVENT_TYPE type;
	wStream* s; /* sealed, at position 0 */
	size_t length;
} mt_event;

/* A failed migrated session cannot resume its DVC stream on TCP. Keep
 * reconnects on TCP briefly, scoped to this process and endpoint pair.
 * No client source ports, account names, cookies or persistent state. */
typedef struct
{
	struct sockaddr_storage local;
	struct sockaddr_storage peer;
	UINT64 until;
} mt_retry;

struct rdp_multitransport
{
	rdpRdp* rdp;

	MultiTransportRequestCb MtRequest;
	MultiTransportResponseCb MtResponse;

	/* server-side data */
	UINT32 reliableReqId;
	SOCKET listener;
	mt_retry endpoint;
	BOOL media;
	BOOL created;
	BOOL accepted;
	BOOL switching;
	UINT64 syncDeadline;
	FreeRDP_MultitransportStats stats;

	/* client-side data */
	CRITICAL_SECTION lock;
	HANDLE event;
	wQueue* events;
	rdpEmt* reliable;
	FreeRDP_MultitransportTunnelState reliableState;
	BOOL reliableResponseSent;

	/* Written on the thread that runs the main loop, which reads them there without locking:
	 * receiving tunnel data must not wait for a sender, which holds lock while it writes to the
	 * tunnel. The tunnel thread reads them only while it hands data on directly, see
	 * multitransport_direct. */
	FreeRDP_MultitransportDvcCallbacks callbacks;
	void* custom;

	/* Main loop thread only: the connection was ended because its tunnel broke down. */
	BOOL endedConnection;

	/* Set by the tunnel thread when it could not queue an event, received data that was
	 * acknowledged to the server already among them. Accessed with Interlocked functions. */
	LONG tunnelEventLost;
};

enum
{
	RDPTUNNEL_ACTION_CREATEREQUEST = 0x00,
	RDPTUNNEL_ACTION_CREATERESPONSE = 0x01,
	RDPTUNNEL_ACTION_DATA = 0x02
};

#define TAG FREERDP_TAG("core.multitransport")

#if defined(WITH_RDPEUDP)
static INIT_ONCE retryOnce = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION retryLock;
static mt_retry retryTable[16];

static void retry_free(void)
{
	DeleteCriticalSection(&retryLock);
}

static BOOL CALLBACK retry_init(WINPR_ATTR_UNUSED PINIT_ONCE once, WINPR_ATTR_UNUSED PVOID param,
                                WINPR_ATTR_UNUSED PVOID* context)
{
	if (!InitializeCriticalSectionAndSpinCount(&retryLock, 4000))
		return FALSE;
	(void)winpr_atexit(retry_free);
	return TRUE;
}

static BOOL retry_match(const mt_retry* a, const mt_retry* b)
{
	if (a->local.ss_family != b->local.ss_family)
		return FALSE;
	if (a->local.ss_family == AF_INET)
	{
		const struct sockaddr_in* x = (const struct sockaddr_in*)&a->local;
		const struct sockaddr_in* y = (const struct sockaddr_in*)&b->local;
		const struct sockaddr_in* p = (const struct sockaddr_in*)&a->peer;
		const struct sockaddr_in* q = (const struct sockaddr_in*)&b->peer;
		return x->sin_port == y->sin_port && x->sin_addr.s_addr == y->sin_addr.s_addr &&
		       p->sin_addr.s_addr == q->sin_addr.s_addr;
	}
	if (a->local.ss_family == AF_INET6)
	{
		const struct sockaddr_in6* x = (const struct sockaddr_in6*)&a->local;
		const struct sockaddr_in6* y = (const struct sockaddr_in6*)&b->local;
		const struct sockaddr_in6* p = (const struct sockaddr_in6*)&a->peer;
		const struct sockaddr_in6* q = (const struct sockaddr_in6*)&b->peer;
		return x->sin6_port == y->sin6_port && x->sin6_scope_id == y->sin6_scope_id &&
		       !memcmp(&x->sin6_addr, &y->sin6_addr, sizeof(x->sin6_addr)) &&
		       !memcmp(&p->sin6_addr, &q->sin6_addr, sizeof(p->sin6_addr));
	}
	return FALSE;
}

static BOOL server_cooldown(const mt_retry* endpoint, BOOL failed)
{
	if (!InitOnceExecuteOnce(&retryOnce, retry_init, nullptr, nullptr))
		return TRUE;
	const UINT64 now = GetTickCount64();
	BOOL blocked = FALSE;
	EnterCriticalSection(&retryLock);
	mt_retry* oldest = &retryTable[0];
	for (size_t i = 0; i < ARRAYSIZE(retryTable); i++)
	{
		mt_retry* entry = &retryTable[i];
		if (entry->until <= now)
			memset(entry, 0, sizeof(*entry));
		else if (retry_match(entry, endpoint))
		{
			blocked = TRUE;
			oldest = entry;
			break;
		}
		if (entry->until < oldest->until)
			oldest = entry;
	}
	if (failed)
	{
		*oldest = *endpoint;
		oldest->until = now + 30000;
	}
	LeaveCriticalSection(&retryLock);
	return blocked;
}
#endif

void multitransport_server_failed(rdpMultitransport* multi)
{
#if defined(WITH_RDPEUDP)
	if (multi->switching && multi->endpoint.local.ss_family &&
	    !server_cooldown(&multi->endpoint, TRUE))
		WLog_WARN(TAG, "UDP stream lost, reconnects from this peer use TCP for 30 seconds");
#else
	WINPR_UNUSED(multi);
#endif
}

state_run_t multitransport_recv_request(rdpMultitransport* multi, wStream* s)
{
	WINPR_ASSERT(multi);
	rdpSettings* settings = multi->rdp->settings;

	if (freerdp_settings_get_bool(settings, FreeRDP_ServerMode))
	{
		WLog_ERR(TAG, "not expecting a multi-transport request in server mode");
		return STATE_RUN_FAILED;
	}

	if (!Stream_CheckAndLogRequiredLength(TAG, s, 24))
		return STATE_RUN_FAILED;

	UINT32 requestId = 0;
	UINT16 requestedProto = 0;
	UINT16 reserved = 0;
	const BYTE* cookie = nullptr;

	Stream_Read_UINT32(s, requestId);      /* requestId (4 bytes) */
	Stream_Read_UINT16(s, requestedProto); /* requestedProtocol (2 bytes) */
	Stream_Read_UINT16(s, reserved);       /* reserved (2 bytes) */
	cookie = Stream_ConstPointer(s);
	Stream_Seek(s, RDPUDP_COOKIE_LEN); /* securityCookie (16 bytes) */
	if (reserved != 0)
	{
		/*
		 * If the reserved filed is not 0 the request PDU seems to contain some extra data.
		 * If the reserved value is 1, then two bytes of 0 (probably a version field)
		 * are followed by a JSON payload (not null terminated, until the end of the packet.
		 * There seems to be no dedicated length field)
		 *
		 * for now just ignore all that
		 */
		WLog_WARN(TAG,
		          "reserved is %" PRIu16 " instead of 0, skipping %" PRIuz "bytes of unknown data",
		          reserved, Stream_GetRemainingLength(s));
		if (!Stream_SafeSeek(s, Stream_GetRemainingLength(s)))
			return STATE_RUN_FAILED;
	}

	WINPR_ASSERT(multi->MtRequest);
	return multi->MtRequest(multi, requestId, requestedProto, cookie);
}

WINPR_ATTR_NODISCARD
static BOOL multitransport_request_send(rdpMultitransport* multi, UINT32 reqId, UINT16 reqProto,
                                        const BYTE* cookie)
{
	WINPR_ASSERT(multi);
	WINPR_ASSERT(cookie);
	UINT16 sec_flags = 0;
	wStream* s = rdp_message_channel_pdu_init(multi->rdp, &sec_flags);
	if (!s)
		return FALSE;

	if (!Stream_EnsureRemainingCapacity(s, 24))
	{
		Stream_Release(s);
		return FALSE;
	}

	Stream_Write_UINT32(s, reqId);              /* requestId (4 bytes) */
	Stream_Write_UINT16(s, reqProto);           /* requestedProtocol (2 bytes) */
	Stream_Zero(s, 2);                          /* reserved (2 bytes) */
	Stream_Write(s, cookie, RDPUDP_COOKIE_LEN); /* securityCookie (16 bytes) */

	return rdp_send_message_channel_pdu(multi->rdp, s, sec_flags | SEC_TRANSPORT_REQ);
}

static void multitransport_tunnel_event(void* custom, rdpEmt* emt, RDPEMT_EVENT event,
                                        const BYTE* data, size_t length);

static void close_listener(rdpMultitransport* multi)
{
	if (multi->listener != INVALID_SOCKET)
	{
		closesocket(multi->listener);
		multi->listener = INVALID_SOCKET;
	}
}

state_run_t multitransport_server_request(rdpMultitransport* multi, UINT16 reqProto)
{
	WINPR_ASSERT(multi);
#if defined(WITH_RDPEUDP)
	if (multi->listener == INVALID_SOCKET)
		return STATE_RUN_CONTINUE;

	rdpRdp* rdp = multi->rdp;
	const UINT32 required = TRANSPORT_TYPE_UDP_FECR | SOFTSYNC_TCP_TO_UDP;
	const UINT32 flags = freerdp_settings_get_uint32(rdp->settings, FreeRDP_MultitransportFlags);
	rdpTls* tls = transport_get_tls(rdp->transport);
	if (reqProto != INITIATE_REQUEST_PROTOCOL_UDPFECR || !rdp->mcs->messageChannelId ||
	    !freerdp_settings_get_bool(rdp->settings, FreeRDP_SupportMultitransport) ||
	    (flags & required) != required || !tls || !tls->ssl || !SSL_is_init_finished(tls->ssl))
	{
		WLog_INFO(TAG, "Using TCP (negotiated flags 0x%08" PRIx32 ")", flags);
		close_listener(multi);
		return STATE_RUN_CONTINUE;
	}

	BYTE cookie[RDPUDP_COOKIE_LEN] = WINPR_C_ARRAY_INIT;
	if (winpr_RAND(&multi->reliableReqId, sizeof(multi->reliableReqId)) < 0 ||
	    winpr_RAND(cookie, sizeof(cookie)) < 0)
	{
		close_listener(multi);
		return STATE_RUN_CONTINUE;
	}
	rdpEmt* emt =
	    rdpemt_accept(WLog_Get(TAG), multi->reliableReqId, cookie, multi->listener,
	                  &multi->endpoint.peer, tls->ssl, multitransport_tunnel_event, multi);
	multi->listener = INVALID_SOCKET;
	if (!emt)
	{
		OPENSSL_cleanse(cookie, sizeof(cookie));
		WLog_WARN(TAG, "UDP listener setup failed, continuing on TCP");
		return STATE_RUN_CONTINUE;
	}
	EnterCriticalSection(&multi->lock);
	multi->reliable = emt;
	multi->reliableState = FREERDP_MULTITRANSPORT_TUNNEL_PENDING;
	LeaveCriticalSection(&multi->lock);
	WLog_INFO(TAG, "Requesting reliable UDP over TLS with Soft-Sync");
	const BOOL sent = multitransport_request_send(multi, multi->reliableReqId, reqProto, cookie);
	OPENSSL_cleanse(cookie, sizeof(cookie));
	return sent ? STATE_RUN_CONTINUE : STATE_RUN_FAILED;
#else
	WINPR_UNUSED(reqProto);
	WINPR_UNUSED(multitransport_request_send);
	return STATE_RUN_CONTINUE;
#endif
}

BOOL multitransport_client_send_response(rdpMultitransport* multi, UINT32 reqId, HRESULT hr)
{
	WINPR_ASSERT(multi);

	UINT16 sec_flags = 0;
	wStream* s = rdp_message_channel_pdu_init(multi->rdp, &sec_flags);
	if (!s)
		return FALSE;

	if (!Stream_EnsureRemainingCapacity(s, 28))
	{
		Stream_Release(s);
		return FALSE;
	}

	Stream_Write_UINT32(s, reqId); /* requestId (4 bytes) */

	/* [MS-RDPBCGR] 2.2.15.2 Client Initiate Multitransport Response PDU defines this as 4byte
	 * UNSIGNED but https://learn.microsoft.com/en-us/windows/win32/learnwin32/error-codes-in-com
	 * defines this as signed... assume the spec is (implicitly) assuming twos complement. */
	Stream_Write_INT32(s, hr); /* HResult (4 bytes) */
	return rdp_send_message_channel_pdu(multi->rdp, s, sec_flags | SEC_TRANSPORT_RSP);
}

state_run_t multitransport_recv_response(rdpMultitransport* multi, wStream* s)
{
	WINPR_ASSERT(multi && multi->rdp);
	WINPR_ASSERT(s);

	rdpSettings* settings = multi->rdp->settings;
	WINPR_ASSERT(settings);

	if (!freerdp_settings_get_bool(settings, FreeRDP_ServerMode))
	{
		WLog_ERR(TAG, "client is not expecting a multi-transport resp packet");
		return STATE_RUN_FAILED;
	}

	if (!Stream_CheckAndLogRequiredLength(TAG, s, 8))
		return STATE_RUN_FAILED;

	UINT32 requestId = 0;
	UINT32 hr = 0;

	Stream_Read_UINT32(s, requestId); /* requestId (4 bytes) */
	Stream_Read_UINT32(s, hr);        /* hrResponse (4 bytes) */

	state_run_t res = STATE_RUN_SUCCESS;
	IFCALLRET(multi->MtResponse, res, multi, requestId, hr);
	return res;
}

WINPR_ATTR_NODISCARD
static BOOL multitransport_soft_sync(const rdpMultitransport* multi)
{
	WINPR_ASSERT(multi);
	WINPR_ASSERT(multi->rdp);
	const UINT32 flags =
	    freerdp_settings_get_uint32(multi->rdp->settings, FreeRDP_MultitransportFlags);
	return (flags & SOFTSYNC_TCP_TO_UDP) != 0;
}

WINPR_ATTR_NODISCARD
static state_run_t multitransport_decline(rdpMultitransport* multi, UINT32 reqId)
{
	WINPR_ASSERT(multi);
	return multitransport_client_send_response(multi, reqId, E_ABORT) ? STATE_RUN_SUCCESS
	                                                                  : STATE_RUN_FAILED;
}

static void mt_event_free(void* obj)
{
	mt_event* ev = obj;
	if (!ev)
		return;
	if (ev->s)
		Stream_Release(ev->s);
	free(ev);
}

/* Runs on the tunnel thread, once multitransport_direct has let it. */
WINPR_ATTR_NODISCARD
static BOOL multitransport_direct_data(void* custom, wStream* s)
{
	rdpMultitransport* multi = custom;
	WINPR_ASSERT(multi);
	return multi->callbacks.TunnelDataReceived(multi->custom, TUNNELTYPE_UDPFECR, s);
}

/* Runs on the tunnel thread. */
static void multitransport_tunnel_event(void* custom, rdpEmt* emt, RDPEMT_EVENT event,
                                        const BYTE* data, size_t length)
{
	rdpMultitransport* multi = custom;
	WINPR_ASSERT(multi);
	WINPR_UNUSED(emt);

	mt_event* ev = nullptr;
	if (Queue_Count(multi->events) > 4096)
		goto fail;
	ev = calloc(1, sizeof(mt_event));
	if (!ev)
		goto fail;

	switch (event)
	{
		case RDPEMT_EVENT_READY:
			ev->type = MT_EVENT_READY;
			break;
		case RDPEMT_EVENT_FAILED:
			ev->type = MT_EVENT_FAILED;
			break;
		case RDPEMT_EVENT_AUTODETECT_REQUEST:
		case RDPEMT_EVENT_DATA:
		default:
			ev->type = (event == RDPEMT_EVENT_AUTODETECT_REQUEST) ? MT_EVENT_AUTODETECT_REQUEST
			                                                      : MT_EVENT_DATA;
			if (length == 0)
				break; /* nothing to hand up, malloc(0) may return nullptr */
			WINPR_ASSERT(data);
			/* the receiver takes this stream over, the data is not copied again on the way */
			ev->s = Stream_New(nullptr, length);
			if (!ev->s)
				goto fail;
			Stream_Write(ev->s, data, length);
			Stream_SealLength(ev->s);
			Stream_ResetPosition(ev->s);
			ev->length = length;
			break;
	}

	if (!Queue_Enqueue(multi->events, ev))
		goto fail;
	// NOLINTNEXTLINE(clang-analyzer-unix.Malloc): Queue_Enqueue takes ownership of ev
	(void)SetEvent(multi->event);
	return;

fail:
	/* A lost event leaves the tunnel in an unknown state, the main loop ends the connection. */
	mt_event_free(ev);
	/* compare-exchange: WinPR's InterlockedExchange reads the old value non-atomically */
	if (InterlockedCompareExchange(&multi->tunnelEventLost, 1, 0) == 0)
		WLog_ERR(TAG, "out of memory, a UDP tunnel event was lost");
	(void)SetEvent(multi->event);
}

/* The UDP listener sits on the same address and port as the TCP one. */
WINPR_ATTR_NODISCARD
static BOOL multitransport_resolve_server(const rdpSettings* settings,
                                          struct sockaddr_storage* address, size_t* length)
{
	WINPR_ASSERT(settings);
	WINPR_ASSERT(address);
	WINPR_ASSERT(length);

	const char* hostname = freerdp_settings_get_string(settings, FreeRDP_ServerHostname);
	if (!hostname)
		return FALSE;

	char port[16] = WINPR_C_ARRAY_INIT;
	(void)_snprintf(port, sizeof(port), "%" PRIu32,
	                freerdp_settings_get_uint32(settings, FreeRDP_ServerPort));

	struct addrinfo hints = WINPR_C_ARRAY_INIT;
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_DGRAM;
	struct addrinfo* result = nullptr;
	if ((getaddrinfo(hostname, port, &hints, &result) != 0) || !result)
		return FALSE;

	BOOL rc = FALSE;
	if (result->ai_addrlen <= sizeof(*address))
	{
		memcpy(address, result->ai_addr, result->ai_addrlen);
		*length = result->ai_addrlen;
		rc = TRUE;
	}
	freeaddrinfo(result);
	return rc;
}

WINPR_ATTR_NODISCARD
static state_run_t multitransport_client_request(rdpMultitransport* multi, UINT32 reqId,
                                                 UINT16 reqProto, const BYTE* cookie)
{
	WINPR_ASSERT(multi);
	rdpRdp* rdp = multi->rdp;
	WINPR_ASSERT(rdp);
	rdpSettings* settings = rdp->settings;
	WINPR_ASSERT(settings);

	WLog_DBG(TAG, "Initiate Multitransport Request: requestId %" PRIu32 ", protocol 0x%04" PRIx16,
	         reqId, reqProto);

	if (reqProto != INITIATE_REQUEST_PROTOCOL_UDPFECR)
	{
		WLog_INFO(TAG, "declining lossy UDP, only the reliable transport is implemented");
		return multitransport_decline(multi, reqId);
	}

	if (!rdpemt_is_supported())
	{
		WLog_DBG(TAG, "declining UDP, built without -DWITH_RDPEUDP=ON");
		return multitransport_decline(multi, reqId);
	}

	if (!freerdp_settings_get_bool(settings, FreeRDP_SupportMultitransportUdp))
	{
		WLog_DBG(TAG, "declining UDP, switching transport disabled (/multitransport:tcp-only)");
		return multitransport_decline(multi, reqId);
	}

	if (!freerdp_settings_get_bool(settings, FreeRDP_SupportMultitransport) ||
	    !(freerdp_settings_get_uint32(settings, FreeRDP_MultitransportFlags) &
	      TRANSPORT_TYPE_UDP_FECR))
		return multitransport_decline(multi, reqId);

	EnterCriticalSection(&multi->lock);
	const BOOL busy = (multi->reliable != nullptr);
	LeaveCriticalSection(&multi->lock);
	if (busy)
	{
		WLog_WARN(TAG, "a reliable UDP tunnel already exists, declining request %" PRIu32, reqId);
		return multitransport_decline(multi, reqId);
	}

	/* The tunnel's TLS session has to end at the server the main connection was verified
	 * against, which needs the main connection to be TLS directly to that server. */
	const BYTE* publicKey = nullptr;
	DWORD publicKeyLength = 0;
	if (!transport_get_public_key(rdp->transport, &publicKey, &publicKeyLength) || !publicKey ||
	    (publicKeyLength == 0))
	{
		WLog_INFO(TAG, "declining UDP, the main connection does not use TLS");
		return multitransport_decline(multi, reqId);
	}

	/* The transport says whether the gateway is used: with /gateway:usage-method:detect the
	 * connection can go to the server directly while FreeRDP_GatewayEnabled stays set. */
	const TRANSPORT_LAYER layer = transport_get_layer(rdp->transport);
	if ((layer == TRANSPORT_LAYER_TSG) || (layer == TRANSPORT_LAYER_TSG_TLS))
	{
		WLog_INFO(TAG, "declining UDP, the main connection goes through a gateway");
		return multitransport_decline(multi, reqId);
	}
	if (freerdp_settings_get_uint32(settings, FreeRDP_ProxyType) != PROXY_TYPE_NONE)
	{
		/* the TCP peer is the proxy, the server's UDP port is not reachable through it */
		WLog_INFO(TAG, "declining UDP, the main connection goes through a proxy");
		return multitransport_decline(multi, reqId);
	}

	struct sockaddr_storage address = WINPR_C_ARRAY_INIT;
	size_t addressLength = 0;
	if (!transport_get_peer_address(rdp->transport, &address, &addressLength) &&
	    !multitransport_resolve_server(settings, &address, &addressLength))
	{
		WLog_INFO(TAG, "declining UDP, the server address is unknown");
		return multitransport_decline(multi, reqId);
	}

	rdpEmt* emt = rdpemt_new(WLog_Get(TAG), reqId, cookie,
	                         freerdp_settings_get_string(settings, FreeRDP_ServerHostname),
	                         publicKey, publicKeyLength, multitransport_tunnel_event, multi);
	if (!emt)
		return multitransport_decline(multi, reqId);

	EnterCriticalSection(&multi->lock);
	multi->reliable = emt;
	multi->reliableState = FREERDP_MULTITRANSPORT_TUNNEL_PENDING;
	multi->reliableResponseSent = FALSE;
	LeaveCriticalSection(&multi->lock);

	if (!rdpemt_start(emt, (const struct sockaddr*)&address, addressLength))
	{
		EnterCriticalSection(&multi->lock);
		multi->reliable = nullptr;
		multi->reliableState = FREERDP_MULTITRANSPORT_TUNNEL_NONE;
		LeaveCriticalSection(&multi->lock);
		rdpemt_free(emt);
		return multitransport_decline(multi, reqId);
	}

	/* The response goes out once the tunnel is up, or has failed. Answering before the server
	 * has accepted the tunnel makes it drop the session. */
	WLog_INFO(TAG, "setting up a reliable UDP tunnel for request %" PRIu32, reqId);
	return STATE_RUN_SUCCESS;
}

/* A failed callback ends the connection like a broken main transport. */
WINPR_ATTR_NODISCARD
static BOOL multitransport_callback_failed(rdpMultitransport* multi, const char* what)
{
	WINPR_ASSERT(multi);
	WINPR_ASSERT(multi->rdp);
	WINPR_ASSERT(what);

	multitransport_server_failed(multi);
	WLog_ERR(TAG, "the dynamic channel code failed to handle %s, ending the connection", what);
	freerdp_set_last_error_if_not(multi->rdp->context, FREERDP_ERROR_CONNECT_TRANSPORT_FAILED);
	return FALSE;
}

WINPR_ATTR_NODISCARD
static BOOL multitransport_notify_state(rdpMultitransport* multi,
                                        FreeRDP_MultitransportTunnelState state)
{
	WINPR_ASSERT(multi);

	if (!multi->callbacks.TunnelStateChanged)
		return TRUE;
	if (!multi->callbacks.TunnelStateChanged(multi->custom, TUNNELTYPE_UDPFECR, state))
		return multitransport_callback_failed(multi, "a tunnel state change");
	return TRUE;
}

/* READY may arrive on either socket first. Neither one alone authorizes DVC traffic. */
static BOOL server_ready(rdpMultitransport* multi)
{
	if (!multi->created || !multi->accepted || !multi->reliable ||
	    multi->reliableState != FREERDP_MULTITRANSPORT_TUNNEL_PENDING)
		return TRUE;
#if defined(WITH_RDPEUDP)
	/* A late TCP accept must never resurrect an expired tunnel. */
	if (!rdpemt_set_deadline(multi->reliable, 0))
		return TRUE;
#endif
	EnterCriticalSection(&multi->lock);
	multi->reliableState = FREERDP_MULTITRANSPORT_TUNNEL_READY;
	LeaveCriticalSection(&multi->lock);
	WLog_INFO(TAG, "Authenticated reliable UDP tunnel ready");
	return multitransport_notify_state(multi, FREERDP_MULTITRANSPORT_TUNNEL_READY);
}

WINPR_ATTR_NODISCARD
static BOOL multitransport_deliver_data(rdpMultitransport* multi, mt_event* ev)
{
	WINPR_ASSERT(multi);
	WINPR_ASSERT(multi->rdp);
	WINPR_ASSERT(ev);

	/* [MS-RDPBCGR] 3.2.5.17: a bandwidth measurement counts the data after the tunnel header */
	rdpAutoDetect* autodetect = multi->rdp->autodetect;
	if (autodetect && autodetect->bandwidthMeasureStarted)
		autodetect->bandwidthMeasureByteCount += WINPR_ASSERTING_INT_CAST(UINT32, ev->length);

	if (!multi->callbacks.TunnelDataReceived || !ev->s)
	{
		WLog_DBG(TAG, "dropping %" PRIuz " bytes of tunnel data, no receiver", ev->length);
		return TRUE;
	}
	/* The data was acknowledged to the server, losing it leaves a hole in the channel stream. */
	wStream* s = ev->s;
	ev->s = nullptr; /* the callback owns it now */
	if (!multi->callbacks.TunnelDataReceived(multi->custom, TUNNELTYPE_UDPFECR, s))
		return multitransport_callback_failed(multi, "tunnel data");
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL multitransport_deliver_autodetect(rdpMultitransport* multi, const mt_event* ev)
{
	WINPR_ASSERT(multi);
	WINPR_ASSERT(multi->rdp);
	WINPR_ASSERT(ev);

	if (!ev->s)
		return TRUE;
	return !state_run_failed(
	    autodetect_recv_tunnel_request(multi->rdp->autodetect, RDP_TRANSPORT_UDP_R, ev->s));
}

WINPR_ATTR_NODISCARD
static BOOL multitransport_handle_event(rdpMultitransport* multi, mt_event* ev)
{
	WINPR_ASSERT(multi);
	WINPR_ASSERT(ev);

	switch (ev->type)
	{
		case MT_EVENT_READY:
		{
			if (multi->rdp->context->ServerMode)
			{
				multi->created = TRUE;
				return server_ready(multi);
			}
			EnterCriticalSection(&multi->lock);
			const UINT32 reqId = multi->reliable ? rdpemt_get_request_id(multi->reliable) : 0;
			const BOOL haveTunnel = multi->reliable != nullptr;
			LeaveCriticalSection(&multi->lock);
			if (!haveTunnel)
				return TRUE;

			/* [MS-RDPBCGR] 2.2.15.2: S_OK only goes to a server that does Soft-Sync. Without
			 * it, success is not reported at all. */
			if (multitransport_soft_sync(multi))
			{
				if (!multitransport_client_send_response(multi, reqId, S_OK))
					return FALSE;
			}

			EnterCriticalSection(&multi->lock);
			multi->reliableResponseSent = TRUE;
			multi->reliableState = FREERDP_MULTITRANSPORT_TUNNEL_READY;
			LeaveCriticalSection(&multi->lock);
			if (!multitransport_notify_state(multi, FREERDP_MULTITRANSPORT_TUNNEL_READY))
				return FALSE;
		}
		break;

		case MT_EVENT_FAILED:
		{
			EnterCriticalSection(&multi->lock);
			rdpEmt* emt = multi->reliable;
			const BOOL responseSent = multi->reliableResponseSent;
			const BOOL wasReady = multi->reliableState == FREERDP_MULTITRANSPORT_TUNNEL_READY;
			multi->reliable = nullptr;
			multi->reliableState = FREERDP_MULTITRANSPORT_TUNNEL_NONE;
			LeaveCriticalSection(&multi->lock);
			if (!emt)
				return TRUE;

			const UINT32 reqId = rdpemt_get_request_id(emt);
			rdpemt_free(emt);

			if (multi->rdp->context->ServerMode && !multi->switching)
			{
				WLog_INFO(TAG, "UDP setup did not complete, continuing on TCP");
				return multitransport_notify_state(multi, FREERDP_MULTITRANSPORT_TUNNEL_NONE);
			}

			/* Soft-Sync only moves channels from TCP to UDP ([MS-RDPEDYC] 3.1.5.3), there is no
			 * way back. What was in flight on the tunnel is lost in both directions, so the
			 * channels on it cannot carry on over TCP: the connection ends like a broken main
			 * transport, and the client reconnects. */
			if (wasReady || multi->switching)
			{
				multitransport_server_failed(multi);
				WLog_WARN(TAG, "the UDP tunnel broke down, ending the connection");
				multi->endedConnection = TRUE;
				freerdp_set_last_error_if_not(multi->rdp->context,
				                              FREERDP_ERROR_CONNECT_TRANSPORT_FAILED);
				return FALSE;
			}
			if (!responseSent)
			{
				if (!multitransport_client_send_response(multi, reqId, E_ABORT))
					return FALSE;
			}
			if (!multitransport_notify_state(multi, FREERDP_MULTITRANSPORT_TUNNEL_NONE))
				return FALSE;
		}
		break;

		case MT_EVENT_AUTODETECT_REQUEST:
			return multitransport_deliver_autodetect(multi, ev);

		case MT_EVENT_DATA:
		default:
			return multitransport_deliver_data(multi, ev);
	}
	return TRUE;
}

/* Main loop thread. Once the channels know the tunnel is ready and no data waits in events, a
 * channel plugin with its own thread gets tunnel data on the tunnel thread, without the way
 * through the main loop. */
static void multitransport_direct(rdpMultitransport* multi)
{
	WINPR_ASSERT(multi);

	/* reliable and reliableState change on this thread only */
	if (!multi->reliable || (multi->reliableState != FREERDP_MULTITRANSPORT_TUNNEL_READY) ||
	    !multi->callbacks.DataOnTunnelThread || !multi->callbacks.TunnelDataReceived)
		return;
	if (!rdpemt_set_receiver(multi->reliable, multitransport_direct_data, multi, multi->events))
		WLog_DBG(TAG, "tunnel data still waits in events, the main loop comes back for it");
}

BOOL multitransport_check(rdpMultitransport* multi)
{
	WINPR_ASSERT(multi);

	(void)ResetEvent(multi->event);
	if (InterlockedCompareExchange(&multi->tunnelEventLost, 0, 0) != 0)
	{
		multitransport_server_failed(multi);
		WLog_ERR(TAG, "out of memory queueing UDP tunnel events, ending the connection");
		freerdp_set_last_error_if_not(multi->rdp->context, FREERDP_ERROR_CONNECT_TRANSPORT_FAILED);
		return FALSE;
	}
#if defined(WITH_RDPEUDP)
	/* [MS-RDPBCGR] 3.2.5.17: tunnel data that went to the channels directly counts as the main
	 * loop gets here, like the data it hands on below */
	if (multi->reliable)
	{
		const UINT32 direct = rdpemt_take_direct_bytes(multi->reliable);
		rdpAutoDetect* autodetect = multi->rdp->autodetect;
		if (autodetect && autodetect->bandwidthMeasureStarted)
			autodetect->bandwidthMeasureByteCount += direct;
	}
#endif

	BOOL handled = FALSE;
	/* Do not starve TCP input handling when receiving large camera frames. */
	for (size_t n = 0; n < 512 && Queue_Count(multi->events) > 0; n++)
	{
		mt_event* ev = Queue_Dequeue(multi->events);
		if (!ev)
			break;
		const BOOL rc = multitransport_handle_event(multi, ev);
		mt_event_free(ev);
		if (!rc)
			return FALSE;
		handled = TRUE;
	}
	if (Queue_Count(multi->events) > 0)
		(void)SetEvent(multi->event);
	if (multi->syncDeadline && GetTickCount64() > multi->syncDeadline)
		return multitransport_callback_failed(multi, "the pending Soft-Sync response");
	if (handled)
		multitransport_direct(multi);
	return TRUE;
}

HANDLE multitransport_get_event_handle(rdpMultitransport* multi)
{
	WINPR_ASSERT(multi);
	return multi->event;
}

BOOL multitransport_send_autodetect_response(rdpMultitransport* multi, const BYTE* data,
                                             size_t length)
{
	WINPR_ASSERT(multi);

	BOOL rc = FALSE;
	EnterCriticalSection(&multi->lock);
	if (multi->reliable && (multi->reliableState == FREERDP_MULTITRANSPORT_TUNNEL_READY))
		rc = rdpemt_send_subheader(multi->reliable, data, length);
	LeaveCriticalSection(&multi->lock);
	return rc;
}

BOOL multitransport_ended_connection(const rdpMultitransport* multi)
{
	WINPR_ASSERT(multi);
	return multi->endedConnection;
}

void multitransport_reset(rdpMultitransport* multi)
{
	if (!multi)
		return;

	EnterCriticalSection(&multi->lock);
	rdpEmt* emt = multi->reliable;
#if defined(WITH_RDPEUDP)
	if (emt && multi->switching && rdpemt_is_failed(emt))
		multitransport_server_failed(multi);
#endif
	multi->reliable = nullptr;
	multi->reliableState = FREERDP_MULTITRANSPORT_TUNNEL_NONE;
	multi->reliableResponseSent = FALSE;
	close_listener(multi);
	multi->created = FALSE;
	multi->accepted = FALSE;
	multi->switching = FALSE;
	multi->syncDeadline = 0;
	memset(&multi->stats, 0, sizeof(multi->stats));
	LeaveCriticalSection(&multi->lock);
	multi->endedConnection = FALSE;

	rdpemt_free(emt);
	if (multi->events)
	{
		/* not Queue_Clear(), it misses the events of a queue that is exactly full */
		mt_event* ev = nullptr;
		while ((ev = Queue_Dequeue(multi->events)))
			mt_event_free(ev);
	}
	if (InterlockedCompareExchange(&multi->tunnelEventLost, 0, 1) != 0)
		WLog_DBG(TAG, "a lost UDP tunnel event no longer matters, the tunnel is gone");
	if (multi->event)
		(void)ResetEvent(multi->event);
}

WINPR_ATTR_NODISCARD
static state_run_t multitransport_server_handle_response(rdpMultitransport* multi, UINT32 reqId,
                                                         UINT32 hrResponse)
{
	/* Late responses, repeats and responses for another request never restart
	 * the capability exchange. */
	if (!multi->reliable || reqId != multi->reliableReqId || multi->accepted)
		return STATE_RUN_SUCCESS;
	if (hrResponse != S_OK)
	{
		WLog_INFO(TAG, "UDP declined (0x%08" PRIx32 "), continuing on TCP", hrResponse);
		multitransport_reset(multi);
		return STATE_RUN_SUCCESS;
	}
	multi->accepted = TRUE;
	return server_ready(multi) ? STATE_RUN_SUCCESS : STATE_RUN_FAILED;
}

rdpMultitransport* multitransport_new(rdpRdp* rdp, WINPR_ATTR_UNUSED UINT16 protocol)
{
	WINPR_ASSERT(rdp);

	rdpSettings* settings = rdp->settings;
	WINPR_ASSERT(settings);

	rdpMultitransport* multi = calloc(1, sizeof(rdpMultitransport));
	if (!multi)
		return nullptr;

	if (!InitializeCriticalSectionAndSpinCount(&multi->lock, 4000))
	{
		free(multi);
		return nullptr;
	}

	multi->rdp = rdp;
	multi->listener = INVALID_SOCKET;
	multi->event = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	multi->events = Queue_New(TRUE, -1, -1);
	if (!multi->event || !multi->events)
		goto fail;
	{
		wObject* obj = Queue_Object(multi->events);
		obj->fnObjectFree = mt_event_free;
	}

	if (freerdp_settings_get_bool(settings, FreeRDP_ServerMode))
	{
		multi->MtResponse = multitransport_server_handle_response;
	}
	else
	{
		multi->MtRequest = multitransport_client_request;
	}

	return multi;
fail:
	WINPR_PRAGMA_DIAG_PUSH
	WINPR_PRAGMA_DIAG_IGNORED_MISMATCHED_DEALLOC
	multitransport_free(multi);
	WINPR_PRAGMA_DIAG_POP
	return nullptr;
}

void multitransport_free(rdpMultitransport* multitransport)
{
	if (!multitransport)
		return;

	multitransport_reset(multitransport);
	Queue_Free(multitransport->events);
	if (multitransport->event)
		(void)CloseHandle(multitransport->event);
	DeleteCriticalSection(&multitransport->lock);
	free(multitransport);
}

WINPR_ATTR_NODISCARD
static rdpMultitransport* multitransport_from_context(rdpContext* context)
{
	if (!context || !context->rdp)
		return nullptr;
	return context->rdp->multitransport;
}

BOOL freerdp_multitransport_set_dvc_callbacks(rdpContext* context,
                                              const FreeRDP_MultitransportDvcCallbacks* callbacks,
                                              void* custom)
{
	rdpMultitransport* multi = multitransport_from_context(context);
	if (!multi)
		return FALSE;

	/* multitransport_check() reads the hooks without locking, it runs on this thread (channel
	 * events come from freerdp_connect() and freerdp_disconnect(), tunnel events from
	 * freerdp_check_event_handles()). The tunnel thread may be in the old TunnelDataReceived:
	 * once it is back to raising events, it is out of it. */
	if (multi->reliable)
		rdpemt_clear_receiver(multi->reliable);
	if (callbacks)
		multi->callbacks = *callbacks;
	else
		memset(&multi->callbacks, 0, sizeof(multi->callbacks));
	multi->custom = callbacks ? custom : nullptr;

	multitransport_direct(multi);
	return TRUE;
}

FreeRDP_MultitransportTunnelState freerdp_multitransport_get_tunnel_state(rdpContext* context,
                                                                          UINT32 tunnelType)
{
	rdpMultitransport* multi = multitransport_from_context(context);
	if (!multi || (tunnelType != TUNNELTYPE_UDPFECR))
		return FREERDP_MULTITRANSPORT_TUNNEL_NONE;

	EnterCriticalSection(&multi->lock);
	const FreeRDP_MultitransportTunnelState state = multi->reliableState;
	LeaveCriticalSection(&multi->lock);
	return state;
}

BOOL freerdp_multitransport_send_dvc(rdpContext* context, UINT32 tunnelType, const BYTE* data,
                                     size_t length)
{
	rdpMultitransport* multi = multitransport_from_context(context);
	if (!multi || (tunnelType != TUNNELTYPE_UDPFECR))
		return FALSE;

	BOOL rc = FALSE;
	EnterCriticalSection(&multi->lock);
	if (multi->reliable && (multi->reliableState == FREERDP_MULTITRANSPORT_TUNNEL_READY))
		rc = rdpemt_send_data(multi->reliable, data, length);
	LeaveCriticalSection(&multi->lock);
	return rc;
}

BOOL freerdp_multitransport_server_enable(rdpContext* context, const char* bindAddress,
                                          const char* interfaceName, BOOL media)
{
	rdpMultitransport* multi = multitransport_from_context(context);
	if (!multi || !context->ServerMode || !context->peer || multi->reliable ||
	    multi->listener != INVALID_SOCKET)
		return FALSE;
	rdpSettings* settings = context->settings;
	if (!freerdp_settings_set_bool(settings, FreeRDP_SupportMultitransport, FALSE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_SupportMultitransportUdp, FALSE) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_MultitransportFlags, 0))
		return FALSE;
#if defined(WITH_RDPEUDP)
	struct sockaddr_storage local = WINPR_C_ARRAY_INIT;
	size_t length = 0;
	size_t peerLength = 0;
	if (!bindAddress || !transport_get_local_address(context->rdp->transport, &local, &length) ||
	    !transport_get_peer_address(context->rdp->transport, &multi->endpoint.peer, &peerLength) ||
	    local.ss_family != multi->endpoint.peer.ss_family)
		return FALSE;
	if (local.ss_family == AF_INET)
	{
		const struct sockaddr_in* a = (const struct sockaddr_in*)&local;
		struct in_addr ip = WINPR_C_ARRAY_INIT;
		if (!a->sin_port || inet_pton(AF_INET, bindAddress, &ip) != 1 || ip.s_addr == INADDR_ANY ||
		    ip.s_addr != a->sin_addr.s_addr)
			return FALSE;
	}
	else if (local.ss_family == AF_INET6)
	{
		const struct sockaddr_in6* a = (const struct sockaddr_in6*)&local;
		struct in6_addr ip = WINPR_C_ARRAY_INIT;
		if (!a->sin6_port || inet_pton(AF_INET6, bindAddress, &ip) != 1 ||
		    IN6_IS_ADDR_UNSPECIFIED(&ip) || IN6_IS_ADDR_V4MAPPED(&ip) ||
		    memcmp(&ip, &a->sin6_addr, sizeof(ip)) != 0)
			return FALSE;
	}
	else
		return FALSE;
	multi->endpoint.local = local;
	if (server_cooldown(&multi->endpoint, FALSE))
	{
		WLog_INFO(TAG, "Using TCP during this peer's UDP retry interval");
		return FALSE;
	}
	/* Exclusive while this peer owns it. A concurrent connection stays on
	 * TCP, never sharing an unauthenticated socket with another session. */
	multi->listener = _socket(local.ss_family, SOCK_DGRAM, IPPROTO_UDP);
	if (multi->listener == INVALID_SOCKET)
		return FALSE;
	if (interfaceName)
	{
#ifdef SO_BINDTODEVICE
		const size_t n = strlen(interfaceName);
		if (!n || n >= 16 ||
		    _setsockopt(multi->listener, SOL_SOCKET, SO_BINDTODEVICE, interfaceName,
		                WINPR_ASSERTING_INT_CAST(int, n + 1)) != 0)
			goto fail;
#else
		goto fail;
#endif
	}
	if (_bind(multi->listener, (struct sockaddr*)&local, WINPR_ASSERTING_INT_CAST(int, length)) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_MultitransportFlags,
	                                 TRANSPORT_TYPE_UDP_FECR | SOFTSYNC_TCP_TO_UDP) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_SupportMultitransportUdp, TRUE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_SupportMultitransport, TRUE))
		goto fail;
	multi->media = media;
	multi->MtResponse = multitransport_server_handle_response;
	return TRUE;
fail:
	close_listener(multi);
#else
	WINPR_UNUSED(bindAddress);
	WINPR_UNUSED(interfaceName);
	WINPR_UNUSED(media);
#endif
	return FALSE;
}

BOOL multitransport_server_media(const rdpMultitransport* multi)
{
	return multi && multi->media;
}

void multitransport_server_sync(rdpMultitransport* multi, BOOL pending, BOOL active)
{
	multi->switching = pending || active;
	multi->syncDeadline = pending ? GetTickCount64() + 8000 : 0;
#if defined(WITH_RDPEUDP)
	if (multi->reliable)
		(void)rdpemt_set_deadline(multi->reliable, multi->syncDeadline);
#endif
}

void multitransport_server_route(rdpMultitransport* multi, mt_dvc_kind kind, size_t length)
{
	EnterCriticalSection(&multi->lock);
	switch (kind)
	{
		case MT_DVC_GFX:
			multi->stats.gfxBytes += length;
			multi->stats.gfx = TRUE;
			break;
		case MT_DVC_CAMERA:
			multi->stats.cameraBytes += length;
			multi->stats.media = TRUE;
			break;
		case MT_DVC_AUDIO:
			multi->stats.audioBytes += length;
			multi->stats.media = TRUE;
			break;
		case MT_DVC_MICROPHONE:
			multi->stats.microphoneBytes += length;
			multi->stats.media = TRUE;
			break;
		default:
			break;
	}
	LeaveCriticalSection(&multi->lock);
}

BOOL freerdp_multitransport_server_get_stats(rdpContext* context,
                                             FreeRDP_MultitransportStats* stats)
{
	rdpMultitransport* multi = multitransport_from_context(context);
	if (!multi || !context->ServerMode || !stats)
		return FALSE;
	EnterCriticalSection(&multi->lock);
	*stats = multi->stats;
	stats->ready = multi->reliableState == FREERDP_MULTITRANSPORT_TUNNEL_READY;
#if defined(WITH_RDPEUDP)
	if (multi->reliable)
		rdpemt_get_stats(multi->reliable, stats);
#endif
	LeaveCriticalSection(&multi->lock);
	return TRUE;
}
