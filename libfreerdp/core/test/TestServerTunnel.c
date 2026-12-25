/* Modified by the Console RDP project, 2026. */
/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Soft-Sync triggers of the server's dynamic channels over the UDP tunnel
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

#include <winpr/collections.h>
#include <winpr/crt.h>
#include <winpr/interlocked.h>
#include <winpr/synch.h>
#include <winpr/thread.h>

#include <freerdp/channels/rdpgfx.h>
#include <freerdp/channels/rdpsnd.h>
#include <freerdp/channels/audin.h>
#include <freerdp/channels/rdpecam.h>
#include <freerdp/peer.h>
#if defined(__linux__)
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#endif

/* Include the source file directly because Soft-Sync triggers are defined as static. */
// NOLINTNEXTLINE(bugprone-suspicious-include)
#include "../server_tunnel.c"

#define TEST(cond)                                                         \
	do                                                                     \
	{                                                                      \
		if (!(cond))                                                       \
		{                                                                  \
			(void)printf("%s:%d: %s failed\n", __func__, __LINE__, #cond); \
			return FALSE;                                                  \
		}                                                                  \
	} while (0)

typedef struct
{
	WTSVirtualChannelManager vcm;
	struct s_wts_tunnel tunnel;
	rdpPeerChannel drdynvc;
	rdpPeerChannel channel;
} tunnelFixture;

static BOOL fixture_read_pdu(WINPR_ATTR_UNUSED rdpPeerChannel* channel,
                             WINPR_ATTR_UNUSED wStream* s, WINPR_ATTR_UNUSED UINT8 Cmd,
                             WINPR_ATTR_UNUSED UINT8 Sp, WINPR_ATTR_UNUSED UINT8 cbChId,
                             WINPR_ATTR_UNUSED BOOL fromTunnel)
{
	return TRUE;
}

/* A channel manager with drdynvc ready and one open dynamic channel on TCP. */
static BOOL fixture_init(tunnelFixture* f)
{
	memset(f, 0, sizeof(*f));
	f->vcm.tunnel = &f->tunnel;
	f->vcm.drdynvc_channel = &f->drdynvc;
	f->vcm.drdynvc_state = DRDYNVC_STATE_READY;
	f->drdynvc.vcm = &f->vcm;
	f->tunnel.readPdu = fixture_read_pdu;
	f->tunnel.tunnelBacklog = Queue_New(FALSE, -1, -1);
	f->vcm.queue = MessageQueue_New(nullptr);
	f->vcm.dynamicVirtualChannels = HashTable_New(TRUE);
	f->channel.vcm = &f->vcm;
	f->channel.channelId = 5;
	f->channel.dvc_open_state = DVC_OPEN_STATE_SUCCEEDED;
	if (!f->tunnel.tunnelBacklog || !f->vcm.queue || !f->vcm.dynamicVirtualChannels ||
	    !InitializeCriticalSectionAndSpinCount(&f->channel.writeLock, 4000))
		return FALSE;
	return HashTable_Insert(f->vcm.dynamicVirtualChannels, &f->channel.channelId, &f->channel);
}

static void fixture_free(tunnelFixture* f)
{
	wMessage message = WINPR_C_ARRAY_INIT;
	while (f->vcm.queue && (MessageQueue_Peek(f->vcm.queue, &message, TRUE) > 0))
		free(message.wParam);
	MessageQueue_Free(f->vcm.queue);
	HashTable_Free(f->vcm.dynamicVirtualChannels);
	Queue_Free(f->tunnel.tunnelBacklog);
	DeleteCriticalSection(&f->channel.writeLock);
}

static BOOL queue_event_set(tunnelFixture* f)
{
	return WaitForSingleObject(MessageQueue_Event(f->vcm.queue), 0) == WAIT_OBJECT_0;
}

/* WTSVirtualChannelManagerCheckFileDescriptor's drain, without a client to send to. */
static BOOL drain(tunnelFixture* f)
{
	wMessage message = WINPR_C_ARRAY_INIT;
	while (MessageQueue_Peek(f->vcm.queue, &message, TRUE) > 0)
	{
		BOOL status = TRUE;
		const BOOL handled = wts_tunnel_send_message(&f->vcm, message.id, message.wParam,
		                                             (UINT32)(UINT_PTR)message.lParam, &status);
		free(message.wParam);
		if (!handled || !status)
			return FALSE;
	}
	return wts_tunnel_after_drain(&f->vcm, TRUE);
}

/* A TCP fragment queued before the route change must precede the
 * Soft-Sync Request, even when pacing would defer it indefinitely. */
static BOOL capture_soft_sync(freerdp_peer* peer, UINT16 id, const BYTE* data, size_t n)
{
	size_t* count = peer->ContextExtra;
	if (id != 1004)
		return FALSE;
	switch ((*count)++)
	{
		case 0:
			return n == 3 && data[0] == 0x30 && data[1] == 5 && data[2] == 'G';
		case 1:
			return n == 20 && data[0] == 0x80 && data[14] == 1 && data[16] == 5;
		default:
			return FALSE;
	}
}

static BOOL paced_graphics_respect_soft_sync(void)
{
	tunnelFixture f;
	TEST(fixture_init(&f));
	size_t tcpPackets = 0;
	freerdp_peer peer = WINPR_C_ARRAY_INIT;
	peer.SendChannelData = capture_soft_sync;
	peer.ContextExtra = &tcpPackets;
	f.vcm.client = &peer;
	f.drdynvc.channelId = 1004;
	f.channel.channelType = RDP_PEER_CHANNEL_TYPE_DVC;
	memcpy(f.channel.channelName, RDPGFX_DVC_CHANNEL_NAME, sizeof(RDPGFX_DVC_CHANNEL_NAME));
	f.vcm.graphicsQueue = MessageQueue_New(nullptr);
	TEST(f.vcm.graphicsQueue);
	f.vcm.graphicsDue = UINT64_MAX / 2;
	WTSVirtualChannelManagerSetGraphicsPacing(&f.vcm, 100);
	ULONG written = 0;
	TEST(FreeRDP_WTSVirtualChannelWrite(&f.channel, "G", 1, &written) && written == 1);
	TEST(WTSVirtualChannelManagerCheckFileDescriptorEx(&f.vcm, FALSE));
	TEST(!tcpPackets && WTSVirtualChannelManagerGraphicsPending(&f.vcm));

	(void)InterlockedIncrement(&f.tunnel.tunnelReady);
	TEST(wts_soft_sync(&f.vcm) && f.channel.tunnel);
	TEST(WTSVirtualChannelManagerCheckFileDescriptorEx(&f.vcm, FALSE));
	TEST(tcpPackets == 2 && !WTSVirtualChannelManagerGraphicsPending(&f.vcm));

	/* Subsequent GFX retains its tunnel route in the deferred queue.
	 * Inspect it there so this test does not require a UDP socket. */
	f.vcm.graphicsDue = UINT64_MAX / 2;
	TEST(FreeRDP_WTSVirtualChannelWrite(&f.channel, "T", 1, &written) && written == 1);
	TEST(WTSVirtualChannelManagerCheckFileDescriptorEx(&f.vcm, FALSE));
	TEST(tcpPackets == 2 && WTSVirtualChannelManagerGraphicsPending(&f.vcm));
	wMessage msg = WINPR_C_ARRAY_INIT;
	TEST(MessageQueue_Peek(f.vcm.graphicsQueue, &msg, TRUE) > 0);
	TEST(msg.id == (WTS_QUEUE_TUNNEL | (100u << 2)));
	free(msg.wParam);
	MessageQueue_Free(f.vcm.graphicsQueue);
	fixture_free(&f);
	return TRUE;
}

/* A Create Response wakes the drain, also when it arrives while the drain runs: the drain resets
 * the queue's event when it takes the wake message, so it must wake itself again. Nothing is left
 * set once Soft-Sync has run, so the server's loop does not spin. */
static BOOL a_create_response_wakes_soft_sync(void)
{
	tunnelFixture f;
	TEST(fixture_init(&f));

	TEST(!queue_event_set(&f));
	wts_tunnel_channel_opened(&f.vcm);
	TEST(queue_event_set(&f));

	/* the drain starts Soft-Sync, then a second channel answers before it drains */
	TEST(wts_tunnel_start_soft_sync_if_due(&f.vcm));
	wts_tunnel_channel_opened(&f.vcm);
	TEST(drain(&f));
	TEST(queue_event_set(&f));

	TEST(wts_tunnel_start_soft_sync_if_due(&f.vcm));
	TEST(drain(&f));
	TEST(!queue_event_set(&f));

	fixture_free(&f);
	return TRUE;
}

static DWORD WINAPI soft_sync_thread(LPVOID arg)
{
	tunnelFixture* f = arg;
	if (!wts_soft_sync(&f->vcm))
		(void)printf("wts_soft_sync failed\n");
	return 0;
}

/* The tunnel is lost while Soft-Sync waits for the table lock, which wts_tunnel_state_changed
 * takes to decide that the session stays on TCP: Soft-Sync must not move the channels. */
static BOOL soft_sync_leaves_a_lost_tunnel_alone(void)
{
	tunnelFixture f;
	TEST(fixture_init(&f));
	(void)InterlockedIncrement(&f.tunnel.tunnelReady);

	HashTable_Lock(f.vcm.dynamicVirtualChannels);
	HANDLE thread = CreateThread(nullptr, 0, soft_sync_thread, &f, 0, nullptr);
	TEST(thread);
	/* let it read tunnelReady and block on the lock */
	Sleep(200);
	(void)InterlockedDecrement(&f.tunnel.tunnelReady);
	const BOOL moved = (f.tunnel.softSyncState != SOFT_SYNC_STATE_NONE);
	HashTable_Unlock(f.vcm.dynamicVirtualChannels);
	(void)WaitForSingleObject(thread, INFINITE);
	(void)CloseHandle(thread);

	TEST(!moved);
	TEST(f.tunnel.softSyncState == SOFT_SYNC_STATE_NONE);
	TEST(!f.channel.tunnel);
	TEST(MessageQueue_Size(f.vcm.queue) == 0);

	fixture_free(&f);
	return TRUE;
}

/* Without a request outstanding a Soft-Sync Response is logged and ignored whatever it holds,
 * as a server without Soft-Sync does. One that answers a request has to be well-formed. */
static BOOL a_soft_sync_response_nobody_asked_for_is_ignored(void)
{
	tunnelFixture f;
	TEST(fixture_init(&f));

	const BYTE truncated[2] = { 0, 1 };
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticConstInit(&sbuffer, truncated, sizeof(truncated));
	TEST(s);
	TEST(wts_tunnel_read_soft_sync_response(&f.vcm, s));
	TEST(f.tunnel.softSyncState == SOFT_SYNC_STATE_NONE);

	f.tunnel.softSyncState = SOFT_SYNC_STATE_SENT;
	s = Stream_StaticConstInit(&sbuffer, truncated, sizeof(truncated));
	TEST(s);
	TEST(!wts_tunnel_read_soft_sync_response(&f.vcm, s));

	fixture_free(&f);
	return TRUE;
}

/* The migration response is part of the tunnel handshake. Before its timeout the channel drain
 * continues; once it expires the drain fails, which ends the connection and releases the backlog
 * with the channel manager. */
static BOOL a_soft_sync_response_timeout_ends_the_connection(void)
{
	tunnelFixture f;
	TEST(fixture_init(&f));
	(void)InterlockedIncrement(&f.tunnel.tunnelReady);

	TEST(wts_soft_sync(&f.vcm));
	TEST(f.tunnel.softSyncState == SOFT_SYNC_STATE_SENT);
	TEST(f.tunnel.softSyncRequestStart != 0);
	TEST(wts_tunnel_start_soft_sync_if_due(&f.vcm));

	f.tunnel.softSyncRequestStart -= SOFT_SYNC_RESPONSE_TIMEOUT_MS + 1;
	TEST(!wts_tunnel_start_soft_sync_if_due(&f.vcm));

	fixture_free(&f);
	return TRUE;
}

/* A client may write on the tunnel as soon as it has sent its Soft-Sync Response on TCP, and
 * the tunnel can be the faster of the two. What arrives before the Response waits; past
 * SOFT_SYNC_HOLD_BACKLOG the tunnel is asked to take no more, and what was already on its way
 * is still kept rather than ending the connection. */
static BOOL tunnel_data_ahead_of_the_response_waits(void)
{
	tunnelFixture f;
	TEST(fixture_init(&f));
	f.tunnel.softSyncState = SOFT_SYNC_STATE_SENT;

	const size_t count = SOFT_SYNC_HOLD_BACKLOG + 100;
	for (size_t x = 0; x < count; x++)
	{
		wStream* s = Stream_New(nullptr, 16);
		TEST(s);
		Stream_Zero(s, 16);
		Stream_SealLength(s);
		Stream_ResetPosition(s);
		TEST(wts_tunnel_data_received(&f.vcm, TUNNELTYPE_UDPFECR, s));
	}
	TEST((size_t)Queue_Count(f.tunnel.tunnelBacklog) == count);
	TEST(f.tunnel.backlogBytes == 16 * count);

	wStream* held = nullptr;
	while ((held = Queue_Dequeue(f.tunnel.tunnelBacklog)))
		Stream_Release(held);
	fixture_free(&f);
	return TRUE;
}

#if defined(__linux__)
/* Use a real TCP peer so address checks and the retry table see independent client ports. */
static BOOL console_routes_and_retries(void)
{
	const int listener = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in addr = { 0 };
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t len = sizeof(addr);
	TEST(listener >= 0);
	TEST(setsockopt(listener, SOL_SOCKET, SO_BINDTODEVICE, "lo", 3) == 0);
	TEST(bind(listener, (const struct sockaddr*)&addr, len) == 0);
	TEST(getsockname(listener, (struct sockaddr*)&addr, &len) == 0);
	TEST(listen(listener, 1) == 0);
	for (int attempt = 0; attempt < 2; attempt++)
	{
		const int fd = socket(AF_INET, SOCK_STREAM, 0);
		TEST(fd >= 0);
		TEST(connect(fd, (const struct sockaddr*)&addr, len) == 0);
		const int accepted = accept(listener, nullptr, nullptr);
		TEST(accepted >= 0);
		freerdp_peer* peer = freerdp_peer_new(accepted);
		TEST(peer && freerdp_peer_context_new(peer));
		rdpContext* ctx = peer->context;
		TEST(!freerdp_multitransport_server_enable(ctx, "0.0.0.0", "lo", TRUE));
		TEST(!freerdp_multitransport_server_enable(ctx, "127.0.0.2", "lo", TRUE));
		TEST(!freerdp_multitransport_server_enable(ctx, "127.0.0.1", nullptr, TRUE));
		if (attempt == 0)
		{
			TEST(freerdp_multitransport_server_enable(ctx, "127.0.0.1", "lo", TRUE));
			rdpMultitransport* multi = ctx->rdp->multitransport;
			TEST(multitransport_server_channel(multi, "RDCamera_Device_123"));
			TEST(multitransport_server_channel(multi, AUDIN_DVC_CHANNEL_NAME));
			TEST(!multitransport_server_channel(multi, RDPECAM_CONTROL_DVC_CHANNEL_NAME));
			TEST(!multitransport_server_channel(multi, "rdpsnd"));

			tunnelFixture f;
			TEST(fixture_init(&f));
			f.vcm.client = peer;
			(void)InterlockedIncrement(&f.tunnel.tunnelReady);
			memcpy(f.channel.channelName, "unknown", sizeof("unknown"));
			TEST(wts_soft_sync(&f.vcm));
			TEST(!f.channel.tunnel && f.tunnel.softSyncState == SOFT_SYNC_STATE_NONE);
			memcpy(f.channel.channelName, RDPGFX_DVC_CHANNEL_NAME, sizeof(RDPGFX_DVC_CHANNEL_NAME));
			TEST(wts_soft_sync(&f.vcm));
			TEST(f.channel.tunnel && f.tunnel.softSyncState == SOFT_SYNC_STATE_SENT);
			BYTE* bytes = calloc(1, 12);
			BOOL status = FALSE;
			TEST(bytes && wts_tunnel_queue_send_item(&f.channel, bytes, 12, &status) && status);
			FreeRDP_MultitransportStats stats = WINPR_C_ARRAY_INIT;
			TEST(freerdp_multitransport_server_get_stats(ctx, &stats));
			TEST(stats.gfx && stats.gfxBytes == 12 && !stats.media);

			/* The same allowlist applies to channels opened after Soft-Sync. */
			rdpPeerChannel late = WINPR_C_ARRAY_INIT;
			BOOL onTunnel = FALSE;
			wStream* s = Stream_New(nullptr, 8);
			TEST(s);
			Stream_Write_UINT8(s, 0);
			memcpy(late.channelName, "input", sizeof("input"));
			TEST(wts_tunnel_open_channel(&f.vcm, &late, s, &onTunnel) && !onTunnel);
			memcpy(late.channelName, RDPSND_DVC_CHANNEL_NAME, sizeof(RDPSND_DVC_CHANNEL_NAME));
			TEST(wts_tunnel_open_channel(&f.vcm, &late, s, &onTunnel) && onTunnel);
			Stream_Free(s, TRUE);
			TEST(!wts_tunnel_state_changed(&f.vcm, TUNNELTYPE_UDPFECR,
			                               FREERDP_MULTITRANSPORT_TUNNEL_NONE));
			fixture_free(&f);
		}
		else
		{
			TEST(!freerdp_multitransport_server_enable(ctx, "127.0.0.1", "lo", TRUE));
			TEST(!freerdp_settings_get_bool(ctx->settings, FreeRDP_SupportMultitransport));
		}
		freerdp_peer_context_free(peer);
		freerdp_peer_free(peer);
		close(fd);
	}
	close(listener);
	return TRUE;
}
#endif

int TestServerTunnel(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

#if defined(__linux__)
	if (!console_routes_and_retries())
		return -1;
#endif
	if (!paced_graphics_respect_soft_sync())
		return -1;
	if (!a_create_response_wakes_soft_sync())
		return -1;
	if (!soft_sync_leaves_a_lost_tunnel_alone())
		return -1;
	if (!a_soft_sync_response_nobody_asked_for_is_ignored())
		return -1;
	if (!a_soft_sync_response_timeout_ends_the_connection())
		return -1;
	if (!tunnel_data_ahead_of_the_response_waits())
		return -1;
	return 0;
}
