/* Modified by the Console RDP project, 2026. */
/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Server side of the reliable UDP multitransport tunnel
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

#include <stddef.h>
#include <string.h>

#include <winpr/atexit.h>
#include <winpr/sysinfo.h>
#include <winpr/assert.h>
#include <winpr/interlocked.h>
#include <winpr/synch.h>
#include <winpr/winsock.h>
#include <freerdp/config.h>

#if !defined(_WIN32)
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#endif
#include <freerdp/log.h>
#include <freerdp/server/udp.h>
#include <freerdp/channels/rdpgfx.h>
#include <freerdp/channels/rdpsnd.h>
#include <freerdp/channels/audin.h>
#include <freerdp/channels/rdpecam.h>

#include "settings.h"
#include "rdp.h"
#include "transport.h"
#include "rdpemt.h"
#include "udplistener.h"
#include "udplistener_internal.h"
#include "multitransport_internal.h"
#include "../crypto/certificate.h"
#include "../crypto/privatekey.h"

#define TAG FREERDP_TAG("core.multitransport")

/* Upper bound on tunnel data queued for the main loop. Since data is already acked and
 * cannot be retransmitted, exceeding this limit ends the connection to prevent server
 * memory exhaustion if the main loop is blocked (e.g. on a write). The tunnel stops taking
 * data from the client at MULTITRANSPORT_SERVER_QUEUE_HOLD, so the limit is not reached. */
#define MULTITRANSPORT_SERVER_QUEUE_LIMIT (32 * 1024 * 1024)
/* Above this the tunnel accepts no more data from the client (rdpemt_set_receive_hold): a main
 * loop that is busy or blocked then slows the client down as it would on TCP. */
#define MULTITRANSPORT_SERVER_QUEUE_HOLD (MULTITRANSPORT_SERVER_QUEUE_LIMIT / 2)
/* Per-event overhead (event, stream, and allocations) to ensure many small events do
 * not exceed the memory limit. */
#define MULTITRANSPORT_SERVER_EVENT_COST 128

/* Request headerTypeId per [MS-RDPBCGR] 2.2.14.3 */
#define TYPE_ID_AUTODETECT_REQUEST 0x00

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
		else if (udpsocket_address_equal(&entry->local, (const struct sockaddr*)&endpoint->local,
		                                 sizeof(endpoint->local)) &&
		         udpsocket_address_equal(&entry->peer, (const struct sockaddr*)&endpoint->peer,
		                                 sizeof(endpoint->peer)))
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

void multitransport_server_failed(rdpMultitransport* multi)
{
	if (multi && multi->device[0] && !server_cooldown(&multi->endpoint, TRUE))
		WLog_WARN(TAG, "UDP stream lost, reconnects from this peer use TCP for 30 seconds");
}

BOOL freerdp_multitransport_server_enable(rdpContext* context, const char* bindAddress,
                                          const char* interfaceName, BOOL media)
{
	if (!context || !context->rdp || !context->ServerMode || !context->peer)
		return FALSE;
	rdpMultitransport* multi = context->rdp->multitransport;
	if (!multi || multi->reliable || multi->device[0])
		return FALSE;
	rdpSettings* settings = context->settings;
	if (!freerdp_settings_set_bool(settings, FreeRDP_SupportMultitransport, FALSE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_SupportMultitransportUdp, FALSE) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_MultitransportFlags, 0))
		return FALSE;
#if defined(__linux__) && defined(SO_BINDTODEVICE)
	if (!interfaceName || !interfaceName[0] || strlen(interfaceName) >= sizeof(multi->device))
		return FALSE;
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
	/* The UDP source port is chosen separately from TCP. */
	if (local.ss_family == AF_INET)
		((struct sockaddr_in*)&multi->endpoint.peer)->sin_port = 0;
	else
		((struct sockaddr_in6*)&multi->endpoint.peer)->sin6_port = 0;
	multi->endpoint.local = local;
	if (server_cooldown(&multi->endpoint, FALSE))
	{
		multi->negotiation.state = "cooldown";
		WLog_INFO(TAG, "Using TCP during this peer's UDP retry interval");
		return FALSE;
	}

	/* The upstream listener binds only when the client accepts the capability.
	 * Reject a failed device bind before offering a tunnel to the peer. */
	if (!freerdp_settings_set_uint32(settings, FreeRDP_MultitransportFlags,
	                                 TRANSPORT_TYPE_UDP_FECR | SOFTSYNC_TCP_TO_UDP) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_SupportMultitransportUdp, TRUE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_SupportMultitransport, TRUE))
		return FALSE;
	multi->media = media;
	multi->negotiation.serverFlags = TRANSPORT_TYPE_UDP_FECR | SOFTSYNC_TCP_TO_UDP;
	memcpy(multi->device, interfaceName, strlen(interfaceName) + 1);
	return TRUE;
#else
	WINPR_UNUSED(bindAddress);
	WINPR_UNUSED(interfaceName);
	WINPR_UNUSED(media);
	return FALSE;
#endif
}

typedef enum
{
	MT_DVC_TCP,
	MT_DVC_GFX,
	MT_DVC_AUDIO,
	MT_DVC_MICROPHONE,
	MT_DVC_CAMERA
} mt_dvc_kind;

/* Only these dynamic channels opt into the ordered UDP tunnel. A static
 * rdpsnd, drdynvc itself, clipboard and disk redirection remain on TCP. */
static mt_dvc_kind wts_route_for(const rdpMultitransport* multi, const char* name)
{
	if (strcmp(name, RDPGFX_DVC_CHANNEL_NAME) == 0)
		return MT_DVC_GFX;
	if (!multi->media)
		return MT_DVC_TCP;
	if (strcmp(name, RDPSND_DVC_CHANNEL_NAME) == 0)
		return MT_DVC_AUDIO;
	if (strcmp(name, AUDIN_DVC_CHANNEL_NAME) == 0)
		return MT_DVC_MICROPHONE;
	if (strcmp(name, RDPECAM_CONTROL_DVC_CHANNEL_NAME) != 0)
	{
		static const char* const prefixes[] = { "RDCamera_Device_", "avfoundation-",
			                                    "android-camera-", "/dev/video", "usb-" };
		for (size_t i = 0; i < ARRAYSIZE(prefixes); i++)
		{
			const size_t n = strlen(prefixes[i]);
			if (strncmp(name, prefixes[i], n) == 0 && name[n])
				return MT_DVC_CAMERA;
		}
	}
	return MT_DVC_TCP;
}

BOOL multitransport_server_channel(rdpMultitransport* multi, const char* name)
{
	return !multi || !multi->device[0] || wts_route_for(multi, name) != MT_DVC_TCP;
}

void multitransport_server_record(rdpMultitransport* multi, const char* name, size_t length)
{
	if (!multi || !multi->device[0])
		return;
	const mt_dvc_kind kind = wts_route_for(multi, name);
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
	if (!context || !context->rdp || !context->ServerMode || !stats)
		return FALSE;
	rdpMultitransport* multi = context->rdp->multitransport;
	if (!multi || !multi->device[0])
		return FALSE;
	EnterCriticalSection(&multi->lock);
	*stats = multi->stats;
	stats->ready = multi->reliableState == FREERDP_MULTITRANSPORT_TUNNEL_READY;
	if (multi->reliable)
	{
		rdpUdpSendState state = WINPR_C_ARRAY_INIT;
		rdpemt_get_send_state(multi->reliable, &state);
		stats->queuedBytes = WINPR_ASSERTING_INT_CAST(UINT32, MIN(state.queuedBytes, UINT32_MAX));
		stats->rttMs = state.rttMs;
		stats->version = state.counters.version;
		stats->inFlight = state.counters.inFlight;
		stats->cwnd = state.counters.cwnd;
		/* The one tunnel can be torn down before the peer is disconnected.
		 * Keep its counters monotonic even after the tunnel is gone. */
		stats->sentBytes = multi->stats.sentBytes = state.counters.sentBytes;
		stats->receivedBytes = multi->stats.receivedBytes = state.counters.receivedBytes;
		stats->retransmits = multi->stats.retransmits = state.counters.retransmits;
	}
	LeaveCriticalSection(&multi->lock);
	return TRUE;
}

BOOL freerdp_multitransport_server_get_negotiation(const rdpContext* context,
                                                   FreeRDP_MultitransportNegotiation* result)
{
	if (!context || !context->ServerMode || !context->rdp || !context->rdp->multitransport ||
	    !result)
		return FALSE;
	*result = context->rdp->multitransport->negotiation;
	return TRUE;
}

/* Invokes the application's callback hook; must be called from the main loop thread. */
static void multitransport_server_notify_link_state(rdpMultitransport* multi,
                                                    FreeRDP_UdpLinkState state)
{
	WINPR_ASSERT(multi);
	FreeRDP_MultitransportNegotiation* mt = &multi->negotiation;
	switch (state)
	{
		case FREERDP_UDP_LINK_OFFERED:
			mt->offered = TRUE;
			mt->state = "offered";
			break;
		case FREERDP_UDP_LINK_SYN_RECEIVED:
			if (!mt->reachedReady)
				mt->state = "syn_received";
			break;
		case FREERDP_UDP_LINK_VERIFIED:
			mt->state = "verified";
			break;
		case FREERDP_UDP_LINK_READY:
			mt->reachedReady = TRUE;
			mt->state = "ready";
			break;
		case FREERDP_UDP_LINK_NONE:
			mt->state = "closed";
			break;
	}
	if (multi->udpCallbacks.LinkChanged)
		multi->udpCallbacks.LinkChanged(multi->udpCustom, state);
}

/* What an event adds to serverQueuedBytes. */
WINPR_ATTR_NODISCARD
static LONG multitransport_server_event_cost(size_t length)
{
	return (length > (size_t)(MULTITRANSPORT_SERVER_QUEUE_LIMIT - MULTITRANSPORT_SERVER_EVENT_COST))
	           ? MULTITRANSPORT_SERVER_QUEUE_LIMIT + 1
	           : (LONG)length + MULTITRANSPORT_SERVER_EVENT_COST;
}

/* Runs on the tunnel thread before each client datagram. */
WINPR_ATTR_NODISCARD
static BOOL multitransport_server_receive_hold(void* custom)
{
	rdpMultitransport* multi = custom;
	WINPR_ASSERT(multi);
	return (InterlockedCompareExchange(&multi->serverQueuedBytes, 0, 0) >
	        MULTITRANSPORT_SERVER_QUEUE_HOLD) ||
	       (InterlockedCompareExchange(&multi->serverDataHold, 0, 0) != 0);
}

void multitransport_server_event_taken(rdpMultitransport* multi, const mt_event* ev)
{
	WINPR_ASSERT(multi);
	WINPR_ASSERT(ev);
	if ((ev->type != MT_EVENT_DATA) && (ev->type != MT_EVENT_AUTODETECT))
		return;
	if (!multitransport_is_server(multi))
		return;

	const LONG cost = multitransport_server_event_cost(ev->length);
	LONG queued = InterlockedCompareExchange(&multi->serverQueuedBytes, 0, 0);
	while (TRUE)
	{
		const LONG left = (queued > cost) ? queued - cost : 0;
		const LONG seen = InterlockedCompareExchange(&multi->serverQueuedBytes, left, queued);
		if (seen == queued)
			break;
		queued = seen;
	}
}

void multitransport_hold_tunnel_data(rdpMultitransport* multi, BOOL hold)
{
	if (!multi)
		return;
	/* compare-exchange: WinPR's InterlockedExchange reads the old value non-atomically */
	if (InterlockedCompareExchange(&multi->serverDataHold, hold ? 1 : 0, hold ? 0 : 1) ==
	    (hold ? 0 : 1))
		WLog_DBG(TAG, "tunnel data from the client is %s", hold ? "held back" : "accepted again");
}

BOOL multitransport_tunnel_has_failed(rdpMultitransport* multi)
{
	if (!multi)
		return FALSE;
	EnterCriticalSection(&multi->lock);
	const BOOL failed = multi->reliable && rdpemt_has_failed(multi->reliable);
	LeaveCriticalSection(&multi->lock);
	return failed;
}

/* Runs on the tunnel thread. SYN_RECEIVED and WRITABLE events only set flags that the main
 * loop reads before processing queued events. */
static void multitransport_server_tunnel_event(void* custom, rdpEmt* emt, RDPEMT_EVENT event,
                                               const BYTE* data, size_t length)
{
	rdpMultitransport* multi = custom;
	WINPR_ASSERT(multi);

	switch (event)
	{
		case RDPEMT_EVENT_SYN_RECEIVED:
			if (InterlockedCompareExchange(&multi->serverSynPending, 1, 0) != 0)
				WLog_DBG(TAG,
				         "the main loop has not yet processed the previous SYN received event");
			(void)SetEvent(multi->event);
			break;
		case RDPEMT_EVENT_WRITABLE:
			if (InterlockedCompareExchange(&multi->serverWritablePending, 1, 0) != 0)
				WLog_DBG(TAG, "the main loop has not yet processed the previous writable event");
			(void)SetEvent(multi->event);
			break;
		case RDPEMT_EVENT_RESPONSE_DUE:
			/* Wakeup only; multitransport_tunnel_check handles the timeout. */
			(void)SetEvent(multi->event);
			break;
		case RDPEMT_EVENT_DATA:
		case RDPEMT_EVENT_AUTODETECT:
		{
			const LONG add = multitransport_server_event_cost(length);
			/* Only increment if it fits to ensure the count stays within the limit. */
			BOOL fits = TRUE;
			LONG queued = InterlockedCompareExchange(&multi->serverQueuedBytes, 0, 0);
			while (fits)
			{
				fits = (add <= MULTITRANSPORT_SERVER_QUEUE_LIMIT - queued);
				if (!fits)
					break;
				const LONG seen =
				    InterlockedCompareExchange(&multi->serverQueuedBytes, queued + add, queued);
				if (seen == queued)
					break;
				queued = seen;
			}
			if (!fits)
			{
				/* Data is lost; the main loop will terminate the connection. */
				if (InterlockedCompareExchange(&multi->tunnelEventLost, 1, 0) == 0)
					WLog_ERR(TAG, "client is sending more tunnel data than the server can process");
				(void)SetEvent(multi->event);
				break;
			}
			multitransport_tunnel_event(custom, emt, event, data, length);
			break;
		}
		default:
			multitransport_tunnel_event(custom, emt, event, data, length);
			break;
	}
}

/* Routes client datagrams associated with this cookie to the tunnel flow. */
WINPR_ATTR_NODISCARD
static BOOL multitransport_server_route_flow(rdpMultitransport* multi, rdpEmt* emt)
{
	WINPR_ASSERT(multi);
	WINPR_ASSERT(emt);

	rdpUdpFlow* flow = rdpemt_get_flow(emt);
	if (multi->device[0])
	{
		/* Never delegate a restricted flow to an unrestricted relay. */
		if (multi->udpCallbacks.OfferTunnel)
			return FALSE;
		flow->expectedPeer = multi->endpoint.peer;
		memcpy(flow->device, multi->device, sizeof(flow->device));
	}
	else if (multi->udpCallbacks.OfferTunnel)
		return multi->udpCallbacks.OfferTunnel(multi->udpCustom, flow,
		                                       freerdp_udp_flow_get_cookie_hash(flow));

	/* [MS-RDPEMT] 1.3: The client sends UDP datagrams to the TCP connection's address and
	 * port and only accepts replies from there. On multi-homed hosts, the socket must be
	 * bound to this exact address to prevent the routing table from picking a different
	 * source. */
	struct sockaddr_storage local = WINPR_C_ARRAY_INIT;
	size_t localLength = 0;
	if (!transport_get_local_address(multi->rdp->transport, &local, &localLength))
	{
		WLog_INFO(TAG, "UDP is not offered because the main connection is not using a TCP socket");
		return FALSE;
	}
	if ((local.ss_family != AF_INET) && (local.ss_family != AF_INET6))
	{
		WLog_INFO(TAG, "UDP is not offered because the main connection is not over TCP/IP");
		return FALSE;
	}
	if (multi->device[0] && !udpsocket_address_equal(&multi->endpoint.local,
	                                                 (const struct sockaddr*)&local, localLength))
		return FALSE;
	return udplistener_add_flow_on_address((const struct sockaddr*)&local, localLength, flow);
}

static void multitransport_server_drop_pending_events(rdpMultitransport* multi);

/* Creates the server end of the tunnel for the next request. Uses the main
 * connection's certificate and key for the client to verify the tunnel's TLS session. */
WINPR_ATTR_NODISCARD
static BOOL multitransport_server_start_tunnel(rdpMultitransport* multi)
{
	WINPR_ASSERT(multi);
	WINPR_ASSERT(multi->rdp);
	rdpSettings* settings = multi->rdp->settings;
	WINPR_ASSERT(settings);

	rdpCertificate* cert =
	    freerdp_settings_get_pointer_writable(settings, FreeRDP_RdpServerCertificate);
	const rdpPrivateKey* key = freerdp_settings_get_pointer(settings, FreeRDP_RdpServerRsaKey);
	if (!cert || !key)
	{
		WLog_INFO(TAG, "UDP is not being offered because the server lacks a TLS certificate");
		return FALSE;
	}

	X509* x509 = freerdp_certificate_get_x509(cert);
	if (!x509)
	{
		WLog_INFO(TAG, "UDP not offered because the server certificate lacks X.509 format");
		return FALSE;
	}
	EVP_PKEY* evp = freerdp_key_get_evp_pkey(key);
	if (!evp)
		return FALSE;
	/* The tunnel's TLS signs with RSA or ECDSA on P-256 or P-384 (emt_start_tls). With another
	 * key every handshake would fail, after the client had spent its attempt. */
	const int keyType = EVP_PKEY_base_id(evp);
	const int keyBits = EVP_PKEY_bits(evp);
	if ((keyType != EVP_PKEY_RSA) &&
	    ((keyType != EVP_PKEY_EC) || ((keyBits != 256) && (keyBits != 384))))
	{
		WLog_INFO(TAG, "UDP is not offered: the tunnel's TLS cannot use the server's key type");
		EVP_PKEY_free(evp);
		return FALSE;
	}
	rdpEmt* emt = rdpemt_new_server(WLog_Get(TAG), multi->reliableReqId, multi->reliableCookie,
	                                cert, key, multi->udpCallbacks.ManualWorker,
	                                multitransport_server_tunnel_event, multi);
	EVP_PKEY_free(evp);
	if (!emt)
	{
		WLog_WARN(TAG, "unable to wait for a UDP tunnel, so one will not be offered");
		return FALSE;
	}
	rdpemt_set_receive_hold(emt, multitransport_server_receive_hold);
	/* Apply the main connection's TLS limits to the tunnel. */
	if (!rdpemt_set_tls_settings(emt, freerdp_settings_get_uint16(settings, FreeRDP_TLSMinVersion),
	                             freerdp_settings_get_uint16(settings, FreeRDP_TLSMaxVersion),
	                             freerdp_settings_get_uint32(settings, FreeRDP_TlsSecLevel),
	                             freerdp_settings_get_string(settings, FreeRDP_AllowedTlsCiphers)))
	{
		rdpemt_free(emt);
		return FALSE;
	}
	/* Record start time before OfferTunnel (which may block). The response wakeup fires
	 * RDPEMT_SERVER_RESPONSE_TIMEOUT_MS later. */
	multi->serverOfferTime = GetTickCount64();

	if (!multitransport_server_route_flow(multi, emt))
	{
		WLog_WARN(TAG, "unable to reach client datagrams, not offering a UDP tunnel");
		rdpemt_free(emt);
		return FALSE;
	}

	EnterCriticalSection(&multi->lock);
	/* One request per connection; free any existing tunnel to prevent leaks. */
	rdpEmt* old = multi->reliable;
	/* Under lock: freerdp_peer_set_udp_send_limit() may be called from another thread. */
	rdpemt_set_send_limit(emt, multi->udpSendLimit);
	multi->reliable = emt;
	multi->reliableState = FREERDP_MULTITRANSPORT_TUNNEL_PENDING;
	multi->serverTunnelUp = FALSE;
	multi->serverResponseOk = FALSE;
	LeaveCriticalSection(&multi->lock);
	if (old)
	{
		/* Ensure the application stops using the old flow before it is freed. */
		multitransport_server_notify_link_state(multi, FREERDP_UDP_LINK_NONE);
		rdpemt_free(old);
		multitransport_server_drop_pending_events(multi);
	}
	WLog_INFO(TAG, "proposing a reliable UDP tunnel, request %" PRIu32, multi->reliableReqId);
	multitransport_server_notify_link_state(multi, FREERDP_UDP_LINK_OFFERED);
	return TRUE;
}

/* This server only migrates channels to a tunnel via Soft-Sync on both sides, and
 * only advertises Soft-Sync when configured to offer a tunnel. */
WINPR_ATTR_NODISCARD
static BOOL multitransport_server_has_tunnel(const rdpMultitransport* multi)
{
	WINPR_ASSERT(multi);
	WINPR_ASSERT(multi->rdp);
	const UINT32 flags =
	    freerdp_settings_get_uint32(multi->rdp->settings, FreeRDP_MultitransportFlags);
	return rdpemt_is_supported() && ((flags & (UINT32)SOFTSYNC_TCP_TO_UDP) != 0);
}

MT_REQUEST_MODE multitransport_server_request_mode(rdpMultitransport* multi)
{
	WINPR_ASSERT(multi);

	/* Without Soft-Sync, no tunnel is offered; the connection sequence waits for the client's
	 * response. */
	if (!multitransport_server_has_tunnel(multi))
		return MT_REQUEST_WAIT;

	/* The tunnel waits for the client using this cookie. If it cannot be established, no
	 * request is sent and the connection continues over TCP. */
	if (!multitransport_server_start_tunnel(multi))
		return MT_REQUEST_NONE;

	/* Mimicking Windows, continue the connection sequence immediately; per [MS-RDPBCGR] 1.3.1.1,
	 * the response may arrive in any later state. */
	multi->serverTunnelOffered = TRUE;
	multi->serverResponsePending = TRUE;
	return MT_REQUEST_TUNNEL;
}

BOOL multitransport_is_server(const rdpMultitransport* multi)
{
	WINPR_ASSERT(multi);
	WINPR_ASSERT(multi->rdp);
	return freerdp_settings_get_bool(multi->rdp->settings, FreeRDP_ServerMode);
}

BOOL multitransport_server_tunnel_offered(const rdpMultitransport* multi)
{
	WINPR_ASSERT(multi);
	return multi->serverTunnelOffered;
}

WINPR_ATTR_NODISCARD
static BOOL multitransport_server_check_ready(rdpMultitransport* multi)
{
	WINPR_ASSERT(multi);

	EnterCriticalSection(&multi->lock);
	const BOOL ready = multi->reliable && multi->serverTunnelUp && multi->serverResponseOk &&
	                   (multi->reliableState != FREERDP_MULTITRANSPORT_TUNNEL_READY);
	if (ready)
		multi->reliableState = FREERDP_MULTITRANSPORT_TUNNEL_READY;
	LeaveCriticalSection(&multi->lock);

	if (!ready)
		return TRUE;
	WLog_INFO(TAG, "client accepted the reliable UDP tunnel");
	multitransport_server_notify_link_state(multi, FREERDP_UDP_LINK_READY);
	return multitransport_notify_state(multi, FREERDP_MULTITRANSPORT_TUNNEL_READY);
}

/* Prevent pending flags of the freed tunnel from reaching the application after LinkChanged(NONE).
 */
static void multitransport_server_drop_pending_events(rdpMultitransport* multi)
{
	WINPR_ASSERT(multi);
	/* clear both, a || would skip the second one when the first was set */
	const LONG synPending = InterlockedCompareExchange(&multi->serverSynPending, 0, 1);
	const LONG writable = InterlockedCompareExchange(&multi->serverWritablePending, 0, 1);
	if ((synPending != 0) || (writable != 0))
		WLog_DBG(TAG, "dropped pending SYN and writable events for a terminated tunnel");
}

BOOL multitransport_server_tunnel_ready(rdpMultitransport* multi, BOOL* rc)
{
	WINPR_ASSERT(multi);
	WINPR_ASSERT(rc);

	if (!multitransport_is_server(multi))
		return FALSE;

	EnterCriticalSection(&multi->lock);
	const BOOL tunnel = multi->reliable != nullptr;
	if (tunnel)
		multi->serverTunnelUp = TRUE;
	LeaveCriticalSection(&multi->lock);
	if (tunnel)
		multitransport_server_notify_link_state(multi, FREERDP_UDP_LINK_VERIFIED);
	*rc = multitransport_server_check_ready(multi);
	return TRUE;
}

void multitransport_server_tunnel_closed(rdpMultitransport* multi)
{
	WINPR_ASSERT(multi);
	if (multitransport_is_server(multi))
	{
		multitransport_server_notify_link_state(multi, FREERDP_UDP_LINK_NONE);
		multitransport_server_drop_pending_events(multi);
	}
}

BOOL multitransport_server_response_failed(const rdpMultitransport* multi)
{
	WINPR_ASSERT(multi);
	return multi->serverResponseFailed;
}

WINPR_ATTR_NODISCARD
static state_run_t multitransport_server_process_response(rdpMultitransport* multi, UINT32 reqId,
                                                          UINT32 hrResponse)
{
	WINPR_ASSERT(multi);

	/* The connection sequence does not wait for this PDU, so it may arrive in any state
	 * (the message channel remains open for the session). Only one answer per request is
	 * accepted; it does not change the connection state. */
	if (!multi->serverResponsePending)
	{
		if (reqId == multi->reliableReqId)
		{
			WLog_DBG(TAG, "skipping a duplicate multi-transport response");
			return STATE_RUN_SUCCESS;
		}
		WLog_WARN(TAG, "received an unexpected multi-transport response for request %" PRIu32,
		          reqId);
		return STATE_RUN_FAILED;
	}

	if (reqId != multi->reliableReqId)
	{
		WLog_WARN(TAG,
		          "received multi-transport response for request %" PRIu32 ", but expected %" PRIu32
		          ", ignoring",
		          reqId, multi->reliableReqId);
		return STATE_RUN_SUCCESS;
	}
	multi->serverResponsePending = FALSE;

	EnterCriticalSection(&multi->lock);
	rdpEmt* emt = multi->reliable;
	const BOOL ok = emt && SUCCEEDED((HRESULT)hrResponse);
	if (ok)
		multi->serverResponseOk = TRUE;
	else
	{
		multi->reliable = nullptr;
		multi->reliableState = FREERDP_MULTITRANSPORT_TUNNEL_NONE;
	}
	LeaveCriticalSection(&multi->lock);

	if (!ok && emt)
	{
		WLog_INFO(TAG, "client rejected the UDP tunnel, hrResponse 0x%08" PRIx32, hrResponse);
		/* Application must stop using the flow before it is freed */
		multitransport_server_notify_link_state(multi, FREERDP_UDP_LINK_NONE);
		multi->negotiation.state = "rejected";
		rdpemt_free(emt);
		multitransport_server_drop_pending_events(multi);
	}
	else if (!ok)
		WLog_DBG(TAG, "multi-transport response 0x%08" PRIx32 " received after the tunnel ended",
		         hrResponse);
	else if (!multitransport_server_check_ready(multi))
		return STATE_RUN_FAILED;

	return STATE_RUN_SUCCESS;
}

state_run_t multitransport_server_tunnel_response(rdpMultitransport* multi, UINT32 reqId,
                                                  UINT32 hrResponse)
{
	const state_run_t rc = multitransport_server_process_response(multi, reqId, hrResponse);
	if (state_run_failed(rc))
		multi->serverResponseFailed = TRUE;
	return rc;
}

void multitransport_tunnel_check(rdpMultitransport* multi)
{
	WINPR_ASSERT(multi);
	WINPR_ASSERT(multi->rdp);

	/* [MS-RDPBCGR] 3.2.5.17: Count tunnel data delivered directly to channels, as well as
	 * data dispatched from the queue by the main loop. */
	/* Server locks to prevent the tunnel from being destroyed during the check (see
	 * multitransport_server_disconnect). On clients, only the main loop modifies the tunnel
	 * to avoid blocking on a sending thread. */
	const BOOL server = multitransport_is_server(multi);
	UINT32 direct = 0;
	if (server)
		EnterCriticalSection(&multi->lock);
	if (multi->reliable)
		direct = rdpemt_take_direct_bytes(multi->reliable);
	if (server)
		LeaveCriticalSection(&multi->lock);
	rdpAutoDetect* autodetect = multi->rdp->autodetect;
	if (autodetect && autodetect->bandwidthMeasureStarted)
		autodetect->bandwidthMeasureByteCount += direct;

	if (InterlockedCompareExchange(&multi->serverSynPending, 0, 1) != 0)
		multitransport_server_notify_link_state(multi, FREERDP_UDP_LINK_SYN_RECEIVED);

	/* Tear down the tunnel if the client fails to send the Initiate Multitransport
	 * Response within the timeout to avoid pinning a flow, thread, and TLS session. A late
	 * response will find no pending request. */
	if (multitransport_is_server(multi) && multi->serverResponsePending &&
	    (GetTickCount64() - multi->serverOfferTime > RDPEMT_SERVER_RESPONSE_TIMEOUT_MS))
	{
		multi->serverResponsePending = FALSE;
		EnterCriticalSection(&multi->lock);
		rdpEmt* emt = multi->reliable;
		multi->reliable = nullptr;
		multi->reliableState = FREERDP_MULTITRANSPORT_TUNNEL_NONE;
		LeaveCriticalSection(&multi->lock);
		if (emt)
		{
			WLog_INFO(TAG, "multi-transport response timed out; closing the UDP tunnel");
			multitransport_server_notify_link_state(multi, FREERDP_UDP_LINK_NONE);
			multi->negotiation.state = "timeout";
			rdpemt_free(emt);
			multitransport_server_drop_pending_events(multi);
		}
	}
	if ((InterlockedCompareExchange(&multi->serverWritablePending, 0, 1) != 0) &&
	    multi->udpCallbacks.WriteUnblocked)
		multi->udpCallbacks.WriteUnblocked(multi->udpCustom);
}

void multitransport_server_disconnect(rdpContext* context)
{
	if (!context || !context->rdp)
		return;
	rdpMultitransport* multi = context->rdp->multitransport;
	if (!multi || !multitransport_is_server(multi))
		return;

	EnterCriticalSection(&multi->lock);
	const BOOL tunnel = (multi->reliable != nullptr);
	LeaveCriticalSection(&multi->lock);
	if (!tunnel)
		return;

	/* Application must stop using the flow before it is freed */
	multitransport_server_notify_link_state(multi, FREERDP_UDP_LINK_NONE);
	multitransport_reset(multi);
}

BOOL multitransport_queue_dvc(rdpMultitransport* multi, const BYTE* data, size_t length)
{
	if (!multi)
		return FALSE;

	BOOL rc = FALSE;
	EnterCriticalSection(&multi->lock);
	if (multi->reliable && (multi->reliableState == FREERDP_MULTITRANSPORT_TUNNEL_READY))
		rc = rdpemt_send_data(multi->reliable, data, length);
	LeaveCriticalSection(&multi->lock);
	return rc;
}

BOOL multitransport_flush_dvc(rdpMultitransport* multi)
{
	if (!multi)
		return FALSE;

	BOOL rc = FALSE;
	EnterCriticalSection(&multi->lock);
	if (multi->reliable && (multi->reliableState == FREERDP_MULTITRANSPORT_TUNNEL_READY))
		rc = rdpemt_flush(multi->reliable);
	LeaveCriticalSection(&multi->lock);
	return rc;
}

BOOL multitransport_server_send_autodetect(rdpMultitransport* multi, RDP_TRANSPORT_TYPE transport,
                                           UINT16 sequenceNumber, UINT16 requestType, BOOL* rc)
{
	WINPR_ASSERT(multi);
	WINPR_ASSERT(rc);

	if (transport != RDP_TRANSPORT_UDP_R)
		return FALSE;
	/* Tunnel measurements are not sent over TCP to avoid reporting TCP results or
	 * obtaining mixed measurements if the tunnel activates between Start and Stop.
	 * The request fails if the tunnel is not ready. */
	EnterCriticalSection(&multi->lock);
	const BOOL ready =
	    multi->reliable && (multi->reliableState == FREERDP_MULTITRANSPORT_TUNNEL_READY);
	LeaveCriticalSection(&multi->lock);
	if (!ready)
	{
		WLog_DBG(TAG, "no UDP tunnel for the auto-detect request %" PRIu16, sequenceNumber);
		*rc = FALSE;
		return TRUE;
	}

	/* [MS-RDPBCGR] 2.2.14.1: Same PDU as on the main connection, wrapped in a subheader */
	BYTE request[6] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, request, sizeof(request));
	Stream_Write_UINT8(s, 6);                          /* Header length */
	Stream_Write_UINT8(s, TYPE_ID_AUTODETECT_REQUEST); /* Header type identifier */
	Stream_Write_UINT16(s, sequenceNumber);            /* The sequence number */
	Stream_Write_UINT16(s, requestType);               /* The request type */
	*rc = multitransport_send_autodetect_response(multi, request, sizeof(request));
	return TRUE;
}

DWORD multitransport_server_add_event(rdpMultitransport* multi, HANDLE* events, DWORD used,
                                      DWORD count)
{
	WINPR_ASSERT(multi);
	WINPR_ASSERT(events);

	if (used == 0)
		return used;

	/* Let freerdp_peer_check_fds handle tunnel events triggered by client datagrams */
	if (!multitransport_server_has_tunnel(multi))
		return used;
	if (used >= count)
	{
		/* as for the transport's handles: without this one, tunnel events would wait for
		 * activity on TCP */
		WLog_ERR(TAG, "no room for the UDP tunnel's event handle, %" PRIu32 " given", count);
		return 0;
	}
	events[used] = multitransport_get_event_handle(multi);
	return used + 1;
}

WINPR_ATTR_NODISCARD
static rdpMultitransport* multitransport_from_peer(const freerdp_peer* peer)
{
	if (!peer || !peer->context || !peer->context->rdp)
		return nullptr;
	return peer->context->rdp->multitransport;
}

BOOL freerdp_peer_set_udp_hooks(freerdp_peer* peer, const rdpUdpPeerHooks* hooks, void* custom)
{
	rdpMultitransport* multi = multitransport_from_peer(peer);
	if (!multi)
		return FALSE;

	if (hooks)
		multi->udpCallbacks = *hooks;
	else
		memset(&multi->udpCallbacks, 0, sizeof(multi->udpCallbacks));
	multi->udpCustom = hooks ? custom : nullptr;
	return TRUE;
}

BOOL freerdp_peer_set_udp_callbacks(freerdp_peer* peer, const FreeRDP_UdpPeerCallbacks* callbacks,
                                    void* custom)
{
	if (!callbacks)
		return freerdp_peer_set_udp_hooks(peer, nullptr, nullptr);

	/* The callback structure for version 3.34.0 ends with the WriteUnblocked field. */
	const size_t required =
	    offsetof(FreeRDP_UdpPeerCallbacks, WriteUnblocked) + sizeof(callbacks->WriteUnblocked);
	if (callbacks->size < required)
	{
		WLog_ERR(TAG,
		         "FreeRDP_UdpPeerCallbacks size %" PRIuz " is too small, expected at least %" PRIuz,
		         callbacks->size, required);
		return FALSE;
	}

	const rdpUdpPeerHooks hooks = { .LinkChanged = callbacks->LinkChanged,
		                            .WriteUnblocked = callbacks->WriteUnblocked };
	return freerdp_peer_set_udp_hooks(peer, &hooks, custom);
}

BOOL freerdp_peer_get_udp_send_state_full(freerdp_peer* peer, rdpUdpSendState* state)
{
	rdpMultitransport* multi = multitransport_from_peer(peer);
	if (!multi || !state)
		return FALSE;

	EnterCriticalSection(&multi->lock);
	const BOOL rc = multi->reliable != nullptr;
	if (rc)
		rdpemt_get_send_state(multi->reliable, state);
	LeaveCriticalSection(&multi->lock);
	return rc;
}

BOOL freerdp_peer_get_udp_send_state(freerdp_peer* peer, FreeRDP_UdpSendState* state)
{
	if (!state)
		return FALSE;
	/* The state structure version 3.34.0 ends with the rttMs field. */
	const size_t required = offsetof(FreeRDP_UdpSendState, rttMs) + sizeof(state->rttMs);
	if (state->size < required)
	{
		WLog_ERR(TAG,
		         "the size of FreeRDP_UdpSendState is %" PRIuz
		         ", but it should be at least %" PRIuz,
		         state->size, required);
		return FALSE;
	}

	rdpUdpSendState full = WINPR_C_ARRAY_INIT;
	if (!freerdp_peer_get_udp_send_state_full(peer, &full))
		return FALSE;

	FreeRDP_UdpSendState out = WINPR_C_ARRAY_INIT;
	out.writeBlocked = full.writeBlocked;
	out.rttMs = full.rttMs;
	/* Update size to inform the caller how many bytes were filled */
	const size_t size = (state->size < sizeof(out)) ? state->size : sizeof(out);
	out.size = size;
	memcpy(state, &out, size);
	return TRUE;
}

BOOL freerdp_peer_set_udp_send_limit(freerdp_peer* peer, size_t limit)
{
	rdpMultitransport* multi = multitransport_from_peer(peer);
	if (!multi)
		return FALSE;

	EnterCriticalSection(&multi->lock);
	multi->udpSendLimit = limit;
	if (multi->reliable)
		rdpemt_set_send_limit(multi->reliable, limit);
	LeaveCriticalSection(&multi->lock);
	return TRUE;
}
