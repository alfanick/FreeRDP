/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * RDP-UDP server tunnel loopback tests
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

#include <stdio.h>
#include <string.h>
#include <winpr/interlocked.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>
#include <winpr/winsock.h>

#if !defined(_WIN32)
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#endif

#include "../rdpemt.h"
#include "../rdpudp.h"
#include "../rdp.h"
#include <freerdp/peer.h>
#include <freerdp/channels/rdpgfx.h>
#include <freerdp/channels/rdpsnd.h>
#include <freerdp/channels/channels.h>
#include <freerdp/channels/wtsvc.h>
#include <freerdp/constants.h>
#include "../server.h"

#define CHECK(cond)                                                          \
	do                                                                       \
	{                                                                        \
		if (!(cond))                                                         \
		{                                                                    \
			fprintf(stderr, "failed %s:%d %s\n", __FILE__, __LINE__, #cond); \
			goto fail;                                                       \
		}                                                                    \
	} while (0)
#define TAG "com.freerdp.test.emt"

typedef struct
{
	LONG count;
	LONG ready;
	LONG failed;
} end_state;

static void event(void* custom, rdpEmt* emt, RDPEMT_EVENT type, const BYTE* data, size_t length)
{
	WINPR_UNUSED(emt);
	end_state* state = custom;
	if (type == RDPEMT_EVENT_READY)
		InterlockedIncrement(&state->ready);
	else if (type == RDPEMT_EVENT_DATA)
	{
		const LONG index = InterlockedCompareExchange(&state->count, 0, 0);
		if (length != 1600 || data[0] != (BYTE)index || data[1599] != (BYTE)(index >> 8))
			InterlockedIncrement(&state->failed);
		InterlockedIncrement(&state->count);
	}
	else
		InterlockedIncrement(&state->failed);
}

static BOOL wait_for(LONG* value, LONG n)
{
	const UINT64 start = GetTickCount64();
	while (InterlockedCompareExchange(value, 0, 0) != n)
	{
		if (GetTickCount64() - start > 6000)
			return FALSE;
		Sleep(1);
	}
	return TRUE;
}

typedef enum
{
	VALID,
	BAD_PUBLIC_KEY,
	BAD_COOKIE,
	BAD_REQUEST_ID
} scenario;

static BOOL run_tunnel(SSL* mainTls, scenario test)
{
	BOOL rc = FALSE;
	end_state server = WINPR_C_ARRAY_INIT;
	end_state client = WINPR_C_ARRAY_INIT;
	rdpEmt* sender = nullptr;
	rdpEmt* receiver = nullptr;
	BYTE cookie[16] = { 4, 2, 1 };
	SOCKET sock = INVALID_SOCKET;
	BYTE* publicKey = nullptr;
	const int keyLength = i2d_PublicKey(SSL_get_privatekey(mainTls), &publicKey);
	CHECK(keyLength > 0);
	struct sockaddr_in addr = WINPR_C_ARRAY_INIT;
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sock = _socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	CHECK(sock != INVALID_SOCKET);
	CHECK(_bind(sock, (const struct sockaddr*)&addr, sizeof(addr)) == 0);
	int n = sizeof(addr);
	CHECK(_getsockname(sock, (struct sockaddr*)&addr, &n) == 0);

	struct sockaddr_storage peer = WINPR_C_ARRAY_INIT;
	memcpy(&peer, &addr, sizeof(addr));
	sender = rdpemt_accept(WLog_Get(TAG), 42, cookie, sock, &peer, mainTls, event, &server);
	sock = INVALID_SOCKET;
	CHECK(sender);
	if (test == BAD_PUBLIC_KEY)
		publicKey[0] ^= 1;
	if (test == BAD_COOKIE)
		cookie[15] ^= 1;
	receiver = rdpemt_new(WLog_Get(TAG), (test == BAD_REQUEST_ID) ? 43 : 42, cookie, "localhost",
	                      publicKey, (size_t)keyLength, event, &client);
	CHECK(receiver);
	CHECK(rdpemt_start(receiver, (const struct sockaddr*)&addr, sizeof(addr)));
	if (test != VALID)
	{
		CHECK(wait_for((test == BAD_PUBLIC_KEY) ? &client.failed : &server.failed, 1));
		CHECK(!InterlockedCompareExchange(&client.ready, 0, 0));
		CHECK(!InterlockedCompareExchange(&server.ready, 0, 0));
		rc = TRUE;
		goto fail;
	}

	CHECK(wait_for(&client.ready, 1));
	CHECK(wait_for(&server.ready, 1));
	for (UINT32 i = 0; i < 2048; i++)
	{
		BYTE data[1600] = WINPR_C_ARRAY_INIT;
		data[0] = (BYTE)i;
		data[1599] = (BYTE)(i >> 8);
		CHECK(rdpemt_send_data(sender, data, sizeof(data)));
		if (i < 128)
			CHECK(rdpemt_send_data(receiver, data, sizeof(data)));
	}
	CHECK(wait_for(&client.count, 2048));
	CHECK(wait_for(&server.count, 128));
	CHECK(!InterlockedCompareExchange(&client.failed, 0, 0));
	CHECK(!InterlockedCompareExchange(&server.failed, 0, 0));
	FreeRDP_MultitransportStats stats = WINPR_C_ARRAY_INIT;
	rdpemt_get_stats(sender, &stats);
	CHECK(stats.version == RDPUDP_PROTOCOL_VERSION_3);
	CHECK(stats.sentBytes >= 2048u * 1600u);
	CHECK(stats.receivedBytes >= 128u * 1600u);
	CHECK(stats.queuedBytes == 0);
	CHECK(stats.cwnd >= 8 && stats.cwnd <= 512);
	rc = TRUE;
fail:
	rdpemt_free(receiver);
	rdpemt_free(sender);
	if (sock != INVALID_SOCKET)
		closesocket(sock);
	OPENSSL_free(publicKey);
	return rc;
}

static BYTE request[24];
static BOOL syncSent;

/* Intercept the main TLS transport's plaintext send callback, never sending
 * the test cookie to a network peer. The UDP tunnel uses real TLS and sockets. */
static int main_write(rdpTransport* transport, wStream* s)
{
	WINPR_UNUSED(transport);
	const size_t size = Stream_Length(s);
	if (size < sizeof(request))
		return -1;
	memcpy(request, Stream_Buffer(s) + size - sizeof(request), sizeof(request));
	return (int)size;
}

static BOOL static_send(freerdp_peer* peer, UINT16 id, const BYTE* data, size_t size)
{
	WINPR_UNUSED(peer);
	if (id != 1004 || !size)
		return FALSE;
	if (data[0] == 0x80)
	{
		if (size != 24 || data[14] != 2 || data[16] + data[20] != 3)
			return FALSE;
		syncSent = TRUE;
	}
	return (data[0] >> 4) != DATA_PDU && (data[0] >> 4) != DATA_FIRST_PDU;
}

static void channel_event(void* custom, rdpEmt* emt, RDPEMT_EVENT type, const BYTE* data,
                          size_t length)
{
	end_state* state = custom;
	if (type != RDPEMT_EVENT_DATA)
	{
		event(custom, emt, type, data, length);
		return;
	}
	if (length < 3 || length > 1140 || data[1] < 1 || data[1] > 2)
		InterlockedIncrement(&state->failed);
	InterlockedIncrement(&state->count);
}

static BOOL handshake(SSL* server)
{
	BOOL rc = FALSE;
	SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
	SSL* client = ctx ? SSL_new(ctx) : nullptr;
	BIO* a = nullptr;
	BIO* b = nullptr;
	CHECK(client && BIO_new_bio_pair(&a, 0, &b, 0) == 1);
	SSL_set_bio(server, a, a);
	SSL_set_bio(client, b, b);
	SSL_set_accept_state(server);
	SSL_set_connect_state(client);
	for (size_t i = 0; i < 16 && !(SSL_is_init_finished(client) && SSL_is_init_finished(server));
	     i++)
	{
		(void)SSL_do_handshake(client);
		(void)SSL_do_handshake(server);
	}
	rc = SSL_is_init_finished(server) && SSL_is_init_finished(client);
fail:
	SSL_free(client);
	SSL_CTX_free(ctx);
	return rc;
}

static BOOL channel_pair(freerdp_peer* peer, SSL* mainTls, const struct sockaddr_in* addr)
{
	BOOL rc = FALSE;
	rdpContext* context = peer->context;
	rdpRdp* rdp = context->rdp;
	rdpMultitransport* multi = rdp->multitransport;
	WTSVirtualChannelManager* vcm = nullptr;
	rdpEmt* receiver = nullptr;
	end_state state = WINPR_C_ARRAY_INIT;
	BYTE* pub = nullptr;
	const int size = i2d_PublicKey(SSL_get_privatekey(mainTls), &pub);
	CHECK(size > 0 && handshake(mainTls));
	rdpTls* tls = freerdp_tls_new(context);
	CHECK(tls && transport_set_tls(rdp->transport, tls));
	tls->ssl = mainTls;
	rdpTransportIo io = *transport_get_io_callbacks(rdp->transport);
	io.WritePdu = main_write;
	CHECK(transport_set_io_callbacks(rdp->transport, &io));
	rdp->mcs->userId = 1001;
	rdp->mcs->messageChannelId = 1005;
	rdp->mcs->channelCount = 1;
	strcpy(rdp->mcs->channels[0].Name, DRDYNVC_SVC_CHANNEL_NAME);
	rdp->mcs->channels[0].ChannelId = 1004;
	rdp->mcs->channels[0].joined = TRUE;
	peer->SendChannelData = static_send;
	CHECK(WTSRegisterWtsApiFunctionTable(FreeRDP_InitWtsApi()));
	vcm = WTSOpenServerA((LPSTR)context);
	CHECK(vcm && vcm != INVALID_HANDLE_VALUE);
	CHECK(WTSVirtualChannelManagerOpen(vcm));
	const UINT32 full = CHANNEL_FLAG_FIRST | CHANNEL_FLAG_LAST;
	const BYTE caps[] = { 0x50, 0, 1, 0 };
	CHECK(peer->ReceiveChannelData(peer, 1004, caps, sizeof(caps), full, sizeof(caps)));
	HANDLE gfx = WTSVirtualChannelOpenEx(vcm->SessionId, RDPGFX_DVC_CHANNEL_NAME,
	                                     WTS_CHANNEL_OPTION_DYNAMIC);
	HANDLE snd = WTSVirtualChannelOpenEx(vcm->SessionId, RDPSND_DVC_CHANNEL_NAME,
	                                     WTS_CHANNEL_OPTION_DYNAMIC);
	CHECK(gfx && snd);
	for (BYTE id = 1; id <= 2; id++)
	{
		const BYTE open[] = { 0x10, id, 0, 0, 0, 0 };
		CHECK(peer->ReceiveChannelData(peer, 1004, open, sizeof(open), full, sizeof(open)));
	}
	CHECK(multitransport_server_request(multi, INITIATE_REQUEST_PROTOCOL_UDPFECR) ==
	      STATE_RUN_CONTINUE);
	CHECK(request[4] == 1);
	wStream tmp = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticConstInit(&tmp, request, sizeof(request));
	const UINT32 id = Stream_Get_UINT32(s);
	receiver = rdpemt_new(WLog_Get(TAG), id, &request[8], "localhost", pub, (size_t)size,
	                      channel_event, &state);
	CHECK(receiver && rdpemt_start(receiver, (const struct sockaddr*)addr, sizeof(*addr)));
	CHECK(wait_for(&state.ready, 1));
	CHECK(multitransport_check(multi));
	CHECK(!vcm->tunnelReady);
	BYTE response[8] = WINPR_C_ARRAY_INIT;
	memcpy(response, request, 4);
	response[0] ^= 1;
	CHECK(multitransport_recv_response(multi,
	                                   Stream_StaticConstInit(&tmp, response, sizeof(response))) ==
	      STATE_RUN_SUCCESS);
	CHECK(!vcm->tunnelReady);
	response[0] ^= 1;
	CHECK(multitransport_recv_response(multi,
	                                   Stream_StaticConstInit(&tmp, response, sizeof(response))) ==
	      STATE_RUN_SUCCESS);
	CHECK(vcm->tunnelReady);
	CHECK(WTSVirtualChannelManagerCheckFileDescriptor(vcm));
	CHECK(WTSVirtualChannelManagerCheckFileDescriptor(vcm) && syncSent);
	char frame[2200] = WINPR_C_ARRAY_INIT;
	ULONG written = 0;
	CHECK(WTSVirtualChannelWrite(gfx, frame, sizeof(frame), &written));
	CHECK(WTSVirtualChannelWrite(snd, frame, 10, &written));
	CHECK(WTSVirtualChannelManagerCheckFileDescriptor(vcm));
	const BYTE early[] = { 0x30, 2, 1, 2, 3 };
	CHECK(rdpemt_send_data(receiver, early, sizeof(early)));
	CHECK(WaitForSingleObject(multitransport_get_event_handle(multi), 2000) == WAIT_OBJECT_0);
	CHECK(multitransport_check(multi));
	CHECK(Queue_Count(vcm->syncBacklog) == 4);
	const BYTE sync[] = { 0x90, 0, 1, 0, 0, 0, 1, 0, 0, 0 };
	CHECK(peer->ReceiveChannelData(peer, 1004, sync, sizeof(sync), full, sizeof(sync)));
	CHECK(wait_for(&state.count, 3));
	CHECK(!InterlockedCompareExchange(&state.failed, 0, 0));
	CHECK(WTSVirtualChannelRead(snd, 0, frame, sizeof(frame), &written));
	CHECK(written == 3 && frame[2] == 3);
	FreeRDP_MultitransportStats stats = WINPR_C_ARRAY_INIT;
	CHECK(freerdp_multitransport_server_get_stats(context, &stats));
	CHECK(stats.ready && stats.media && stats.gfx && stats.gfxBytes > 2200 &&
	      stats.audioBytes >= 13);
	CHECK(Queue_Count(vcm->syncBacklog) == 0);
	rc = TRUE;
fail:
	if (vcm && vcm != INVALID_HANDLE_VALUE)
		WTSCloseServer(vcm);
	rdpemt_free(receiver);
	/* The in-memory test TLS session does not own the peer's TCP BIO. */
	if (!transport_set_tls(rdp->transport, nullptr))
		rc = FALSE;
	OPENSSL_free(pub);
	return rc;
}

static BOOL test_binding(SSL* mainTls)
{
	BOOL rc = FALSE;
	struct sockaddr_in addr = WINPR_C_ARRAY_INIT;
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	SOCKET server = INVALID_SOCKET;
	SOCKET client = INVALID_SOCKET;
	SOCKET other = INVALID_SOCKET;
	freerdp_peer* peer = nullptr;
	server = _socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	client = _socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	other = _socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	CHECK(server != INVALID_SOCKET && client != INVALID_SOCKET && other != INVALID_SOCKET);
	CHECK(_bind(server, (const struct sockaddr*)&addr, sizeof(addr)) == 0);
	int n = sizeof(addr);
	CHECK(_getsockname(server, (struct sockaddr*)&addr, &n) == 0);
	CHECK(_listen(server, 1) == 0);
	CHECK(_connect(client, (const struct sockaddr*)&addr, sizeof(addr)) == 0);
	struct sockaddr_in remote = WINPR_C_ARRAY_INIT;
	SOCKET accepted = _accept(server, (struct sockaddr*)&remote, &n);
	CHECK(accepted != INVALID_SOCKET);
	peer = freerdp_peer_new((int)accepted);
	CHECK(peer && freerdp_peer_context_new(peer));
	rdpContext* context = peer->context;
	CHECK(!freerdp_multitransport_server_enable(context, "0.0.0.0", nullptr, FALSE));
	CHECK(!freerdp_multitransport_server_enable(context, "127.0.0.2", nullptr, FALSE));
	CHECK(!freerdp_multitransport_server_enable(context, "127.0.0.1", "", FALSE));
	CHECK(!freerdp_settings_get_bool(context->settings, FreeRDP_SupportMultitransport));
	CHECK(freerdp_multitransport_server_enable(context, "127.0.0.1", nullptr, FALSE));
	CHECK(_bind(other, (const struct sockaddr*)&addr, sizeof(addr)) != 0);
	CHECK(freerdp_settings_get_bool(context->settings, FreeRDP_SupportMultitransport));
	CHECK(freerdp_settings_get_uint32(context->settings, FreeRDP_MultitransportFlags) ==
	      (TRANSPORT_TYPE_UDP_FECR | SOFTSYNC_TCP_TO_UDP));
	/* No TLS or message channel has been negotiated, so no cookie is sent. */
	CHECK(multitransport_server_request(context->rdp->multitransport,
	                                    INITIATE_REQUEST_PROTOCOL_UDPFECR) == STATE_RUN_CONTINUE);
	CHECK(_bind(other, (const struct sockaddr*)&addr, sizeof(addr)) == 0);
	CHECK(!freerdp_multitransport_server_enable(context, "127.0.0.1", nullptr, FALSE));
	closesocket(other);
	other = INVALID_SOCKET;
#if defined(__linux__) && defined(SO_BINDTODEVICE)
	CHECK(freerdp_multitransport_server_enable(context, "127.0.0.1", "lo", TRUE));
#else
	CHECK(freerdp_multitransport_server_enable(context, "127.0.0.1", nullptr, TRUE));
#endif
	/* A post-cutover failure suppresses immediate UDP renegotiation, even
	 * when the port is free. The earlier TCP-only fallback did not. */
	CHECK(channel_pair(peer, mainTls, &addr));
	multitransport_server_failed(context->rdp->multitransport);
	multitransport_reset(context->rdp->multitransport);
	CHECK(!freerdp_multitransport_server_enable(context, "127.0.0.1", nullptr, TRUE));
	CHECK(!freerdp_settings_get_bool(context->settings, FreeRDP_SupportMultitransport));
	rc = TRUE;
fail:
	if (peer)
	{
		freerdp_peer_context_free(peer);
		freerdp_peer_free(peer);
	}
	if (client != INVALID_SOCKET)
		closesocket(client);
	if (server != INVALID_SOCKET)
		closesocket(server);
	if (other != INVALID_SOCKET)
		closesocket(other);
	return rc;
}

int TestRdpEmt(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);
	WSADATA data = WINPR_C_ARRAY_INIT;
	if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
		return -1;

	int rc = -1;
	SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
	SSL* ssl = nullptr;
	EVP_PKEY_CTX* kctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
	EVP_PKEY* key = nullptr;
	X509* cert = X509_new();
	CHECK(ctx && kctx && cert);

	CHECK(EVP_PKEY_keygen_init(kctx) == 1);
	CHECK(EVP_PKEY_CTX_set_rsa_keygen_bits(kctx, 2048) == 1);
	CHECK(EVP_PKEY_keygen(kctx, &key) == 1);
	CHECK(X509_set_version(cert, 2));
	CHECK(ASN1_INTEGER_set(X509_get_serialNumber(cert), 1));
	CHECK(X509_gmtime_adj(X509_getm_notBefore(cert), 0));
	CHECK(X509_gmtime_adj(X509_getm_notAfter(cert), 3600));
	CHECK(X509_set_pubkey(cert, key));
	CHECK(X509_NAME_add_entry_by_txt(X509_get_subject_name(cert), "CN", MBSTRING_ASC,
	                                 (const unsigned char*)"localhost", -1, -1, 0));
	CHECK(X509_set_issuer_name(cert, X509_get_subject_name(cert)));
	CHECK(X509_sign(cert, key, EVP_sha256()) > 0);
	ssl = SSL_new(ctx);
	CHECK(ssl && SSL_use_certificate(ssl, cert) && SSL_use_PrivateKey(ssl, key));
	CHECK(run_tunnel(ssl, VALID));
	CHECK(run_tunnel(ssl, BAD_PUBLIC_KEY));
	CHECK(run_tunnel(ssl, BAD_REQUEST_ID));
	CHECK(run_tunnel(ssl, BAD_COOKIE));
	CHECK(test_binding(ssl));
	rc = 0;
fail:
	EVP_PKEY_CTX_free(kctx);
	EVP_PKEY_free(key);
	X509_free(cert);
	SSL_free(ssl);
	SSL_CTX_free(ctx);
	WSACleanup();
	return rc;
}
