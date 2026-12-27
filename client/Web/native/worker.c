// SPDX-License-Identifier: Apache-2.0
// One process, one pinned loopback RDP connection. No command line or
// environment variable carries a password, and no network listener is opened.
#include "worker.h"

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <winpr/handle.h>
#include <winpr/synch.h>
#include <freerdp/addin.h>
#include <freerdp/client.h>
#include <freerdp/channels/channels.h>
#include "../devices.h"
#include <freerdp/client/cmdline.h>
#include <freerdp/client/channels.h>
#include <freerdp/client/disp.h>
#include <freerdp/codec/color.h>
#include <freerdp/graphics.h>
#include <freerdp/input.h>

#define RELAY_FD 3

typedef struct
{
	UINT16 width, height, port;
	BYTE flags;
	char user[128], password[256], fingerprint[72];
} Config;

static struct
{
	BYTE flags;
	atomic_bool failed;
	BOOL stop;
	BYTE packet[12];
	size_t received;
	DispClientContext* display;
	BOOL canResize;
	UINT16 width, height;
	UINT64 keyPresses;
	BOOL keys[2][256];
	BYTE unicode[UINT16_MAX + 1];
	UINT16 buttons, x, y;
} web;

static pthread_mutex_t outputLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t displayLock = PTHREAD_MUTEX_INITIALIZER;

static UINT16 get16(const BYTE* p)
{
	return p[0] | ((UINT16)p[1] << 8);
}

static UINT32 get32(const BYTE* p)
{
	return get16(p) | ((UINT32)get16(p + 2) << 16);
}

static BOOL read_initial(BYTE* buf, size_t len)
{
	while (len)
	{
		const ssize_t n = recv(RELAY_FD, buf, len, 0);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return FALSE;
		buf += n;
		len -= n;
	}
	return TRUE;
}

static BOOL handshake(Config* c)
{
	/* Init opcode 0 selects protocol v1. Future versions can reserve another
	 * initial opcode. Only the local relay can send this variable-length packet. */
	BYTE buf[1024] = { 0 };
	BOOL ok = FALSE;
	if (!read_initial(buf, 4))
		return FALSE;
	const UINT32 length = get32(buf);
	if (length < 12 || length > sizeof(buf) || !read_initial(buf, length))
		goto out;
	c->flags = buf[1];
	c->width = get16(buf + 2);
	c->height = get16(buf + 4);
	c->port = get16(buf + 6);
	if (buf[0] || (c->flags & ~31u) || !valid_size(c->width, c->height) || (c->width & 1) ||
	    !c->port)
		goto out;
	const char* fields[4];
	size_t offset = 8;
	for (size_t i = 0; i < ARRAYSIZE(fields); i++)
	{
		const BYTE* end = memchr(buf + offset, 0, length - offset);
		if (!end || end == buf + offset)
			goto out;
		fields[i] = (char*)buf + offset;
		offset = (size_t)(end - buf) + 1;
	}
	if (offset != length || strcmp(fields[0], "127.0.0.1") ||
	    strlen(fields[1]) >= sizeof(c->user) || strlen(fields[2]) >= sizeof(c->password) ||
	    strlen(fields[3]) != 64 || strspn(fields[3], "0123456789abcdefABCDEF") != 64)
		goto out;
	memcpy(c->user, fields[1], strlen(fields[1]) + 1);
	memcpy(c->password, fields[2], strlen(fields[2]) + 1);
	snprintf(c->fingerprint, sizeof(c->fingerprint), "sha256:%s", fields[3]);
	ok = TRUE;
out:
	SecureZeroMemory(buf, sizeof(buf));
	return ok;
}

BOOL emit(const BYTE* header, size_t headerLen, const void* data, size_t size)
{
	if (!header || !headerLen || headerLen > WEB_MAX_PACKET || size > WEB_MAX_PACKET - headerLen ||
	    (size && !data))
		return FALSE;
	BYTE prefix[4];
	put32(prefix, headerLen + size);
	struct iovec parts[] = { { prefix, sizeof(prefix) },
		                     { (void*)header, headerLen },
		                     { (void*)data, size } };
	struct msghdr msg = { .msg_iov = parts, .msg_iovlen = size ? 3 : 2 };
	pthread_mutex_lock(&outputLock);
	while (msg.msg_iovlen && !web.failed)
	{
		ssize_t n = sendmsg(RELAY_FD, &msg, MSG_NOSIGNAL);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
		{
			web.failed = true;
			break;
		}
		size_t written = n;
		while (written >= msg.msg_iov->iov_len)
		{
			written -= msg.msg_iov->iov_len;
			msg.msg_iov++;
			if (--msg.msg_iovlen == 0)
				break;
		}
		if (written)
		{
			msg.msg_iov->iov_base = (BYTE*)msg.msg_iov->iov_base + written;
			msg.msg_iov->iov_len -= written;
		}
	}
	pthread_mutex_unlock(&outputLock);
	return !web.failed;
}

static BOOL dispatch(rdpInput* input, const BYTE* p)
{
	const UINT16 type = get16(p);
	const UINT16 flags = get16(p + 2);
	const UINT16 x = get16(p + 4);
	const UINT16 y = get16(p + 6);
	switch (type)
	{
		case 1:
		{
			const UINT16 buttons =
			    flags & (PTR_FLAGS_BUTTON1 | PTR_FLAGS_BUTTON2 | PTR_FLAGS_BUTTON3);
			if (flags & PTR_FLAGS_DOWN)
				web.buttons |= buttons;
			else
				web.buttons &= ~buttons;
			web.x = x;
			web.y = y;
			return freerdp_input_send_mouse_event(input, flags, x, y);
		}
		case 2:
			if (x > UINT8_MAX || (flags & ~(KBD_FLAGS_RELEASE | KBD_FLAGS_EXTENDED)))
				return FALSE;
			if (!freerdp_input_send_keyboard_event(input, flags, x))
				return FALSE;
			web.keys[!!(flags & KBD_FLAGS_EXTENDED)][x] = !(flags & KBD_FLAGS_RELEASE);
			break;
		case 3:
			if (flags & ~KBD_FLAGS_RELEASE)
				return FALSE;
			if (!freerdp_input_send_unicode_keyboard_event(input, flags, x))
				return FALSE;
			web.unicode[x] = !(flags & KBD_FLAGS_RELEASE);
			break;
		case 4:
			if (!valid_size(x, y) || (x & 1))
				return FALSE;
			web.width = x;
			web.height = y;
			return TRUE;
		case 5:
			/* Zero remains QUEUE_DEPTH_UNAVAILABLE for older viewers. */
			return graphics_ack(get32(p + 4), flags * 64u);
		case 6:
			web.stop = TRUE;
			return TRUE;
		default:
			return FALSE;
	}
	/* FreeRDP can report success for skipped events during reactivation. */
	if (!(flags & KBD_FLAGS_RELEASE) && freerdp_is_active_state(input->context) &&
	    !freerdp_settings_get_bool(input->context->settings, FreeRDP_SuspendInput))
		web.keyPresses++;
	return TRUE;
}

static BOOL read_input(rdpContext* context)
{
	/* One bounded turn leaves time for RDP timers even during pointer floods. */
	for (unsigned i = 0; i < 256; i++)
	{
		const ssize_t n = recv(RELAY_FD, web.packet + web.received,
		                       sizeof(web.packet) - web.received, MSG_DONTWAIT);
		if (n == 0)
		{
			web.stop = TRUE;
			break;
		}
		if (n < 0)
		{
			if (errno == EINTR)
				continue;
			if (errno != EAGAIN && errno != EWOULDBLOCK)
				return FALSE;
			break;
		}
		web.received += n;
		if (web.received == sizeof(web.packet))
		{
			web.received = 0;
			if (get32(web.packet) != 8 || !dispatch(context->input, web.packet + 4))
				return FALSE;
			if (web.stop)
				break;
		}
	}
	if (web.width)
	{
		pthread_mutex_lock(&displayLock);
		if (web.display && web.canResize)
		{
			DISPLAY_CONTROL_MONITOR_LAYOUT m = { .Flags = DISPLAY_CONTROL_MONITOR_PRIMARY,
				                                 .Width = web.width,
				                                 .Height = web.height,
				                                 .DesktopScaleFactor = 100,
				                                 .DeviceScaleFactor = 100 };
			m.PhysicalWidth = m.Width * 254 / 960;
			m.PhysicalHeight = m.Height * 254 / 960;
			if (web.display->SendMonitorLayout(web.display, 1, &m) != CHANNEL_RC_OK)
				web.failed = true;
			web.width = 0;
		}
		pthread_mutex_unlock(&displayLock);
	}
	return !web.failed && graphics_flush();
}

static void release_input(rdpInput* input)
{
	for (unsigned ext = 0; ext < 2; ext++)
		for (unsigned key = 0; key < 256; key++)
			if (web.keys[ext][key] &&
			    !freerdp_input_send_keyboard_event(
			        input, KBD_FLAGS_RELEASE | (ext ? KBD_FLAGS_EXTENDED : 0), key))
				return;
	for (unsigned unit = 0; unit <= UINT16_MAX; unit++)
		if (web.unicode[unit] &&
		    !freerdp_input_send_unicode_keyboard_event(input, KBD_FLAGS_RELEASE, unit))
			return;
	for (UINT16 mask = PTR_FLAGS_BUTTON1; mask <= PTR_FLAGS_BUTTON3; mask <<= 1)
		if ((web.buttons & mask) && !freerdp_input_send_mouse_event(input, mask, web.x, web.y))
			return;
}

static UINT caps(DispClientContext* disp, UINT32 monitors, UINT32 a, UINT32 b)
{
	pthread_mutex_lock(&displayLock);
	web.canResize = (web.display == disp && monitors && a && b);
	pthread_mutex_unlock(&displayLock);
	return CHANNEL_RC_OK;
}

static void connected(WINPR_ATTR_UNUSED void* data, const ChannelConnectedEventArgs* e)
{
	web_devices_channel(e->name, e->pInterface);
	if (!strcmp(e->name, RDPGFX_DVC_CHANNEL_NAME) && !graphics_open(e->pInterface, web.flags))
		web.failed = true;
	if (!strcmp(e->name, DISP_DVC_CHANNEL_NAME) && e->pInterface)
	{
		pthread_mutex_lock(&displayLock);
		web.display = e->pInterface;
		web.display->DisplayControlCaps = caps;
		pthread_mutex_unlock(&displayLock);
	}
}

static void disconnected(WINPR_ATTR_UNUSED void* data, const ChannelDisconnectedEventArgs* e)
{
	web_devices_channel(e->name, NULL);
	if (!strcmp(e->name, RDPGFX_DVC_CHANNEL_NAME))
		graphics_close();
	if (!strcmp(e->name, DISP_DVC_CHANNEL_NAME))
	{
		pthread_mutex_lock(&displayLock);
		web.display = NULL;
		web.canResize = FALSE;
		pthread_mutex_unlock(&displayLock);
	}
}

static BOOL cursor(WINPR_ATTR_UNUSED rdpContext* ctx, rdpPointer* p)
{
	static const gdiPalette palette = { .format = PIXEL_FORMAT_RGBA32 };
	if (!p || !p->width || !p->height || p->width > 384 || p->height > 384)
		return FALSE;
	const size_t length = p->height * p->width * 4u;
	BYTE* rgba = calloc(1, length);
	if (!rgba)
		return FALSE;
	BYTE msg[9] = { WEB_CURSOR };
	put16(msg + 1, p->width);
	put16(msg + 3, p->height);
	put16(msg + 5, p->xPos);
	put16(msg + 7, p->yPos);
	const BOOL ok = freerdp_image_copy_from_pointer_data(rgba, PIXEL_FORMAT_RGBA32, p->width * 4, 0,
	                                                     0, p->width, p->height, p->xorMaskData,
	                                                     p->lengthXorMask, p->andMaskData,
	                                                     p->lengthAndMask, p->xorBpp, &palette) &&
	                emit(msg, sizeof(msg), rgba, length);
	free(rgba);
	return ok;
}

static BOOL cursor_hide(WINPR_ATTR_UNUSED rdpContext* ctx)
{
	const BYTE msg[9] = { WEB_CURSOR };
	return emit(msg, sizeof(msg), NULL, 0);
}

static BOOL cursor_arrow(WINPR_ATTR_UNUSED rdpContext* ctx)
{
	const BYTE msg[9] = { WEB_CURSOR, 255, 255 };
	return emit(msg, sizeof(msg), NULL, 0);
}

static BOOL post_connect(freerdp* instance)
{
	/* FreeRDP registers pointer caching before PostConnect. All rendering uses
	 * the graphics channel, so there is no local GDI framebuffer to allocate. */
	rdpPointer p = {
		.size = sizeof(p), .Set = cursor, .SetNull = cursor_hide, .SetDefault = cursor_arrow
	};
	graphics_register_pointer(instance->context->graphics, &p);
	return TRUE;
}

// The general CLI loader adds a device bus and fake audio for network
// autodetection. Our fixed peer only needs graphics and display control.
static BOOL load_channels(freerdp* instance)
{
	rdpContext* ctx = instance->context;
	rdpSettings* s = ctx->settings;
	const char* gfx[] = { RDPGFX_CHANNEL_NAME };
	const char* disp[] = { DISP_CHANNEL_NAME };
	PVIRTUALCHANNELENTRY entry = freerdp_channels_load_static_addin_entry(
	    "drdynvc", NULL, NULL, FREERDP_ADDIN_CHANNEL_STATIC | FREERDP_ADDIN_CHANNEL_ENTRYEX);
	return entry && web_devices_load(ctx, (BYTE)web.flags) &&
	       freerdp_client_add_dynamic_channel(s, 1, gfx) &&
	       freerdp_client_add_dynamic_channel(s, 1, disp) &&
	       freerdp_settings_set_bool(s, FreeRDP_SupportDynamicChannels, TRUE) &&
	       freerdp_channels_client_load_ex(ctx->channels, s,
	                                       WINPR_FUNC_PTR_CAST(entry, PVIRTUALCHANNELENTRYEX),
	                                       s) == CHANNEL_RC_OK;
}

static BOOL configure(freerdp* instance, const Config* config)
{
	rdpContext* ctx = instance->context;
	rdpSettings* s = ctx->settings;
	instance->PostConnect = post_connect;
	instance->LoadChannels = load_channels;
	if (freerdp_register_addin_provider(freerdp_channels_load_static_addin_entry, 0) !=
	        CHANNEL_RC_OK ||
	    PubSub_SubscribeChannelConnected(ctx->pubSub, connected) < 0 ||
	    PubSub_SubscribeChannelDisconnected(ctx->pubSub, disconnected) < 0)
		return FALSE;
	// An exact fingerprint match is checked before external verification.
	// Otherwise fail closed with no verifier, trust store or interactive prompt.
#define SET(k, v) freerdp_settings_set_bool(s, FreeRDP_##k, (v))
#define NUM(k, v) freerdp_settings_set_uint32(s, FreeRDP_##k, (v))
#define STR(k, v) freerdp_settings_set_string(s, FreeRDP_##k, (v))
	return STR(ServerHostname, "127.0.0.1") && NUM(ServerPort, config->port) &&
	       STR(Username, config->user) && STR(Password, config->password) &&
	       STR(CertificateAcceptedFingerprints, config->fingerprint) &&
	       SET(ExternalCertificateManagement, TRUE) && SET(NlaSecurity, TRUE) &&
	       SET(RdpSecurity, FALSE) && SET(TlsSecurity, FALSE) && SET(ExtSecurity, FALSE) &&
	       SET(RedirectClipboard, FALSE) && SET(DeviceRedirection, FALSE) &&
	       SET(AudioPlayback, FALSE) && SET(AudioCapture, FALSE) &&
	       NUM(DesktopWidth, config->width) && NUM(DesktopHeight, config->height) &&
	       NUM(ColorDepth, 32) && SET(SoftwareGdi, FALSE) && SET(SupportGraphicsPipeline, TRUE) &&
	       SET(SupportDisplayControl, TRUE) && SET(DynamicResolutionUpdate, TRUE) &&
	       SET(GfxProgressive, TRUE) && SET(GfxH264, (web.flags & 1) != 0) &&
	       SET(GfxAVC444, FALSE) && SET(GfxAVC444v2, FALSE) &&
	       /* advertise() uses browser capabilities. No local HEVC decoder is needed. */
	       SET(GfxCodecHEVC, FALSE) && SET(GfxCodecHEVC444, FALSE) &&
	       SET(GfxPlanar, TRUE) && NUM(GfxCapsFilter, 0) && SET(NetworkAutoDetect, TRUE) &&
	       SET(AutoReconnectionEnabled, FALSE) && SET(SupportMultitransport, FALSE) &&
	       SET(SupportMultitransportUdp, FALSE);
#undef SET
#undef NUM
#undef STR
}

int main(int argc, char** argv)
{
	/* Exercise the packaged loader and client initialization without a relay or desktop. */
	if (argc == 2 && strcmp(argv[1], "--check") == 0)
	{
		freerdp* client = freerdp_new();
		if (!client)
			return 1;
		const BOOL ready = freerdp_context_new(client);
		if (ready)
			freerdp_context_free(client);
		freerdp_free(client);
		return ready ? 0 : 1;
	}
	if (argc != 1)
		return 2;
	signal(SIGPIPE, SIG_IGN);
	const struct timeval limit = { .tv_sec = 10 };
	if (setsockopt(RELAY_FD, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)) ||
	    setsockopt(RELAY_FD, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit)))
		return 1;
	Config config = { 0 };
	if (!handshake(&config))
		return 1;
	web.flags = config.flags;
	const char* failure = "FreeRDP initialization failed";
	BOOL active = FALSE;
	HANDLE relay = CreateFileDescriptorEvent(NULL, TRUE, FALSE, RELAY_FD, WINPR_FD_READ);
	freerdp* rdp = freerdp_new();
	rdpContext* ctx = NULL;
	if (!relay || !rdp || !freerdp_context_new(rdp))
		goto out;
	ctx = rdp->context;
	if (!configure(rdp, &config))
		goto out;
	SecureZeroMemory(&config, sizeof(config));
	if (!freerdp_connect(rdp))
	{
		failure = freerdp_get_last_error_name(freerdp_get_last_error(ctx));
		goto out;
	}
	active = TRUE;
	const BYTE ready = WEB_CONNECTED;
	if (!emit(&ready, 1, NULL, 0))
		goto out;
	failure = NULL;
	while (!web.stop && !freerdp_shall_disconnect_context(ctx))
	{
		web_devices_tick();
		HANDLE events[MAXIMUM_WAIT_OBJECTS];
		DWORD n = freerdp_get_event_handles(ctx, events, ARRAYSIZE(events) - 1);
		if (!n || n >= ARRAYSIZE(events))
		{
			failure = "RDP event registration failed";
			break;
		}
		events[n++] = relay;
		if (WaitForMultipleObjects(n, events, FALSE, 16) == WAIT_FAILED || !read_input(ctx) ||
		    !freerdp_check_event_handles(ctx))
		{
			failure = "RDP connection ended";
			break;
		}
	}
out:
	SecureZeroMemory(&config, sizeof(config));
	if (active)
	{
		release_input(ctx->input);
		fprintf(stderr, "web-native: key_presses=%" PRIu64 "\n", web.keyPresses);
	}
	if (failure && !web.stop)
	{
		const BYTE error = WEB_ERROR;
		emit(&error, 1, failure, strlen(failure));
	}
	if (ctx)
	{
		if (active && web.stop)
			freerdp_set_last_error(ctx, FREERDP_ERROR_CONNECT_CANCELLED);
		web_devices_stop();
		freerdp_disconnect(rdp);
		PubSub_UnsubscribeChannelConnected(ctx->pubSub, connected);
		PubSub_UnsubscribeChannelDisconnected(ctx->pubSub, disconnected);
		freerdp_context_free(rdp);
	}
	freerdp_free(rdp);
	if (relay)
		CloseHandle(relay);
	close(RELAY_FD);
	return failure && !web.stop ? 1 : 0;
}
