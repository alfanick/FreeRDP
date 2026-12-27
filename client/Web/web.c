// SPDX-License-Identifier: Apache-2.0
// A single browser tab owns one endpoint. Network callbacks and input run on
// the browser main thread. No FreeRDP calls that could block are made there.
#include <freerdp/config.h>
#include <winpr/sysinfo.h>
#include <winpr/wlog.h>
#include <freerdp/addin.h>
#include <freerdp/client.h>
#include <freerdp/channels/channels.h>
#include "devices.h"
#include <freerdp/client/cmdline.h>
#include <freerdp/client/channels.h>
#include <freerdp/client/disp.h>
#include <freerdp/client/rdpgfx.h>
#include <freerdp/gdi/gdi.h>
#include <freerdp/gdi/gfx.h>
#include <freerdp/graphics.h>
#include <freerdp/input.h>
#include <freerdp/log.h>
#include <freerdp/codec/color.h>
#include <emscripten.h>
#include <pthread.h>
#include <stdatomic.h>
#include "transport.h"

typedef struct
{
	UINT16 type, flags, x, y;
} Event;

static struct
{
	char user[128], password[256], host[256], fingerprint[72];
	int width, height, flags, port;
	atomic_bool started, stop, failed;
	Event events[1024];
	atomic_uint head, tail, requested;
	atomic_uint frames, codec;
	DispClientContext* display;
	BOOL canResize;
	pcRdpgfxSurfaceCommand surface;
} web;

static pthread_mutex_t displayLock = PTHREAD_MUTEX_INITIALIZER;

// Remember only a fixed category. A worker cannot call the browser while
// holding FreeRDP's log or tunnel locks. A failed early negotiation can
// continue over TCP, so report only if the connection actually ends.
static _Atomic(const char*) tunnelFailure;

static BOOL classify_log(const wLogMessage* msg)
{
	const char* text = msg->TextString;
	if (!text || !msg->FunctionName)
		return TRUE;
	const char* code = NULL;
	if (!strcmp(msg->FunctionName, "rdpudp_fail"))
	{
		if (strstr(text, "unacknowledged too many times"))
			code = "rdp-udp-retries";
		else if (strstr(text, "nothing heard from the peer"))
			code = "rdp-udp-silent";
		else if (strstr(text, "stuck behind a chunk"))
			code = "rdp-udp-stall";
		else
			code = "rdp-udp-failed";
	}
	else if (!strcmp(msg->FunctionName, "emt_fail"))
		code = "rdp-tunnel-failed";
	else if (!strcmp(msg->FunctionName, "multitransport_callback_failed"))
		code = "rdp-tunnel-channel";
	if (code)
	{
		const char* empty = NULL;
		atomic_compare_exchange_strong(&tunnelFailure, &empty, code);
	}
	return TRUE;
}

static void status(const char* name, const char* message)
{
	MAIN_THREAD_EM_ASM({ Module.webStatus(UTF8ToString($0), UTF8ToString($1)); }, name, message);
}

static void queue(UINT16 type, UINT16 flags, UINT16 x, UINT16 y)
{
	const unsigned next = (web.head + 1) % ARRAYSIZE(web.events);
	if (next == web.tail)
	{
		// Avoid losing key/button releases and leaving a modifier held.
		if (type != 0 || flags != PTR_FLAGS_MOVE)
			web.failed = true;
		return;
	}
	web.events[web.head] = (Event){ type, flags, x, y };
	web.head = next;
}

EMSCRIPTEN_KEEPALIVE void web_pointer(int x, int y, int flags)
{
	queue(0, flags, x, y);
}
EMSCRIPTEN_KEEPALIVE void web_key(int code, int down, int extended)
{
	queue(1, (down ? 0 : KBD_FLAGS_RELEASE) | (extended ? KBD_FLAGS_EXTENDED : 0), code, 0);
}
EMSCRIPTEN_KEEPALIVE void web_unicode(int unit, int down)
{
	queue(2, down ? 0 : KBD_FLAGS_RELEASE, unit, 0);
}
EMSCRIPTEN_KEEPALIVE void web_stop(void)
{
	web.stop = true;
}

static BOOL valid_size(int w, int h)
{
	return w >= 200 && h >= 200 && w <= 8192 && h <= 8192 && w * h <= 16777216 && !(w & 1);
}

EMSCRIPTEN_KEEPALIVE void web_display(int w, int h)
{
	if (valid_size(w, h))
		web.requested = ((UINT32)w << 16) | h;
}

static BOOL input(rdpContext* ctx)
{
	while (web.tail != web.head)
	{
		const Event e = web.events[web.tail];
		web.tail = (web.tail + 1) % ARRAYSIZE(web.events);
		BOOL ok = FALSE;
		switch (e.type)
		{
			case 0:
				ok = freerdp_input_send_mouse_event(ctx->input, e.flags, e.x, e.y);
				break;
			case 1:
				ok = freerdp_input_send_keyboard_event(ctx->input, e.flags, (UINT8)e.x);
				break;
			case 2:
				ok = freerdp_input_send_unicode_keyboard_event(ctx->input, e.flags, e.x);
				break;
		}
		if (!ok)
			return FALSE;
	}
	if (web.requested)
	{
		BOOL rejected = FALSE;
		pthread_mutex_lock(&displayLock);
		if (web.display && web.canResize)
		{
			const UINT32 size = atomic_exchange(&web.requested, 0);
			DISPLAY_CONTROL_MONITOR_LAYOUT m = { .Flags = DISPLAY_CONTROL_MONITOR_PRIMARY,
				                                 .Width = size >> 16,
				                                 .Height = size & 65535,
				                                 .DesktopScaleFactor = 100,
				                                 .DeviceScaleFactor = 100 };
			m.PhysicalWidth = m.Width * 254 / 960;
			m.PhysicalHeight = m.Height * 254 / 960;
			rejected = web.display->SendMonitorLayout(web.display, 1, &m) != CHANNEL_RC_OK;
		}
		pthread_mutex_unlock(&displayLock);
		// The previous desktop remains usable if the optional display channel
		// rejects a resize. The transport detects a real disconnect separately.
		if (rejected)
			MAIN_THREAD_EM_ASM({ Module.webDiagnostic("resize-rejected"); });
	}
	return !web.failed;
}

static UINT caps(DispClientContext* disp, UINT32 monitors, UINT32 a, UINT32 b)
{
	pthread_mutex_lock(&displayLock);
	web.canResize = (web.display == disp && monitors && a && b);
	pthread_mutex_unlock(&displayLock);
	return CHANNEL_RC_OK;
}

static UINT surface(RdpgfxClientContext* gfx, const RDPGFX_SURFACE_COMMAND* cmd)
{
	const UINT rc = web.surface(gfx, cmd);
	if (rc == CHANNEL_RC_OK && cmd->codecId != RDPGFX_CODECID_PLANAR)
		web.codec = cmd->codecId;
	return rc;
}

static void connected(void* data, const ChannelConnectedEventArgs* e)
{
	web_devices_channel(e->name, e->pInterface);
	rdpContext* ctx = data;
	if (!strcmp(e->name, RDPGFX_DVC_CHANNEL_NAME))
	{
		RdpgfxClientContext* gfx = e->pInterface;
		if (!ctx->gdi || !gfx || !gdi_graphics_pipeline_init(ctx->gdi, gfx))
			web.failed = true;
		else
		{
			web.surface = gfx->SurfaceCommand;
			gfx->SurfaceCommand = surface;
		}
	}
	if (!strcmp(e->name, DISP_DVC_CHANNEL_NAME) && e->pInterface)
	{
		pthread_mutex_lock(&displayLock);
		web.display = e->pInterface;
		web.display->DisplayControlCaps = caps;
		pthread_mutex_unlock(&displayLock);
	}
}

static void disconnected(void* data, const ChannelDisconnectedEventArgs* e)
{
	web_devices_channel(e->name, NULL);
	rdpContext* ctx = data;
	if (!strcmp(e->name, RDPGFX_DVC_CHANNEL_NAME) && ctx->gdi && e->pInterface)
		gdi_graphics_pipeline_uninit(ctx->gdi, e->pInterface);
	if (!strcmp(e->name, DISP_DVC_CHANNEL_NAME))
	{
		pthread_mutex_lock(&displayLock);
		web.display = NULL;
		web.canResize = FALSE;
		pthread_mutex_unlock(&displayLock);
	}
}

static BOOL begin(rdpContext* ctx)
{
	HGDI_WND wnd = ctx->gdi->primary->hdc->hwnd;
	wnd->invalid->null = TRUE;
	wnd->ninvalid = 0;
	return TRUE;
}

static BOOL paint(rdpContext* ctx)
{
	rdpGdi* gdi = ctx->gdi;
	HGDI_WND wnd = gdi->primary->hdc->hwnd;
	if (wnd->invalid->null)
		return TRUE;
	const BOOL sparse = wnd->ninvalid > 0 && wnd->ninvalid <= 8;
	const GDI_RGN* rect = sparse ? wnd->cinvalid : wnd->invalid;
	for (int i = 0; i < (sparse ? wnd->ninvalid : 1); i++, rect++)
	{
		if (rect->x < 0 || rect->y < 0 || rect->w < 1 || rect->h < 1 ||
		    rect->x > gdi->width - rect->w || rect->y > gdi->height - rect->h)
			return FALSE;
		const BYTE* src = gdi->primary_buffer + (size_t)rect->y * gdi->stride + rect->x * 4;
		MAIN_THREAD_EM_ASM(
		    { Module.webPaint($0, $1, $2, $3, $4, $5, HEAPU8); }, rect->x, rect->y, rect->w, rect->h,
		    gdi->stride, src);
	}
	web.frames++;
	return begin(ctx);
}

static BOOL resize(rdpContext* ctx)
{
	const UINT32 w = freerdp_settings_get_uint32(ctx->settings, FreeRDP_DesktopWidth);
	const UINT32 h = freerdp_settings_get_uint32(ctx->settings, FreeRDP_DesktopHeight);
	if (!gdi_resize(ctx->gdi, w, h))
		return FALSE;
	MAIN_THREAD_EM_ASM({ Module.webResize($0, $1); }, w, h);
	return TRUE;
}

static BOOL cursor(rdpContext* ctx, rdpPointer* p)
{
	if (!p || p->width > 384 || p->height > 384)
		return FALSE;
	BYTE* rgba = calloc(p->height * p->width, 4);
	if (!rgba)
		return FALSE;
	const BOOL ok = freerdp_image_copy_from_pointer_data(
	    rgba, PIXEL_FORMAT_RGBA32, p->width * 4, 0, 0, p->width, p->height, p->xorMaskData,
	    p->lengthXorMask, p->andMaskData, p->lengthAndMask, p->xorBpp, &ctx->gdi->palette);
	if (ok)
		MAIN_THREAD_EM_ASM(
		    { Module.webCursor($0, $1, $2, $3, $4); }, p->width, p->height, p->xPos, p->yPos, rgba);
	free(rgba);
	return ok;
}

static BOOL cursor_hide(rdpContext* ctx)
{
	MAIN_THREAD_EM_ASM({ Module.webCursor(0, 0, 0, 0, 0); });
	return TRUE;
}

static BOOL cursor_arrow(rdpContext* ctx)
{
	MAIN_THREAD_EM_ASM({ Module.webCursor(-1, -1, 0, 0, 0); });
	return TRUE;
}

static BOOL post_connect(freerdp* instance)
{
	rdpContext* ctx = instance->context;
	if (!gdi_init(instance, PIXEL_FORMAT_RGBA32))
		return FALSE;
	ctx->update->BeginPaint = begin;
	ctx->update->EndPaint = paint;
	ctx->update->DesktopResize = resize;
	rdpPointer p = {
		.size = sizeof(p), .Set = cursor, .SetNull = cursor_hide, .SetDefault = cursor_arrow
	};
	graphics_register_pointer(ctx->graphics, &p);
	MAIN_THREAD_EM_ASM({ Module.webResize($0, $1); }, ctx->gdi->width, ctx->gdi->height);
	return TRUE;
}

static void report(void)
{
	const char* codec = "Pending";
	switch (web.codec)
	{
		case RDPGFX_CODECID_AVC420:
			codec = "H.264";
			break;
		case RDPGFX_CODECID_HEVC420:
			codec = "HEVC";
			break;
		case RDPGFX_CODECID_CAPROGRESSIVE:
		case RDPGFX_CODECID_CAPROGRESSIVE_V2:
			codec = "Progressive";
			break;
		default:
			break;
	}
	MAIN_THREAD_EM_ASM(
	    { Module.webStats(JSON.stringify({ codec: UTF8ToString($0), frames: $1 })); }, codec,
	    atomic_load(&web.frames));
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

static BOOL configure(freerdp* instance)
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
	return STR(ServerHostname, web.host) && NUM(ServerPort, web.port) && STR(Username, web.user) &&
	       STR(Password, web.password) && STR(CertificateAcceptedFingerprints, web.fingerprint) &&
	       SET(ExternalCertificateManagement, TRUE) && SET(NlaSecurity, TRUE) &&
	       SET(RdpSecurity, FALSE) && SET(TlsSecurity, FALSE) && SET(ExtSecurity, FALSE) &&
	       SET(RedirectClipboard, FALSE) && SET(DeviceRedirection, FALSE) &&
	       SET(AudioPlayback, FALSE) && SET(AudioCapture, FALSE) && NUM(DesktopWidth, web.width) &&
	       NUM(DesktopHeight, web.height) && NUM(ColorDepth, 32) && SET(SoftwareGdi, TRUE) &&
	       SET(SupportGraphicsPipeline, TRUE) && SET(SupportDisplayControl, TRUE) &&
	       SET(DynamicResolutionUpdate, TRUE) && SET(GfxProgressive, TRUE) &&
	       SET(GfxH264, (web.flags & 1) != 0) && SET(GfxAVC444, FALSE) && SET(GfxAVC444v2, FALSE) &&
	       SET(GfxCodecHEVC, (web.flags & 2) != 0) && SET(GfxCodecHEVC444, FALSE) &&
	       SET(GfxPlanar, TRUE) && NUM(GfxCapsFilter, (web.flags & 2) ? 0xffc : 0xfffffffc) &&
	       SET(NetworkAutoDetect, TRUE) && SET(AutoReconnectionEnabled, FALSE) &&
	       web_transport_install(instance, (web.flags & 4) != 0);
#undef SET
#undef NUM
#undef STR
}

static void* run(void* arg)
{
	freerdp* rdp = freerdp_new();
	rdpContext* ctx = NULL;
	const char* failure = "Could not initialize FreeRDP";
	status("connecting", "Negotiating RDP");
	if (!rdp || !freerdp_context_new(rdp))
		goto out;
	ctx = rdp->context;
	if (!configure(rdp))
		goto out;
	SecureZeroMemory(web.password, sizeof(web.password));
	if (!freerdp_connect(rdp))
	{
		failure = freerdp_get_last_error_name(freerdp_get_last_error(ctx));
		goto out;
	}
	status("connected", "RDP connected");
	failure = NULL;
	UINT64 next = 0;
	const char* reason = "rdp-eof";
	while (!web.stop && !freerdp_shall_disconnect_context(ctx))
	{
		web_devices_tick();
		HANDLE handles[MAXIMUM_WAIT_OBJECTS];
		DWORD n = freerdp_get_event_handles(ctx, handles, ARRAYSIZE(handles));
		if (!n || WaitForMultipleObjects(n, handles, FALSE, 8) == WAIT_FAILED)
			reason = "rdp-wait";
		else if (!input(ctx))
			reason = web.failed ? "rdp-client-state" : "rdp-input";
		else if (!freerdp_check_event_handles(ctx))
			reason = getChannelError(ctx) ? "rdp-channel" : "rdp-events";
		else
			reason = NULL;
		if (reason)
		{
			failure = "RDP transport closed";
			break;
		}
		UINT64 now = GetTickCount64();
		if (now >= next)
		{
			report();
			next = now + 500;
		}
	}
	// Send before TLS shutdown. Otherwise the relay can see EOF and close
	// WebRTC before the browser learns which client operation failed.
	if (!web.stop)
	{
		const char* cause = atomic_load(&tunnelFailure);
		if (cause && freerdp_get_last_error(ctx) == FREERDP_ERROR_CONNECT_TRANSPORT_FAILED)
			reason = cause;
		MAIN_THREAD_EM_ASM({ Module.webDiagnostic(UTF8ToString($0)); }, reason ? reason : "rdp-eof");
	}
out:
	SecureZeroMemory(web.password, sizeof(web.password));
	if (ctx)
	{
		if (web.stop && !failure)
			freerdp_set_last_error(ctx, FREERDP_ERROR_CONNECT_CANCELLED);
		web_devices_stop();
		freerdp_disconnect(rdp);
		PubSub_UnsubscribeChannelConnected(ctx->pubSub, connected);
		PubSub_UnsubscribeChannelDisconnected(ctx->pubSub, disconnected);
		gdi_free(rdp);
		freerdp_context_free(rdp);
	}
	freerdp_free(rdp);
	if (failure && !web.stop)
		status("error", failure);
	else
		status("disconnected", "Session ended");
	return NULL;
}

EMSCRIPTEN_KEEPALIVE int web_start(int w, int h, int flags, const char* user, const char* password,
                                   const char* host, int port, const char* sha256, const char* level)
{
	if (!valid_size(w, h) || !user || !password || !host || !sha256 ||
	    strlen(user) >= sizeof(web.user) || strlen(password) >= sizeof(web.password) ||
	    strlen(host) >= sizeof(web.host) || port < 1 || port > UINT16_MAX || strlen(sha256) != 64 ||
	    strspn(sha256, "0123456789abcdefABCDEF") != 64 || atomic_exchange(&web.started, true))
		return 0;
	// Verbose session diagnostics are emitted by the relay. Keep raw PDU
	// traces out of the browser console even when the relay runs at trace.
	wLog* root = WLog_GetRoot();
	DWORD severity = WLOG_OFF;
	if (level && *level)
	{
		wLogCallbacks callbacks = { .message = classify_log };
		if (!WLog_SetLogAppenderType(root, WLOG_APPENDER_CALLBACK) ||
		    !WLog_ConfigureAppender(WLog_GetLogAppender(root), "callbacks", &callbacks))
			return 0;
		severity = WLOG_WARN;
	}
	if (!WLog_SetLogLevel(root, severity))
		return 0;
	web.width = w;
	web.height = h;
	web.flags = flags;
	web.port = port;
	snprintf(web.host, sizeof(web.host), "%s", host);
	snprintf(web.user, sizeof(web.user), "%s", user);
	snprintf(web.password, sizeof(web.password), "%s", password);
	snprintf(web.fingerprint, sizeof(web.fingerprint), "sha256:%s", sha256);
	pthread_t worker;
	if (pthread_create(&worker, NULL, run, NULL))
	{
		SecureZeroMemory(web.password, sizeof(web.password));
		return 0;
	}
	pthread_detach(worker);
	return 1;
}
