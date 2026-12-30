/* Modified by the Console RDP project, 2026. */
/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 *
 * Copyright 2014 Marc-Andre Moreau <marcandre.moreau@gmail.com>
 * Copyright 2017 Armin Novak <armin.novak@thincast.com>
 * Copyright 2017 Thincast Technologies GmbH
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

#include <freerdp/config.h>

#include <winpr/crt.h>
#include <winpr/assert.h>
#include <winpr/cast.h>
#include <winpr/file.h>
#include <winpr/path.h>
#include <winpr/synch.h>
#include <winpr/thread.h>
#include <winpr/sysinfo.h>
#include <winpr/interlocked.h>

#include <freerdp/log.h>
#include <freerdp/utils/gfx.h>
#include <freerdp/channels/drdynvc.h>
#if defined(WITH_RDPEUDP_SERVER)
#include <freerdp/server/udp.h>
#endif

#include "shadow.h"
#include "shadow_autodetect.h"
#include "shadow_dynamic.h"
#include "shadow_fit.h"
#include "shadow_disp.h"
#include "shadow_rfx_dirty.h"
#include "shadow_detail.h"
#include "shadow_rdpsnd.h"
#ifdef WITH_SHADOW_TOUCH
#include "X11/x11_touch.h"
#endif

#ifdef WITH_SHADOW_CAMERA
#include "X11/x11_camera.h"
#endif
#ifdef WITH_SHADOW_LOCATION
#include "X11/x11_location.h"
#endif

#include "shadow_cliprdr.h"
#ifdef WITH_SHADOW_X11_DRIVES
#include "X11/x11_drives.h"
#endif

#define TAG CLIENT_TAG("shadow")

#define SHADOW_CLIENT_MAX_INVALID_RECTS 256
#define SHADOW_CLIENT_THREAD_STACK_SIZE (8ull * 1024ull * 1024ull)

typedef struct
{
	BOOL gfxOpened;
	BOOL gfxSurfaceCreated;
} SHADOW_GFX_STATUS;

WINPR_ATTR_NODISCARD
static BOOL shadow_avc420_enabled(const rdpShadowClient* client);
WINPR_ATTR_NODISCARD
static BOOL shadow_avc444_enabled(const rdpShadowClient* client);

/* See https://github.com/FreeRDP/FreeRDP/issues/10413
 *
 * Microsoft ditched support for RFX and multiple rectangles in BitmapUpdate for
 * windows 11 24H2.
 *
 * So send all updates only with a single rectangle.
 */
#define BitmapUpdateProxy(client, bitmap) \
	BitmapUpdateProxyEx((client), (bitmap), __FILE__, __LINE__, __func__)
WINPR_ATTR_NODISCARD
static BOOL BitmapUpdateProxyEx(rdpShadowClient* client, const BITMAP_UPDATE* bitmap,
                                const char* file, size_t line, const char* fkt)
{
	WINPR_ASSERT(client);
	WINPR_ASSERT(bitmap);

	rdpShadowServer* server = client->server;
	WINPR_ASSERT(server);

	rdpContext* context = (rdpContext*)client;

	rdpUpdate* update = context->update;
	WINPR_ASSERT(update);

	if (server->SupportMultiRectBitmapUpdates)
	{
		const BOOL rc = IFCALLRESULT(FALSE, update->BitmapUpdate, context, bitmap);
		if (!rc)
		{
			const DWORD log_level = WLOG_ERROR;
			wLog* log = WLog_Get(TAG);
			if (WLog_IsLevelActive(log, log_level))
			{
				WLog_PrintTextMessage(log, log_level, line, file, fkt,
				                      "BitmapUpdate[count %" PRIu32 "] failed", bitmap->number);
			}
			return FALSE;
		}
	}
	else
	{
		for (UINT32 x = 0; x < bitmap->number; x++)
		{
			BITMAP_UPDATE cur = WINPR_C_ARRAY_INIT;
			BITMAP_DATA* bmp = &bitmap->rectangles[x];
			cur.rectangles = bmp;
			cur.number = 1;
			cur.skipCompression = bitmap->skipCompression;
			const BOOL rc = IFCALLRESULT(FALSE, update->BitmapUpdate, context, &cur);
			if (!rc)
			{
				const DWORD log_level = WLOG_ERROR;
				wLog* log = WLog_Get(TAG);
				if (WLog_IsLevelActive(log, log_level))
				{
					WLog_PrintTextMessage(log, log_level, line, file, fkt,
					                      "BitmapUpdate[count 1, at %" PRIu32 "] failed", x);
				}
				return FALSE;
			}
		}
	}

	return TRUE;
}

WINPR_ATTR_NODISCARD
static inline BOOL shadow_client_rdpgfx_new_surface(rdpShadowClient* client)
{
	UINT error = CHANNEL_RC_OK;
	RDPGFX_CREATE_SURFACE_PDU createSurface;
	RDPGFX_MAP_SURFACE_TO_OUTPUT_PDU surfaceToOutput;
	RdpgfxServerContext* context = nullptr;
	rdpSettings* settings = nullptr;

	WINPR_ASSERT(client);
	context = client->rdpgfx;
	WINPR_ASSERT(context);
	settings = ((rdpContext*)client)->settings;
	WINPR_ASSERT(settings);

	WINPR_ASSERT(freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth) <= UINT16_MAX);
	WINPR_ASSERT(freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight) <= UINT16_MAX);
	createSurface.width = (UINT16)freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
	createSurface.height = (UINT16)freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
	createSurface.pixelFormat = GFX_PIXEL_FORMAT_XRGB_8888;
	createSurface.surfaceId = client->surfaceId;
	surfaceToOutput.outputOriginX = 0;
	surfaceToOutput.outputOriginY = 0;
	surfaceToOutput.surfaceId = client->surfaceId;
	surfaceToOutput.reserved = 0;
	IFCALLRET(context->CreateSurface, error, context, &createSurface);

	if (error)
	{
		WLog_ERR(TAG, "CreateSurface failed with error %" PRIu32 "", error);
		return FALSE;
	}

	IFCALLRET(context->MapSurfaceToOutput, error, context, &surfaceToOutput);

	if (error)
	{
		WLog_ERR(TAG, "MapSurfaceToOutput failed with error %" PRIu32 "", error);
		return FALSE;
	}

	return TRUE;
}

WINPR_ATTR_NODISCARD
static inline BOOL shadow_client_rdpgfx_release_surface(rdpShadowClient* client)
{
	UINT error = CHANNEL_RC_OK;
	RDPGFX_DELETE_SURFACE_PDU pdu;
	RdpgfxServerContext* context = nullptr;

	WINPR_ASSERT(client);

	context = client->rdpgfx;
	WINPR_ASSERT(context);

	pdu.surfaceId = client->surfaceId++;
	IFCALLRET(context->DeleteSurface, error, context, &pdu);

	if (error)
	{
		WLog_ERR(TAG, "DeleteSurface failed with error %" PRIu32 "", error);
		return FALSE;
	}

	return TRUE;
}

WINPR_ATTR_NODISCARD
static inline BOOL shadow_client_rdpgfx_reset_graphic(rdpShadowClient* client)
{
	UINT error = CHANNEL_RC_OK;
	RDPGFX_RESET_GRAPHICS_PDU pdu = WINPR_C_ARRAY_INIT;
	RdpgfxServerContext* context = nullptr;
	rdpSettings* settings = nullptr;

	WINPR_ASSERT(client);
	WINPR_ASSERT(client->rdpgfx);

	context = client->rdpgfx;
	WINPR_ASSERT(context);

	settings = client->context.settings;
	WINPR_ASSERT(settings);

	if (!shadow_monitor_layout_apply(
	        client->server->settings, freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth),
	        freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight), settings))
		return FALSE;

	/* Use the same normalized layout as the Monitor Layout PDU. The raw
	 * subsystem coordinates are physical desktop coordinates and can be negative;
	 * settings->MonitorDefArray has the primary monitor at the origin. */
	const UINT32 count = freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount);
	if ((count == 0) || (count > 16))
		return FALSE;

	MONITOR_DEF monitors[16] = WINPR_C_ARRAY_INIT;
	for (UINT32 index = 0; index < count; index++)
	{
		const rdpMonitor* monitor =
		    freerdp_settings_get_pointer_array(settings, FreeRDP_MonitorDefArray, index);
		if (!monitor || (monitor->width < 1) || (monitor->height < 1))
			return FALSE;

		const INT64 right = (INT64)monitor->x + monitor->width - 1;
		const INT64 bottom = (INT64)monitor->y + monitor->height - 1;
		if ((right > INT32_MAX) || (bottom > INT32_MAX))
			return FALSE;

		monitors[index].left = monitor->x;
		monitors[index].top = monitor->y;
		monitors[index].right = (INT32)right;
		monitors[index].bottom = (INT32)bottom;
		monitors[index].flags = monitor->is_primary ? MONITOR_PRIMARY : 0;
	}

	pdu.width = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
	pdu.height = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
	pdu.monitorCount = count;
	pdu.monitorDefArray = monitors;
	IFCALLRET(context->ResetGraphics, error, context, &pdu);

	if (error)
	{
		WLog_ERR(TAG, "ResetGraphics failed with error %" PRIu32 "", error);
		return FALSE;
	}

	client->first_frame = TRUE;
	return TRUE;
}

static inline void shadow_client_free_queued_message(void* obj)
{
	wMessage* message = (wMessage*)obj;

	WINPR_ASSERT(message);
	if (message->Free)
	{
		message->Free(message);
		message->Free = nullptr;
	}
}

static void shadow_client_context_free(freerdp_peer* peer, rdpContext* context)
{
	rdpShadowClient* client = (rdpShadowClient*)context;
	rdpShadowServer* server = nullptr;

	WINPR_UNUSED(peer);
	if (!client)
		return;

	server = client->server;
	if (server && server->clients)
		ArrayList_Remove(server->clients, (void*)client);

	free(client->dynamicUser);
	free(client->dynamicDomain);
	shadow_client_autodetect_uninit(client);
	shadow_encoder_free(client->encoder);

	/* Clear queued messages and free resource */
	MessageQueue_Free(client->MsgQueue);
	MessageQueue_Free(client->SoundQueue);
	WTSCloseServer(client->vcm);
	region16_uninit(&(client->invalidRegion));
	DeleteCriticalSection(&(client->vcmLock));
	DeleteCriticalSection(&(client->lock));

	client->MsgQueue = nullptr;
	client->SoundQueue = nullptr;
	client->encoder = nullptr;
	client->vcm = nullptr;
}

WINPR_ATTR_NODISCARD
static BOOL shadow_client_context_new(freerdp_peer* peer, rdpContext* context)
{
	BOOL NSCodec = 0;
	const char bind_address[] = "bind-address,";
	rdpShadowClient* client = (rdpShadowClient*)context;
	rdpSettings* settings = nullptr;
	const rdpSettings* srvSettings = nullptr;
	rdpShadowServer* server = nullptr;
	const wObject cb = { nullptr, nullptr, nullptr, shadow_client_free_queued_message, nullptr };

	WINPR_ASSERT(client);
	WINPR_ASSERT(peer);
	WINPR_ASSERT(peer->context);

	server = (rdpShadowServer*)peer->ContextExtra;
	WINPR_ASSERT(server);

	srvSettings = server->settings;
	WINPR_ASSERT(srvSettings);

	client->surfaceId = 1;
	client->server = server;
	client->subsystem = server->subsystem;
	WINPR_ASSERT(client->subsystem);

	settings = peer->context->settings;
	WINPR_ASSERT(settings);

	if (!freerdp_settings_set_uint32(settings, FreeRDP_ColorDepth,
	                                 freerdp_settings_get_uint32(srvSettings, FreeRDP_ColorDepth)))
		return FALSE;
#if defined(WITH_RDPEUDP_SERVER)
	if (!freerdp_settings_set_uint32(
	        settings, FreeRDP_MultitransportFlags,
	        freerdp_settings_get_uint32(srvSettings, FreeRDP_MultitransportFlags)))
		return FALSE;
#endif
	NSCodec = freerdp_settings_get_bool(srvSettings, FreeRDP_NSCodec);
	if (!freerdp_settings_set_bool(settings, FreeRDP_NSCodec, NSCodec))
		return FALSE;
	if (!freerdp_settings_set_bool(settings, FreeRDP_RemoteFxCodec,
	                               freerdp_settings_get_bool(srvSettings, FreeRDP_RemoteFxCodec)))
		return FALSE;
	if (!freerdp_settings_set_uint32(
	        settings, FreeRDP_RemoteFxRlgrMode,
	        freerdp_settings_get_uint32(srvSettings, FreeRDP_RemoteFxRlgrMode)))
		return FALSE;
	if (!freerdp_settings_set_bool(settings, FreeRDP_WaitForOutputBufferFlush, FALSE))
		return FALSE;
	if (!freerdp_settings_set_bool(settings, FreeRDP_BitmapCacheV3Enabled, TRUE))
		return FALSE;
	if (!freerdp_settings_set_bool(settings, FreeRDP_FrameMarkerCommandEnabled, TRUE))
		return FALSE;
	if (!freerdp_settings_set_bool(settings, FreeRDP_SurfaceFrameMarkerEnabled, TRUE))
		return FALSE;
	if (!freerdp_settings_set_bool(
	        settings, FreeRDP_SupportGraphicsPipeline,
	        freerdp_settings_get_bool(srvSettings, FreeRDP_SupportGraphicsPipeline)))
		return FALSE;
	if (!freerdp_settings_set_bool(settings, FreeRDP_GfxH264,
	                               freerdp_settings_get_bool(srvSettings, FreeRDP_GfxH264)))
		return FALSE;
	if (!freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444,
	                               freerdp_settings_get_bool(srvSettings, FreeRDP_GfxAVC444)) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444v2,
	                               freerdp_settings_get_bool(srvSettings, FreeRDP_GfxAVC444v2)))
		return FALSE;
	if (!freerdp_settings_set_bool(settings, FreeRDP_DrawAllowSkipAlpha, TRUE))
		return FALSE;
	if (!freerdp_settings_set_bool(settings, FreeRDP_DrawAllowColorSubsampling, TRUE))
		return FALSE;
	if (!freerdp_settings_set_bool(settings, FreeRDP_DrawAllowDynamicColorFidelity, TRUE))
		return FALSE;
	if (!freerdp_settings_set_uint32(settings, FreeRDP_CompressionLevel, PACKET_COMPR_TYPE_RDP8))
		return FALSE;

	if (server->ipcSocket && (strncmp(bind_address, server->ipcSocket,
	                                  strnlen(bind_address, sizeof(bind_address))) != 0))
	{
		if (!freerdp_settings_set_bool(settings, FreeRDP_LyncRdpMode, TRUE))
			return FALSE;
		if (!freerdp_settings_set_bool(settings, FreeRDP_CompressionEnabled, FALSE))
			return FALSE;
	}

	client->inLobby = TRUE;
	client->mayView = server->mayView;
	client->mayInteract = server->mayInteract;

	if (!InitializeCriticalSectionAndSpinCount(&(client->lock), 4000))
		goto fail;

	if (!InitializeCriticalSectionAndSpinCount(&(client->vcmLock), 4000))
		goto fail;

	region16_init(&(client->invalidRegion));
	client->vcm = WTSOpenServerA((LPSTR)peer->context);

	if (!client->vcm || client->vcm == INVALID_HANDLE_VALUE)
		goto fail;

	if (!(client->MsgQueue = MessageQueue_New(&cb)))
		goto fail;

	if (!(client->SoundQueue = MessageQueue_New(&cb)))
		goto fail;

	if (!(client->encoder = shadow_encoder_new(client)))
		goto fail;

	if (!shadow_client_autodetect_init(client))
		goto fail;

	if (!ArrayList_Append(server->clients, (void*)client))
		goto fail;

	return TRUE;

fail:
	shadow_client_context_free(peer, context);
	return FALSE;
}

/**
 * Function description
 * Union a rectangle into the client invalid region. client->lock must be held.
 *
 * region16_union_rect copies the whole region on every call, so its cost grows
 * with the number of rectangles already in it. The rectangles come from the
 * peer (Refresh Rect, Suppress Output) and pile up while the peer receives no
 * graphics updates, so limit their number: the invalid region only tells what
 * has to be sent again, replacing a too fragmented one by its extents is safe.
 *
 * @return TRUE on success
 */
WINPR_ATTR_NODISCARD
static BOOL shadow_client_invalidate_rect(rdpShadowClient* client, const RECTANGLE_16* rect)
{
	WINPR_ASSERT(client);

	REGION16* region = &(client->invalidRegion);
	if (!region16_union_rect(region, region, rect))
		return FALSE;

	if (region16_n_rects(region) <= SHADOW_CLIENT_MAX_INVALID_RECTS)
		return TRUE;

	const RECTANGLE_16 extents = *region16_extents(region);
	region16_clear(region);
	return region16_union_rect(region, region, &extents);
}

static inline void shadow_client_mark_invalid(rdpShadowClient* client, UINT32 numRects,
                                              const RECTANGLE_16* rects)
{
	WINPR_ASSERT(client);
	WINPR_ASSERT(rects || (numRects == 0));

	rdpSettings* settings = client->context.settings;
	WINPR_ASSERT(settings);

	EnterCriticalSection(&(client->lock));

	/* Mark client invalid region. No rectangle means full screen */
	if (numRects > 0)
	{
		for (UINT32 index = 0; index < numRects; index++)
		{
			if (!shadow_client_invalidate_rect(client, &rects[index]))
				goto fail;
		}
	}
	else
	{
		RECTANGLE_16 screenRegion = WINPR_C_ARRAY_INIT;
		WINPR_ASSERT(freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth) <= UINT16_MAX);
		WINPR_ASSERT(freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight) <= UINT16_MAX);
		screenRegion.right = (UINT16)freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
		screenRegion.bottom = (UINT16)freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
		if (!shadow_client_invalidate_rect(client, &screenRegion))
			goto fail;
	}
fail:
	LeaveCriticalSection(&(client->lock));
}

/**
 * Function description
 * Recalculate client desktop size and update to rdpSettings
 *
 * @return TRUE if width/height changed.
 */
WINPR_ATTR_NODISCARD
static inline BOOL shadow_client_recalc_desktop_size(rdpShadowClient* client)
{
	INT32 width = 0;
	INT32 height = 0;
	rdpShadowServer* server = nullptr;
	rdpSettings* settings = nullptr;
	RECTANGLE_16 viewport = WINPR_C_ARRAY_INIT;

	WINPR_ASSERT(client);
	server = client->server;
	settings = client->context.settings;

	WINPR_ASSERT(server);
	WINPR_ASSERT(server->surface);
	WINPR_ASSERT(settings);

	UINT32 outWidth = 0, outHeight = 0;
	shadow_fit_size(client, server->surface, &outWidth, &outHeight);
	viewport.right = WINPR_ASSERTING_INT_CAST(UINT16, outWidth);
	viewport.bottom = WINPR_ASSERTING_INT_CAST(UINT16, outHeight);

	if (server->shareSubRect)
	{
		if (!rectangles_intersection(&viewport, &(server->subRect), &viewport))
			return FALSE;
	}

	width = viewport.right - viewport.left;
	height = viewport.bottom - viewport.top;

	WINPR_ASSERT(width >= 0);
	WINPR_ASSERT(width <= UINT16_MAX);
	WINPR_ASSERT(height >= 0);
	WINPR_ASSERT(height <= UINT16_MAX);
	return (freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth) != (UINT32)width ||
	        freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight) != (UINT32)height);
}

WINPR_ATTR_NODISCARD
static BOOL shadow_client_capabilities(freerdp_peer* peer)
{
	rdpShadowSubsystem* subsystem = nullptr;
	rdpShadowClient* client = nullptr;
	BOOL ret = TRUE;

	WINPR_ASSERT(peer);

	client = (rdpShadowClient*)peer->context;
	WINPR_ASSERT(client);
	WINPR_ASSERT(client->server);

	subsystem = client->server->subsystem;
	WINPR_ASSERT(subsystem);

	shadow_dynamic_capture(client);
	IFCALLRET(subsystem->ClientCapabilities, ret, subsystem, client);

	if (!ret)
		WLog_WARN(TAG, "subsystem->ClientCapabilities failed");

	return ret;
}

static void shadow_reset_desktop_resize(rdpShadowClient* client)
{
	WINPR_ASSERT(client);
	client->resizeRequested = FALSE;
}

/* shadow_client_drain_channels sends nothing while the channels are held. Under the drain's lock:
 * once this returns, no drain of another thread is still on its way. */
static void shadow_client_hold_channels(rdpShadowClient* client, BOOL hold)
{
	WINPR_ASSERT(client);
	EnterCriticalSection(&client->vcmLock);
	client->channelsHeld = hold;
	LeaveCriticalSection(&client->vcmLock);
}

WINPR_ATTR_NODISCARD
static BOOL shadow_send_desktop_resize(rdpShadowClient* client)
{
	BOOL rc = 0;
	rdpUpdate* update = nullptr;
	rdpSettings* settings = nullptr;
	const freerdp_peer* peer = nullptr;

	WINPR_ASSERT(client);

	settings = client->context.settings;
	peer = client->context.peer;
	WINPR_ASSERT(peer);
	WINPR_ASSERT(client->server);
	WINPR_ASSERT(client->server->surface);

	UINT32 resizeWidth = 0, resizeHeight = 0;
	shadow_fit_size(client, client->server->surface, &resizeWidth, &resizeHeight);

	if (client->resizeRequested)
	{
		if ((resizeWidth == client->resizeWidth) && (resizeHeight == client->resizeHeight))
		{
			const UINT32 w = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
			const UINT32 h = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
			WLog_WARN(TAG,
			          "detected previous resize request for resolution %" PRIu32 "x%" PRIu32
			          ", still have %" PRIu32 "x%" PRIu32 ", disconnecting peer",
			          resizeWidth, resizeHeight, w, h);
			return FALSE;
		}
	}

	update = client->context.update;
	WINPR_ASSERT(update);
	WINPR_ASSERT(update->DesktopResize);

	// Update peer resolution, required so that during disconnect/reconnect the correct resolution
	// is sent to the client.
	if (!freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, resizeWidth))
		return FALSE;
	if (!freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, resizeHeight))
		return FALSE;
	/* Between the Deactivate All and the Demand Active a FreeRDP client ends the connection on
	 * channel data ("unexpected MCS channel id"). The sound thread sends on its own, so the
	 * channel data is held until shadow_client_activate. */
	shadow_client_hold_channels(client, TRUE);
	rc = update->DesktopResize(update->context);
	WLog_INFO(TAG, "Client %s resize requested (%" PRIu32 "x%" PRIu32 "@%" PRIu32 ")",
	          peer->hostname, resizeWidth, resizeHeight,
	          freerdp_settings_get_uint32(settings, FreeRDP_ColorDepth));
	client->resizeRequested = TRUE;
	client->resizeWidth = resizeWidth;
	client->resizeHeight = resizeHeight;

	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL shadow_client_adjust_monitors(freerdp_peer* peer)
{
	WINPR_ASSERT(peer);

	rdpShadowClient* client = (rdpShadowClient*)peer->context;
	WINPR_ASSERT(client);
	WINPR_ASSERT(client->server);
	WINPR_ASSERT(client->server->surface);

	shadow_dynamic_capture(client);
	if (client->dynamicPeer && !client->dynamicPrepared)
		return TRUE;
	const rdpShadowSurface* surface = client->server->surface;
	UINT32 width = 0, height = 0;
	shadow_fit_size(client, surface, &width, &height);
	return shadow_monitor_layout_apply(client->server->settings, width, height,
	                                   client->context.settings);
}

WINPR_ATTR_NODISCARD
static BOOL shadow_client_post_connect(freerdp_peer* peer)
{
	int authStatus = 0;
	rdpSettings* settings = nullptr;
	rdpShadowClient* client = nullptr;
	rdpShadowServer* server = nullptr;
	rdpShadowSubsystem* subsystem = nullptr;

	WINPR_ASSERT(peer);

	client = (rdpShadowClient*)peer->context;
	WINPR_ASSERT(client);

	settings = peer->context->settings;
	WINPR_ASSERT(settings);

	server = client->server;
	WINPR_ASSERT(server);

	subsystem = server->subsystem;
	WINPR_ASSERT(subsystem);

	if (freerdp_settings_get_uint32(settings, FreeRDP_ColorDepth) == 24)
	{
		if (!freerdp_settings_set_uint32(settings, FreeRDP_ColorDepth, 16)) /* disable 24bpp */
			return FALSE;
	}

	const UINT32 MultifragMaxRequestSize =
	    freerdp_settings_get_uint32(settings, FreeRDP_MultifragMaxRequestSize);
	if (MultifragMaxRequestSize < 0x3F0000)
	{
		BOOL rc = freerdp_settings_set_bool(
		    settings, FreeRDP_NSCodec,
		    FALSE); /* NSCodec compressor does not support fragmentation yet */
		if (!rc)
			return FALSE;
	}

	WLog_INFO(TAG, "Client from %s is activated (%" PRIu32 "x%" PRIu32 "@%" PRIu32 ")",
	          peer->hostname, freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth),
	          freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight),
	          freerdp_settings_get_uint32(settings, FreeRDP_ColorDepth));

	/* Some clients keep sending absolute input in their initial coordinates
	 * after DesktopResize. Scope this workaround to a matching client size. */
	const char* grid = getenv("FREERDP_SHADOW_INPUT");
	if (grid && !server->shareSubRect && !client->dynamicPeer)
	{
		const UINT32 width = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
		const UINT32 height = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
		char size[32] = { 0 };
		snprintf(size, sizeof(size), "%" PRIu32 "x%" PRIu32, width, height);
		if (width > 1 && height > 1 && width <= UINT16_MAX && height <= UINT16_MAX &&
		    (strcmp(grid, size) == 0 || strcmp(grid, "client") == 0))
		{
			client->encoder->inputWidth = width;
			client->encoder->inputHeight = height;
			WLog_INFO(TAG, "Mapping absolute input from %s to the shared surface", size);
		}
	}
	shadow_client_mark_invalid(client, 0, nullptr);
	authStatus = -1;

	const char* Username = freerdp_settings_get_string(settings, FreeRDP_Username);
	const char* Domain = freerdp_settings_get_string(settings, FreeRDP_Domain);
	const char* Password = freerdp_settings_get_string(settings, FreeRDP_Password);

	if (Username && Password)
	{
		if (!freerdp_settings_set_bool(settings, FreeRDP_AutoLogonEnabled, TRUE))
			return FALSE;
	}

	if (server->authentication && !(freerdp_settings_get_bool(settings, FreeRDP_NlaSecurity) ||
	                                freerdp_settings_get_bool(settings, FreeRDP_ExtSecurity)))
	{
		if (subsystem->Authenticate)
		{
			authStatus = subsystem->Authenticate(subsystem, client, Username, Domain, Password);
		}

		if (authStatus < 0)
		{
			WLog_ERR(TAG, "client authentication failure: %d", authStatus);
			/* Say why before the connection goes, or the client takes it for a network
			 * failure and keeps reconnecting with the same wrong password. */
			freerdp_set_error_info(peer->context->rdp, ERRINFO_SERVER_INSUFFICIENT_PRIVILEGES);
			WINPR_ASSERT(peer->Close);
			if (!peer->Close(peer))
				WLog_WARN(TAG, "failed to send the disconnect sequence to the client");
			return FALSE;
		}
	}

	/* A failed NLA handshake must never touch the desktop. */
	if (client->dynamicPeer &&
	    (!peer->authenticated || !(freerdp_settings_get_bool(settings, FreeRDP_NlaSecurity) ||
	                               freerdp_settings_get_bool(settings, FreeRDP_ExtSecurity))))
		return FALSE;
	if (!shadow_dynamic_connect(client))
		return FALSE;
	/* Not before the authentication check: the channels start threads and queue PDUs */
	if (shadow_client_channels_post_connect(client) != CHANNEL_RC_OK)
		return FALSE;

	if (subsystem->ClientConnect)
	{
		return subsystem->ClientConnect(subsystem, client);
	}

	return TRUE;
}

/* Convert rects in sub rect coordinate to client/surface coordinate */
static inline void shadow_client_convert_rects(rdpShadowClient* client, RECTANGLE_16* dst,
                                               const RECTANGLE_16* src, UINT32 numRects)
{
	WINPR_ASSERT(client);
	WINPR_ASSERT(client->server);
	WINPR_ASSERT(dst);
	WINPR_ASSERT(src || (numRects == 0));

	if (client->server->shareSubRect)
	{
		UINT16 offsetX = client->server->subRect.left;
		UINT16 offsetY = client->server->subRect.top;

		for (UINT32 i = 0; i < numRects; i++)
		{
			const RECTANGLE_16* s = &src[i];
			RECTANGLE_16* d = &dst[i];

			d->left = s->left + offsetX;
			d->right = s->right + offsetX;
			d->top = s->top + offsetY;
			d->bottom = s->bottom + offsetY;
		}
	}
	else
	{
		if (src != dst)
		{
			CopyMemory(dst, src, numRects * sizeof(RECTANGLE_16));
		}
	}
}

WINPR_ATTR_NODISCARD
BOOL shadow_client_refresh_request(rdpShadowClient* client)
{
	wMessage message = WINPR_C_ARRAY_INIT;
	wMessagePipe* MsgPipe = nullptr;

	WINPR_ASSERT(client);
	WINPR_ASSERT(client->subsystem);

	MsgPipe = client->subsystem->MsgPipe;
	WINPR_ASSERT(MsgPipe);

	message.id = SHADOW_MSG_IN_REFRESH_REQUEST_ID;
	message.wParam = nullptr;
	message.lParam = nullptr;
	message.context = (void*)client;
	message.Free = nullptr;
	return MessageQueue_Dispatch(MsgPipe->In, &message);
}

#if defined(WITH_RDPEUDP_SERVER)
/* UDP tunnel is unblocked. Skipped updates are sent with the next frame, but since
 * static screens don't produce frames, we request a refresh. */
static void shadow_client_udp_write_unblocked(void* custom)
{
	rdpShadowClient* client = custom;
	WINPR_ASSERT(client);
	if (!shadow_client_refresh_request(client))
		WLog_WARN(TAG, "unable to request a frame after the UDP tunnel regained capacity");
}
#endif

WINPR_ATTR_NODISCARD
static BOOL shadow_client_refresh_rect(rdpContext* context, BYTE count, const RECTANGLE_16* areas)
{
	rdpShadowClient* client = (rdpShadowClient*)context;
	RECTANGLE_16* rects = nullptr;

	client->encoder->perf.forceRefresh = TRUE;
	/* It is invalid if we have area count but no actual area */
	if (count && !areas)
		return FALSE;

	if (count)
	{
		rects = (RECTANGLE_16*)calloc(count, sizeof(RECTANGLE_16));

		if (!rects)
		{
			return FALSE;
		}

		shadow_client_convert_rects(client, rects, areas, count);
		shadow_client_mark_invalid(client, count, rects);
		free(rects);
	}
	else
	{
		shadow_client_mark_invalid(client, 0, nullptr);
	}

	return shadow_client_refresh_request(client);
}

WINPR_ATTR_NODISCARD
static BOOL shadow_client_suppress_output(rdpContext* context, BYTE allow, const RECTANGLE_16* area)
{
	rdpShadowClient* client = (rdpShadowClient*)context;
	RECTANGLE_16 region;

	WINPR_ASSERT(client);

	/* The pen worker tests this flag while publishing a capture hint. */
	EnterCriticalSection(&client->lock);
	client->suppressOutput = !allow;
	LeaveCriticalSection(&client->lock);
	if (!allow)
		shadow_pen_reset(client);
	const char* trace = getenv("FREERDP_SHADOW_ROTATION_TRACE");
	if (client->dynamicPeer && trace && strcmp(trace, "1") == 0)
		WLog_INFO(TAG, "Dynamic output %s", allow ? "resumed" : "suspended");

	if (allow)
	{
		client->encoder->perf.forceRefresh = TRUE;
		if (area)
		{
			shadow_client_convert_rects(client, &region, area, 1);
			shadow_client_mark_invalid(client, 1, &region);
		}
		else
		{
			shadow_client_mark_invalid(client, 0, nullptr);
		}
	}

	return shadow_client_refresh_request(client);
}

WINPR_ATTR_NODISCARD
static BOOL shadow_client_activate(freerdp_peer* peer)
{
	WINPR_ASSERT(peer);

	rdpShadowClient* client = (rdpShadowClient*)peer->context;
	WINPR_ASSERT(client);

	/* Resize client if necessary */
	if (shadow_client_recalc_desktop_size(client))
		return shadow_send_desktop_resize(client);

	shadow_reset_desktop_resize(client);
	shadow_client_hold_channels(client, FALSE);
	client->activated = TRUE;
	client->inLobby = !(client->mayView);

	if (shadow_encoder_reset(client->encoder) < 0)
	{
		WLog_ERR(TAG, "Failed to reset encoder");
		return FALSE;
	}

	/* Update full screen in next update */
	return shadow_client_refresh_rect(&client->context, 0, nullptr);
}

WINPR_ATTR_NODISCARD
static BOOL shadow_client_logon(freerdp_peer* peer, const SEC_WINNT_AUTH_IDENTITY* identity,
                                BOOL automatic)
{
	BOOL rc = FALSE;
	char* user = nullptr;
	char* domain = nullptr;
	char* password = nullptr;
	rdpSettings* settings = nullptr;

	WINPR_ASSERT(peer);
	WINPR_ASSERT(identity);

	WINPR_ASSERT(peer->context);

	settings = peer->context->settings;
	WINPR_ASSERT(settings);

	if (identity->Flags & SEC_WINNT_AUTH_IDENTITY_UNICODE)
	{
		if (identity->User)
			user = ConvertWCharNToUtf8Alloc(identity->User, identity->UserLength, nullptr);

		if (identity->Domain)
			domain = ConvertWCharNToUtf8Alloc(identity->Domain, identity->DomainLength, nullptr);

		if (identity->Password)
			password =
			    ConvertWCharNToUtf8Alloc(identity->Password, identity->PasswordLength, nullptr);
	}
	else
	{
		if (identity->User)
			user = _strdup((char*)identity->User);

		if (identity->Domain)
			domain = _strdup((char*)identity->Domain);

		if (identity->Password)
			password = _strdup((char*)identity->Password);
	}

	if ((identity->User && !user) || (identity->Domain && !domain) ||
	    (identity->Password && !password))
		goto fail;

	if (user)
	{
		if (!freerdp_settings_set_string(settings, FreeRDP_Username, user))
			goto fail;
	}

	if (domain)
	{
		if (!freerdp_settings_set_string(settings, FreeRDP_Domain, domain))
			goto fail;
	}
	if (password)
	{
		if (!freerdp_settings_set_string(settings, FreeRDP_Password, password))
			goto fail;
	}
	/* SEC_INFO_PKT may replace the settings later. Retain only the identity
	 * established by NLA for reconnects, never its credentials. */
	rdpShadowClient* client = (rdpShadowClient*)peer->context;
	if (client->dynamicPeer)
	{
		if (!automatic)
			goto fail;
		client->dynamicUser = user;
		client->dynamicDomain = domain;
		user = domain = nullptr;
	}
	rc = TRUE;
fail:
	free(user);
	free(domain);
	free(password);
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL shadow_client_surface_frame_acknowledge(rdpContext* context, UINT32 frameId)
{
	rdpShadowClient* client = (rdpShadowClient*)context;
	shadow_performance_ack(client->encoder, frameId, QUEUE_DEPTH_UNAVAILABLE);
	return TRUE;
}

WINPR_ATTR_NODISCARD
static UINT
shadow_client_rdpgfx_frame_acknowledge(RdpgfxServerContext* context,
                                       const RDPGFX_FRAME_ACKNOWLEDGE_PDU* frameAcknowledge)
{
	rdpShadowClient* client = nullptr;

	WINPR_ASSERT(context);
	WINPR_ASSERT(frameAcknowledge);

	client = (rdpShadowClient*)context->custom;
	shadow_performance_ack(client->encoder, frameAcknowledge->frameId,
	                       frameAcknowledge->queueDepth);
	return CHANNEL_RC_OK;
}

WINPR_ATTR_NODISCARD
static BOOL shadow_are_caps_filtered(const rdpSettings* settings, UINT32 caps)
{
	const UINT32 capList[] = {
#if defined(WITH_GFX_AV1)
		RDPGFX_CAPVERSION_FRDP_1,
#endif
#if defined(WITH_GFX_AV2)
		RDPGFX_CAPVERSION_FRDP_2,
#endif
		RDPGFX_CAPVERSION_8,
		RDPGFX_CAPVERSION_81,
		RDPGFX_CAPVERSION_10,
		RDPGFX_CAPVERSION_101,
		RDPGFX_CAPVERSION_102,
		RDPGFX_CAPVERSION_103,
		RDPGFX_CAPVERSION_104,
		RDPGFX_CAPVERSION_105,
		RDPGFX_CAPVERSION_106,
		RDPGFX_CAPVERSION_106_ERR,
		RDPGFX_CAPVERSION_107
#if defined(WITH_GFX_AZURE)
		,
		RDPGFX_CAPVERSION_111,
		RDPGFX_CAPVERSION_112,
		RDPGFX_CAPVERSION_113,
		RDPGFX_CAPVERSION_115
#endif
	};

	WINPR_ASSERT(settings);
	const UINT32 filter = freerdp_settings_get_uint32(settings, FreeRDP_GfxCapsFilter);

	for (UINT32 x = 0; x < ARRAYSIZE(capList); x++)
	{
		if (caps == capList[x])
			return (filter & (1u << x)) != 0;
	}

	return TRUE;
}

WINPR_ATTR_NODISCARD
static UINT shadow_client_send_caps_confirm(RdpgfxServerContext* context, rdpShadowClient* client,
                                            const RDPGFX_CAPS_CONFIRM_PDU* pdu)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(client);
	WINPR_ASSERT(pdu);

	WINPR_ASSERT(context->CapsConfirm);
	UINT rc = context->CapsConfirm(context, pdu);
	client->areGfxCapsReady = (rc == CHANNEL_RC_OK);
	client->confirmedCaps = *pdu->capsSet;

	char buffer[128] = WINPR_C_ARRAY_INIT;
	WLog_INFO(TAG, "selected GFX caps %s [0x%08" PRIx32 "] flags=%s",
	          rdpgfx_caps_version_str(pdu->capsSet->version), pdu->capsSet->version,
	          rdpgfx_caps_flags_str(pdu->capsSet->flags, buffer, sizeof(buffer)));

	const rdpSettings* clientSettings = client->context.settings;
	const BOOL avc =
	    shadow_avc420_enabled(client) && freerdp_settings_get_bool(clientSettings, FreeRDP_GfxH264);
	ShadowPerformance* perf = &client->encoder->perf;
	if (!perf->negotiated)
		perf->negotiated = avc ? "AVC" : "tiles";
	WLog_INFO(TAG, "Video preference %s, negotiated %s%s%s",
	          perf->requested ? perf->requested : "off", perf->negotiated,
	          perf->fallback && *perf->fallback ? ", " : "", perf->fallback ? perf->fallback : "");
	WLog_INFO(TAG, "Selected %s flags 0x%08" PRIx32 ", AVC %s",
	          rdpgfx_caps_version_str(client->confirmedCaps.version), client->confirmedCaps.flags,
	          avc ? "enabled" : "disabled");

	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL shadow_client_caps_test_version(RdpgfxServerContext* context, rdpShadowClient* client,
                                            BOOL h264, const RDPGFX_CAPSET* capsSets,
                                            UINT32 capsSetCount, UINT32 capsVersion, UINT* rc)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(client);
	WINPR_ASSERT(capsSets || (capsSetCount == 0));
	WINPR_ASSERT(rc);

	WINPR_ASSERT(context->rdpcontext);
	const rdpSettings* srvSettings = client->server->settings;
	WINPR_ASSERT(srvSettings);

	rdpSettings* clientSettings = client->context.settings;
	WINPR_ASSERT(clientSettings);

	if (shadow_are_caps_filtered(srvSettings, capsVersion))
		return FALSE;

	for (UINT32 index = 0; index < capsSetCount; index++)
	{
		const RDPGFX_CAPSET* currentCaps = &capsSets[index];

		WLog_DBG(TAG, "testing  %s vs %s[0x%08" PRIx32 "]",
		         rdpgfx_caps_version_str(currentCaps->version),
		         rdpgfx_caps_version_str(capsVersion), capsVersion);
		if (currentCaps->version == capsVersion)
		{
			if (currentCaps->length < 4 ||
			    (h264 && capsVersion != RDPGFX_CAPVERSION_101 &&
			     (currentCaps->flags & RDPGFX_CAPS_FLAG_AVC_DISABLED)))
				continue;
#if defined(WITH_GFX_AZURE)
			if (client->encoder->perf.preferredCaps == capsVersion &&
			    capsVersion >= RDPGFX_CAPVERSION_112 &&
			    (currentCaps->length < 4 || !(currentCaps->flags & RDPGFX_CAPS_FLAG_HEVC_ENABLE)))
				continue;
#endif
#if defined(WITH_GFX_AV1)
			if (capsVersion == RDPGFX_CAPVERSION_FRDP_1 &&
			    (currentCaps->length < 4 || client->encoder->perf.preferredCaps != capsVersion))
				continue;
#endif
			RDPGFX_CAPSET caps = *currentCaps;
			RDPGFX_CAPS_CONFIRM_PDU pdu = WINPR_C_ARRAY_INIT;
			pdu.capsSet = &caps;

			if (capsVersion == RDPGFX_CAPVERSION_101)
			{
				/* 10.1's 16-byte payload is reserved and implies AVC support. */
				if (!h264 || caps.length != 16)
					continue;
				caps.flags = 0;
			}
			const BOOL experiment = client->encoder->perf.preferredCaps == capsVersion;
			if (experiment)
				pdu.capsSet->flags |= RDPGFX_CAPS_FLAG_AVC_DISABLED;
			const UINT32 flags = pdu.capsSet->flags;

			if (!freerdp_settings_set_bool(clientSettings, FreeRDP_GfxSmallCache,
			                               (flags & RDPGFX_CAPS_FLAG_SMALL_CACHE) != 0))
				return FALSE;

			BOOL avc420 = !(flags & RDPGFX_CAPS_FLAG_AVC_DISABLED);
			BOOL avc444 = !(flags & RDPGFX_CAPS_FLAG_AVC_DISABLED);
			BOOL avc444v2 = avc444 && capsVersion >= RDPGFX_CAPVERSION_103;
			if (!freerdp_settings_get_bool(srvSettings, FreeRDP_GfxAVC444v2) || !h264)
				avc444v2 = FALSE;
			if (!freerdp_settings_set_bool(clientSettings, FreeRDP_GfxAVC444v2, avc444v2))
				return FALSE;
			if (!freerdp_settings_get_bool(srvSettings, FreeRDP_GfxAVC444) || !h264)
				avc444 = FALSE;
			if (!freerdp_settings_set_bool(clientSettings, FreeRDP_GfxAVC444, avc444))
				return FALSE;
			if (!freerdp_settings_get_bool(srvSettings, FreeRDP_GfxH264) || !h264)
				avc420 = FALSE;
			if (!freerdp_settings_set_bool(clientSettings, FreeRDP_GfxH264, avc420))
				return FALSE;
			if (!avc444v2 && !avc444 && !avc420)
				pdu.capsSet->flags |= RDPGFX_CAPS_FLAG_AVC_DISABLED;

			const BOOL progressive = freerdp_settings_get_bool(srvSettings, FreeRDP_GfxProgressive);
			if (!freerdp_settings_set_bool(clientSettings, FreeRDP_GfxProgressive, progressive))
				return FALSE;
			const BOOL progressivev2 =
			    freerdp_settings_get_bool(srvSettings, FreeRDP_GfxProgressiveV2);
			if (!freerdp_settings_set_bool(clientSettings, FreeRDP_GfxProgressiveV2, progressivev2))
				return FALSE;

			const BOOL rfx = freerdp_settings_get_bool(srvSettings, FreeRDP_RemoteFxCodec);
			if (!freerdp_settings_set_bool(clientSettings, FreeRDP_RemoteFxCodec, rfx))
				return FALSE;

			const BOOL planar = freerdp_settings_get_bool(srvSettings, FreeRDP_GfxPlanar);
			if (!freerdp_settings_set_bool(clientSettings, FreeRDP_GfxPlanar, planar))
				return FALSE;
#if defined(WITH_GFX_AV1)
			const BOOL av1 = experiment && capsVersion == RDPGFX_CAPVERSION_FRDP_1;
			if (!freerdp_settings_set_bool(clientSettings, FreeRDP_GfxCodecAV1, av1) ||
			    !freerdp_settings_set_uint32(clientSettings, FreeRDP_GfxCodecAV1Profile, 0))
				return FALSE;
#endif
#if defined(WITH_GFX_AV2)
			const BOOL av2 = freerdp_settings_get_bool(srvSettings, FreeRDP_GfxCodecAV2);
			if (!freerdp_settings_set_bool(clientSettings, FreeRDP_GfxCodecAV2, av2))
				return FALSE;
			const UINT32 av2Profile =
			    freerdp_settings_get_uint32(srvSettings, FreeRDP_GfxCodecAV2Profile);
			if (!freerdp_settings_set_uint32(clientSettings, FreeRDP_GfxCodecAV2Profile,
			                                 av2Profile))
				return FALSE;
#endif
#if defined(WITH_GFX_AZURE)
			const BOOL hevc = experiment && capsVersion >= RDPGFX_CAPVERSION_112 &&
			                  (flags & RDPGFX_CAPS_FLAG_HEVC_ENABLE);
			if (!freerdp_settings_set_bool(clientSettings, FreeRDP_GfxCodecHEVC, hevc) ||
			    !freerdp_settings_set_bool(clientSettings, FreeRDP_GfxCodecHEVC444, FALSE))
				return FALSE;
			pdu.capsSet->flags &= ~(RDPGFX_CAPS_FLAG_HEVC_I444 | RDPGFX_CAPS_FLAG_AVCMM_ENABLE);
			if (!hevc)
				pdu.capsSet->flags &= ~RDPGFX_CAPS_FLAG_HEVC_ENABLE;
#endif
#if defined(WITH_GFX_AV1)
			if (currentCaps->version == RDPGFX_CAPVERSION_FRDP_1)
			{
				if (!av1)
					continue;
				pdu.capsSet->flags &= ~RDPGFX_CAPS_FLAG_AV1_I444_SUPPORTED;
				pdu.capsSet->flags |= RDPGFX_CAPS_FLAG_AV1_I444_DISABLED;
			}
#endif
#if defined(WITH_GFX_AV2)
			if (currentCaps->version == RDPGFX_CAPVERSION_FRDP_2)
			{
				if (!av2)
					return FALSE;

				pdu.capsSet->flags &=
				    ~(RDPGFX_CAPS_FLAG_AV1_I444_SUPPORTED | RDPGFX_CAPS_FLAG_AV1_I444_DISABLED);

				if ((currentCaps->flags & RDPGFX_CAPS_FLAG_AV1_I444_SUPPORTED) != 0)
				{
					if (av2Profile == 0)
						return FALSE;
				}

				if ((av2Profile == 0) ||
				    ((currentCaps->flags & RDPGFX_CAPS_FLAG_AV1_I444_SUPPORTED) == 0))
					pdu.capsSet->flags |= RDPGFX_CAPS_FLAG_AV1_I444_DISABLED;
				if ((currentCaps->flags & RDPGFX_CAPS_FLAG_AV1_I444_DISABLED) != 0)
					pdu.capsSet->flags |= RDPGFX_CAPS_FLAG_AV1_I444_DISABLED;
			}
#endif
			*rc = shadow_client_send_caps_confirm(context, client, &pdu);
			return TRUE;
		}
	}

	return FALSE;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT shadow_client_rdpgfx_caps_advertise(RdpgfxServerContext* context,
                                                const RDPGFX_CAPS_ADVERTISE_PDU* capsAdvertise)
{
	UINT rc = ERROR_INTERNAL_ERROR;

	UINT32 flags = 0;

	WINPR_ASSERT(context);
	WINPR_ASSERT(capsAdvertise);

	rdpShadowClient* client = (rdpShadowClient*)context->custom;
	WINPR_ASSERT(client);
	WINPR_ASSERT(context->rdpcontext);

	const rdpSettings* srvSettings = client->server->settings;
	WINPR_ASSERT(srvSettings);

	rdpSettings* clientSettings = client->context.settings;
	WINPR_ASSERT(clientSettings);

	if (client->areGfxCapsReady)
	{
		client->encoder->perf.resetSurface = TRUE;
		if (shadow_encoder_reset(client->encoder) < 0)
			return rc;
	}
	/* Request full screen update for new gfx channel */
	if (!shadow_client_refresh_rect(&client->context, 0, nullptr))
		return rc;

	const UINT32 capsVersions[] = {
#if defined(WITH_GFX_AV2)
		RDPGFX_CAPVERSION_FRDP_2,
#endif
#if defined(WITH_GFX_AV1)
		RDPGFX_CAPVERSION_FRDP_1,
#endif
#if defined(WITH_GFX_AZURE)
		RDPGFX_CAPVERSION_115,    RDPGFX_CAPVERSION_113, RDPGFX_CAPVERSION_112,
		RDPGFX_CAPVERSION_111,
#endif
		RDPGFX_CAPVERSION_107,    RDPGFX_CAPVERSION_106, RDPGFX_CAPVERSION_106_ERR,
		RDPGFX_CAPVERSION_105,    RDPGFX_CAPVERSION_104, RDPGFX_CAPVERSION_103,
		RDPGFX_CAPVERSION_102,    RDPGFX_CAPVERSION_101, RDPGFX_CAPVERSION_10,
	};

	ShadowPerformance* perf = &client->encoder->perf;
	perf->preferredCaps = 0;
	perf->videoFailed = FALSE;
	perf->deferred = FALSE;
	perf->fallback = "";
	perf->negotiated = nullptr;
	perf->offers[0] = '\0';
	const char* mode = perf->requested ? perf->requested : "off";
	const BOOL automatic = !strcmp(mode, "auto");
	BOOL offersAvc81 = FALSE;
	BOOL offersAvc10 = FALSE;
	BOOL explicit10 = FALSE;
	BOOL implicit101 = FALSE;
	BOOL offersVideo = FALSE;
	size_t used = 0;
	for (UINT32 i = 0; i < capsAdvertise->capsSetCount; i++)
	{
		const RDPGFX_CAPSET* offer = &capsAdvertise->capsSets[i];
		WLog_INFO(TAG, "Offered %s flags 0x%08" PRIx32 " version 0x%08" PRIx32,
		          rdpgfx_caps_version_str(offer->version), offer->flags, offer->version);
		if (sizeof(perf->offers) - used >= 19)
		{
			const int len = snprintf(perf->offers + used, sizeof(perf->offers) - used,
			                         "%s%08" PRIx32 "/%08" PRIx32, used ? "," : "", offer->version,
			                         offer->flags);
			if (len > 0 && (size_t)len < sizeof(perf->offers) - used)
				used += (size_t)len;
		}
		if (shadow_are_caps_filtered(srvSettings, offer->version))
			continue;
		if (offer->version == RDPGFX_CAPVERSION_81 &&
		    (offer->flags & RDPGFX_CAPS_FLAG_AVC420_ENABLED))
			offersAvc81 = TRUE;
		/* FreeRDP sends a reserved 10.1 block even with AVC switched off.
		 * Explicit flags on the other 10.x offers take precedence. */
		if (offer->version == RDPGFX_CAPVERSION_101)
			implicit101 |= offer->length == 16;
		else if (offer->version >= RDPGFX_CAPVERSION_10 && offer->length >= 4)
		{
			explicit10 = TRUE;
			offersAvc10 |= (offer->flags & RDPGFX_CAPS_FLAG_AVC_DISABLED) == 0;
		}
	}
	const BOOL offersAvc = offersAvc81 || offersAvc10 || (!explicit10 && implicit101);
	/* Prefer an eligible offer, never add a capability that was absent. Check actual
	 * encoder initialization before committing this session to an extension. */
#if defined(WITH_GFX_AZURE)
	if (automatic || !strcmp(mode, "hevc"))
	{
		UINT32 best = 0;
		for (UINT32 i = 0; i < capsAdvertise->capsSetCount; i++)
		{
			const RDPGFX_CAPSET* offer = &capsAdvertise->capsSets[i];
			if ((offer->version == RDPGFX_CAPVERSION_112 ||
			     offer->version == RDPGFX_CAPVERSION_113 ||
			     offer->version == RDPGFX_CAPVERSION_115) &&
			    offer->length >= 4 && (offer->flags & RDPGFX_CAPS_FLAG_HEVC_ENABLE) &&
			    !shadow_are_caps_filtered(srvSettings, offer->version))
				best = MAX(best, offer->version);
		}
		if (best)
		{
			offersVideo = TRUE;
			if (freerdp_codec_supported(&client->context, FREERDP_CODEC_HEVC_I420, TRUE) &&
			    shadow_encoder_prepare(client->encoder, FREERDP_CODEC_HEVC_I420) >= 0)
			{
				perf->preferredCaps = best;
				perf->negotiated = "HEVC420";
			}
		}
	}
#endif
#if defined(WITH_GFX_AV1)
	if (!perf->preferredCaps && (automatic || !strcmp(mode, "av1")) &&
	    !shadow_are_caps_filtered(srvSettings, RDPGFX_CAPVERSION_FRDP_1))
	{
		for (UINT32 i = 0; i < capsAdvertise->capsSetCount; i++)
		{
			const RDPGFX_CAPSET* offer = &capsAdvertise->capsSets[i];
			if (offer->version != RDPGFX_CAPVERSION_FRDP_1 || offer->length < 4)
				continue;
			offersVideo = TRUE;
			if (freerdp_codec_supported(&client->context, FREERDP_CODEC_AV1_I420, TRUE) &&
			    shadow_encoder_prepare(client->encoder, FREERDP_CODEC_AV1_I420) >= 0)
			{
				perf->preferredCaps = offer->version;
				perf->negotiated = "AV1";
			}
			break;
		}
	}
#endif
	if (perf->preferredCaps &&
	    shadow_client_caps_test_version(context, client, FALSE, capsAdvertise->capsSets,
	                                    capsAdvertise->capsSetCount, perf->preferredCaps, &rc))
		return rc;
	perf->preferredCaps = 0;
	perf->negotiated = nullptr;
	if (strcmp(mode, "off"))
		perf->fallback =
		    offersVideo ? "encoder unavailable" : "client did not offer requested codec";
	const BOOL h264 =
	    offersAvc && freerdp_settings_get_bool(srvSettings, FreeRDP_GfxH264) &&
	    (freerdp_codec_supported(&client->context, FREERDP_CODEC_AVC420, TRUE) ||
	     freerdp_codec_supported(&client->context, FREERDP_CODEC_AVC444, TRUE)) &&
	    shadow_encoder_prepare(client->encoder, FREERDP_CODEC_AVC420 | FREERDP_CODEC_AVC444) >= 0;
	/* Some clients offer AVC420 only with 8.1 and explicitly disable AVC in
	 * newer sets, which require both 420 and 444. Preserve their 420 path. */
	const BOOL prefer81 = h264 && offersAvc81 && !offersAvc10;
	for (size_t x = 0; !prefer81 && x < ARRAYSIZE(capsVersions); x++)
	{
		const UINT32 cur = capsVersions[x];
		if (cur == RDPGFX_CAPVERSION_101 && explicit10)
			continue;
		if (shadow_client_caps_test_version(context, client, h264, capsAdvertise->capsSets,
		                                    capsAdvertise->capsSetCount, cur, &rc))
			return rc;
	}

	if (!shadow_are_caps_filtered(srvSettings, RDPGFX_CAPVERSION_81))
	{
		for (UINT32 index = 0; index < capsAdvertise->capsSetCount; index++)
		{
			const RDPGFX_CAPSET* currentCaps = &capsAdvertise->capsSets[index];

			if (currentCaps->version == RDPGFX_CAPVERSION_81 &&
			    (!prefer81 || (currentCaps->flags & RDPGFX_CAPS_FLAG_AVC420_ENABLED)))
			{
				RDPGFX_CAPSET caps = *currentCaps;
				RDPGFX_CAPS_CONFIRM_PDU pdu = WINPR_C_ARRAY_INIT;
				pdu.capsSet = &caps;

				flags = pdu.capsSet->flags;

				if (!freerdp_settings_set_bool(clientSettings, FreeRDP_GfxAVC444v2, FALSE))
					return rc;
				if (!freerdp_settings_set_bool(clientSettings, FreeRDP_GfxAVC444, FALSE))
					return rc;

				if (!freerdp_settings_set_bool(clientSettings, FreeRDP_GfxThinClient,
				                               (flags & RDPGFX_CAPS_FLAG_THINCLIENT) != 0))
					return rc;
				if (!freerdp_settings_set_bool(clientSettings, FreeRDP_GfxSmallCache,
				                               (flags & RDPGFX_CAPS_FLAG_SMALL_CACHE) != 0))
					return rc;

#ifndef WITH_GFX_H264
				if (!freerdp_settings_set_bool(clientSettings, FreeRDP_GfxH264, FALSE))
					return rc;
#endif
				if (!h264 || !freerdp_settings_get_bool(srvSettings, FreeRDP_GfxH264))
					pdu.capsSet->flags &= ~RDPGFX_CAPS_FLAG_AVC420_ENABLED;
				if (!freerdp_settings_set_bool(
				        clientSettings, FreeRDP_GfxH264,
				        (pdu.capsSet->flags & RDPGFX_CAPS_FLAG_AVC420_ENABLED) != 0))
					return rc;

				return shadow_client_send_caps_confirm(context, client, &pdu);
			}
		}
	}

	if (!shadow_are_caps_filtered(srvSettings, RDPGFX_CAPVERSION_8))
	{
		for (UINT32 index = 0; index < capsAdvertise->capsSetCount; index++)
		{
			const RDPGFX_CAPSET* currentCaps = &capsAdvertise->capsSets[index];

			if (currentCaps->version == RDPGFX_CAPVERSION_8)
			{
				RDPGFX_CAPSET caps = *currentCaps;
				RDPGFX_CAPS_CONFIRM_PDU pdu;
				pdu.capsSet = &caps;
				flags = pdu.capsSet->flags;

				if (!freerdp_settings_set_bool(clientSettings, FreeRDP_GfxAVC444v2, FALSE))
					return rc;
				if (!freerdp_settings_set_bool(clientSettings, FreeRDP_GfxAVC444, FALSE))
					return rc;
				if (!freerdp_settings_set_bool(clientSettings, FreeRDP_GfxH264, FALSE))
					return rc;

				if (!freerdp_settings_set_bool(clientSettings, FreeRDP_GfxThinClient,
				                               (flags & RDPGFX_CAPS_FLAG_THINCLIENT) != 0))
					return rc;
				if (!freerdp_settings_set_bool(clientSettings, FreeRDP_GfxSmallCache,
				                               (flags & RDPGFX_CAPS_FLAG_SMALL_CACHE) != 0))
					return rc;

				return shadow_client_send_caps_confirm(context, client, &pdu);
			}
		}
	}

	return CHANNEL_RC_UNSUPPORTED_VERSION;
}

WINPR_ATTR_NODISCARD
static inline UINT32 rdpgfx_estimate_h264_avc420(RDPGFX_AVC420_BITMAP_STREAM* havc420)
{
	/* H264 metadata + H264 stream. See rdpgfx_write_h264_avc420 */
	WINPR_ASSERT(havc420);
	return sizeof(UINT32) /* numRegionRects */
	       + 10ULL        /* regionRects + quantQualityVals */
	             * havc420->meta.numRegionRects +
	       havc420->length;
}

WINPR_ATTR_NODISCARD
static UINT wrapRdpgfxSurfaceFrameCommand(rdpShadowEncoder* encoder, RdpgfxServerContext* context,
                                          const RDPGFX_SURFACE_COMMAND* cmd,
                                          const RDPGFX_START_FRAME_PDU* startFrame,
                                          const RDPGFX_END_FRAME_PDU* endFrame);

#if defined(WITH_GFX_AV1)
WINPR_ATTR_NODISCARD
static BOOL shadow_client_av1_enabled(const rdpShadowClient* client)
{
	WINPR_ASSERT(client);
	return freerdp_settings_get_bool(client->context.settings, FreeRDP_GfxCodecAV1) &&
	       (client->confirmedCaps.version == RDPGFX_CAPVERSION_FRDP_1);
}

WINPR_ATTR_NODISCARD
static BOOL shadow_client_send_av1(rdpShadowClient* client, const BYTE* pSrcData, UINT32 nSrcStep,
                                   UINT32 SrcFormat, UINT16 nWidth, UINT16 nHeight,
                                   const RECTANGLE_16* damage, RDPGFX_SURFACE_COMMAND* cmd,
                                   const RDPGFX_START_FRAME_PDU* cmdstart,
                                   const RDPGFX_END_FRAME_PDU* cmdend)
{
	WINPR_ASSERT(client);

	rdpShadowEncoder* encoder = client->encoder;
	WINPR_ASSERT(encoder);

	UINT error = CHANNEL_RC_OK;
	INT32 rc = 0;
	RDPGFX_AVC420_BITMAP_STREAM avc420 = WINPR_C_ARRAY_INIT;

	UINT32 flags = FREERDP_CODEC_AV1_I444;
	if ((client->confirmedCaps.flags & RDPGFX_CAPS_FLAG_AV1_I444_DISABLED) != 0)
		flags = FREERDP_CODEC_AV1_I420;

	if (shadow_encoder_prepare(encoder, flags) < 0)
	{
		WLog_ERR(TAG, "Failed to prepare encoder FREERDP_CODEC_AV1");
		encoder->perf.videoFailed = TRUE;
		return FALSE;
	}

	/* The whole surface is encoded, but only the damaged part needs converting to YUV. */
	WINPR_ASSERT(damage);
	rc = freerdp_av1_compress(encoder->av1, pSrcData, SrcFormat, nSrcStep, nWidth, nHeight, damage,
	                          &avc420.data, &avc420.length, &avc420.meta);
	if (rc < 0)
	{
		WLog_ERR(TAG, "freerdp_av1_compress failed");
		encoder->perf.videoFailed = TRUE;
		return FALSE;
	}

	/* rc > 0 means new data */
	if (rc > 0)
	{
		cmd->codecId = RDPGFX_CODECID_AV1;
		encoder->perf.frameBytes += avc420.length;
		cmd->extra = (void*)&avc420;

		error =
		    wrapRdpgfxSurfaceFrameCommand(client->encoder, client->rdpgfx, cmd, cmdstart, cmdend);
		cmd->extra = nullptr;
	}
	free_h264_metablock(&avc420.meta);

	if (error)
	{
		WLog_ERR(TAG, "SurfaceFrameCommand failed with error %" PRIu32 "", error);
		return FALSE;
	}
	return TRUE;
}
#endif

#if defined(WITH_GFX_AV2)
WINPR_ATTR_NODISCARD
static BOOL shadow_client_send_av2(rdpShadowClient* client, const BYTE* pSrcData, UINT32 nSrcStep,
                                   UINT32 SrcFormat, UINT16 nWidth, UINT16 nHeight,
                                   RDPGFX_SURFACE_COMMAND* cmd,
                                   const RDPGFX_START_FRAME_PDU* cmdstart,
                                   const RDPGFX_END_FRAME_PDU* cmdend)
{
	WINPR_ASSERT(client);

	rdpShadowEncoder* encoder = client->encoder;
	WINPR_ASSERT(encoder);

	UINT error = CHANNEL_RC_OK;
	INT32 rc = 0;
	RDPGFX_AVC420_BITMAP_STREAM avc420 = WINPR_C_ARRAY_INIT;
	RECTANGLE_16 regionRect = WINPR_C_ARRAY_INIT;

	UINT32 flags = FREERDP_CODEC_AV2_I444;
	if ((client->confirmedCaps.flags & RDPGFX_CAPS_FLAG_AV1_I444_DISABLED) != 0)
		flags = FREERDP_CODEC_AV2_I420;

	if (shadow_encoder_prepare(encoder, flags) < 0)
	{
		WLog_ERR(TAG, "Failed to prepare encoder FREERDP_CODEC_AV2");
		return FALSE;
	}

	WINPR_ASSERT(cmd->left <= UINT16_MAX);
	WINPR_ASSERT(cmd->top <= UINT16_MAX);
	WINPR_ASSERT(cmd->right <= UINT16_MAX);
	WINPR_ASSERT(cmd->bottom <= UINT16_MAX);
	regionRect.left = (UINT16)cmd->left;
	regionRect.top = (UINT16)cmd->top;
	regionRect.right = (UINT16)cmd->right;
	regionRect.bottom = (UINT16)cmd->bottom;
	rc = freerdp_av2_compress(encoder->av2, pSrcData, SrcFormat, nSrcStep, nWidth, nHeight,
	                          &regionRect, &avc420.data, &avc420.length, &avc420.meta);
	if (rc < 0)
	{
		WLog_ERR(TAG, "freerdp_av2_compress failed");
		return FALSE;
	}

	/* rc > 0 means new data */
	if (rc > 0)
	{
		/* AV2 uses the AV1 codec ID, the RDPGFX_CAPVERSION_FRDP_2 caps tell them apart */
		cmd->codecId = RDPGFX_CODECID_AV1;
		cmd->extra = (void*)&avc420;

		error =
		    wrapRdpgfxSurfaceFrameCommand(client->encoder, client->rdpgfx, cmd, cmdstart, cmdend);
		cmd->extra = nullptr;
	}
	free_h264_metablock(&avc420.meta);

	if (error)
	{
		WLog_ERR(TAG, "SurfaceFrameCommand failed with error %" PRIu32 "", error);
		return FALSE;
	}
	return TRUE;
}
#endif

WINPR_ATTR_NODISCARD
static UINT wrapRdpgfxSurfaceFrameCommand(rdpShadowEncoder* encoder, RdpgfxServerContext* context,
                                          const RDPGFX_SURFACE_COMMAND* cmd,
                                          const RDPGFX_START_FRAME_PDU* startFrame,
                                          const RDPGFX_END_FRAME_PDU* endFrame)
{
	WINPR_ASSERT(encoder);
	WINPR_ASSERT(context);
	WINPR_ASSERT(cmd);
	WINPR_ASSERT(startFrame);
	WINPR_ASSERT(endFrame);

	RDPGFX_START_FRAME_PDU start = *startFrame;
	RDPGFX_END_FRAME_PDU end = *endFrame;
	start.frameId = shadow_encoder_create_frame_id(encoder);
	/* the client acknowledges the frame id of the EndFrame PDU */
	end.frameId = start.frameId;
	const UINT status =
	    IFCALLRESULT(CHANNEL_RC_OK, context->SurfaceFrameCommand, context, cmd, &start, &end);
	if (status == CHANNEL_RC_OK)
		encoder->perf.sentCodecId = cmd->codecId;
	return status;
}

#if defined(WITH_GFX_AZURE)
WINPR_ATTR_NODISCARD
static BOOL shadow_client_hevc_enabled(const rdpShadowClient* client)
{
	WINPR_ASSERT(client);
	const BOOL hevc = freerdp_settings_get_bool(client->context.settings, FreeRDP_GfxCodecHEVC);
	const BOOL hevc444 =
	    freerdp_settings_get_bool(client->context.settings, FreeRDP_GfxCodecHEVC444);
	if (client->confirmedCaps.version < RDPGFX_CAPVERSION_112)
		return FALSE;

	// HEVC is only active when AVC444 is not
	if ((client->confirmedCaps.flags & RDPGFX_CAPS_FLAG_AVC_DISABLED) == 0)
		return FALSE;

	// HEVC must be requested
	if ((client->confirmedCaps.flags & RDPGFX_CAPS_FLAG_HEVC_ENABLE) == 0)
		return FALSE;

	if (client->confirmedCaps.version >= RDPGFX_CAPVERSION_115)
		return hevc || hevc444;
	return hevc;
}

WINPR_ATTR_NODISCARD
static BOOL shadow_client_send_hevc(rdpShadowClient* client, const BYTE* pSrcData, UINT32 nSrcStep,
                                    UINT32 SrcFormat, UINT16 nWidth, UINT16 nHeight,
                                    const RECTANGLE_16* damage, RDPGFX_SURFACE_COMMAND* cmd,
                                    const RDPGFX_START_FRAME_PDU* cmdstart,
                                    const RDPGFX_END_FRAME_PDU* cmdend)
{
	WINPR_ASSERT(client);

	rdpShadowEncoder* encoder = client->encoder;
	WINPR_ASSERT(encoder);

	UINT error = CHANNEL_RC_OK;
	INT32 rc = 0;
	RDPGFX_HEVC_BITMAP_STREAM hevc = WINPR_C_ARRAY_INIT;

	UINT32 flags = FREERDP_CODEC_HEVC_I420;
	if ((client->confirmedCaps.flags & RDPGFX_CAPS_FLAG_HEVC_I444) != 0)
		flags = FREERDP_CODEC_HEVC_I444;

	if (shadow_encoder_prepare(encoder, flags) < 0)
	{
		WLog_ERR(TAG, "Failed to prepare encoder FREERDP_CODEC_HEVC");
		encoder->perf.videoFailed = TRUE;
		return FALSE;
	}

	/* The whole surface is encoded, but only the damaged part needs converting to YUV. */
	WINPR_ASSERT(damage);
	rc = freerdp_hevc_compress(encoder->hevc, pSrcData, SrcFormat, nSrcStep, nWidth, nHeight,
	                           damage, &hevc.data, &hevc.length, &hevc.meta);
	if (rc < 0)
	{
		WLog_ERR(TAG, "freerdp_hevc_compress failed");
		encoder->perf.videoFailed = TRUE;
		return FALSE;
	}

	if (rc == 2)
	{
		free_h264_metablock(&hevc.meta);
		shadow_client_mark_invalid(client, 1, damage);
		encoder->perf.deferred = TRUE;
		return TRUE;
	}

	/* rc > 0 means new data */
	if (rc > 0)
	{
		encoder->perf.frameBytes += hevc.length;
		cmd->codecId = RDPGFX_CODECID_HEVC420;
		if ((flags & FREERDP_CODEC_HEVC_I444) != 0)
			cmd->codecId = RDPGFX_CODECID_HEVC444;

		UINT32 nalArray[512];
		if (!freerdp_hevc_prepare_bitmap_stream(&hevc, client->confirmedCaps.version, nalArray,
		                                        ARRAYSIZE(nalArray)))
		{
			free_h264_metablock(&hevc.meta);
			encoder->perf.videoFailed = TRUE;
			return FALSE;
		}
		cmd->extra = (void*)&hevc;

		error =
		    wrapRdpgfxSurfaceFrameCommand(client->encoder, client->rdpgfx, cmd, cmdstart, cmdend);
		cmd->extra = nullptr;
	}
	free_h264_metablock(&hevc.meta);

	if (error)
	{
		WLog_ERR(TAG, "SurfaceFrameCommand failed with error %" PRIu32 "", error);
		return FALSE;
	}
	return TRUE;
}
#endif

WINPR_ATTR_NODISCARD
static BOOL shadow_client_send_avc444(rdpShadowClient* client, const BYTE* pSrcData,
                                      UINT32 nSrcStep, UINT32 SrcFormat, UINT16 nWidth,
                                      UINT16 nHeight, RDPGFX_SURFACE_COMMAND* cmd,
                                      const RDPGFX_START_FRAME_PDU* cmdstart,
                                      const RDPGFX_END_FRAME_PDU* cmdend)
{
	WINPR_ASSERT(client);

	rdpShadowEncoder* encoder = client->encoder;
	WINPR_ASSERT(encoder);

	UINT error = CHANNEL_RC_OK;
	INT32 rc = 0;
	RDPGFX_AVC444_BITMAP_STREAM avc444 = WINPR_C_ARRAY_INIT;
	RECTANGLE_16 regionRect = WINPR_C_ARRAY_INIT;
	const BOOL GfxAVC444v2 = (cmd->codecId == RDPGFX_CODECID_AVC444v2);
	BYTE version = GfxAVC444v2 ? 2 : 1;

	if (shadow_encoder_prepare(encoder, FREERDP_CODEC_AVC444) < 0)
	{
		WLog_ERR(TAG, "Failed to prepare encoder FREERDP_CODEC_AVC444");
		return FALSE;
	}

	WINPR_ASSERT(cmd->left <= UINT16_MAX);
	WINPR_ASSERT(cmd->top <= UINT16_MAX);
	WINPR_ASSERT(cmd->right <= UINT16_MAX);
	WINPR_ASSERT(cmd->bottom <= UINT16_MAX);
	regionRect.left = (UINT16)cmd->left;
	regionRect.top = (UINT16)cmd->top;
	regionRect.right = (UINT16)cmd->right;
	regionRect.bottom = (UINT16)cmd->bottom;
	rc = avc444_compress(encoder->h264, pSrcData, SrcFormat, nSrcStep, nWidth, nHeight, version,
	                     &regionRect, &avc444.LC, &avc444.bitstream[0].data,
	                     &avc444.bitstream[0].length, &avc444.bitstream[1].data,
	                     &avc444.bitstream[1].length, &avc444.bitstream[0].meta,
	                     &avc444.bitstream[1].meta);
	if (rc < 0)
	{
		WLog_ERR(TAG, "avc420_compress failed for avc444");
		return FALSE;
	}

	/* rc > 0 means new data */
	if (rc > 0)
	{
		if (avc444.LC == 2)
		{
			/* [MS-RDPEGFX] 2.2.4.5 RFX_AVC444_BITMAP_STREAM: a chroma picture without a luma one
			 * is sent as the first stream, and the size of the luma picture must be 0.
			 * avc444_compress always returns the chroma picture as the second stream. */
			const RDPGFX_AVC420_BITMAP_STREAM empty = WINPR_C_ARRAY_INIT;

			free_h264_metablock(&avc444.bitstream[0].meta);
			avc444.bitstream[0] = avc444.bitstream[1];
			avc444.bitstream[1] = empty;
			avc444.cbAvc420EncodedBitstream1 = 0;
		}
		else if (avc444.LC == 0)
			avc444.cbAvc420EncodedBitstream1 = rdpgfx_estimate_h264_avc420(&avc444.bitstream[0]);

		encoder->perf.frameBytes += avc444.bitstream[0].length + avc444.bitstream[1].length;
		cmd->extra = (void*)&avc444;
		error =
		    wrapRdpgfxSurfaceFrameCommand(client->encoder, client->rdpgfx, cmd, cmdstart, cmdend);
		cmd->extra = nullptr;
	}

	free_h264_metablock(&avc444.bitstream[0].meta);
	free_h264_metablock(&avc444.bitstream[1].meta);
	if (error)
	{
		WLog_ERR(TAG, "SurfaceFrameCommand failed with error %" PRIu32 "", error);
		return FALSE;
	}
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL shadow_client_send_avc420(rdpShadowClient* client, const BYTE* pSrcData,
                                      UINT32 nSrcStep, UINT32 SrcFormat, UINT16 nWidth,
                                      UINT16 nHeight, RDPGFX_SURFACE_COMMAND* cmd,
                                      const RDPGFX_START_FRAME_PDU* cmdstart,
                                      const RDPGFX_END_FRAME_PDU* cmdend)
{
	WINPR_ASSERT(client);

	rdpShadowEncoder* encoder = client->encoder;
	WINPR_ASSERT(encoder);

	UINT error = CHANNEL_RC_OK;
	INT32 rc = 0;
	RDPGFX_AVC420_BITMAP_STREAM avc420 = WINPR_C_ARRAY_INIT;
	RECTANGLE_16 regionRect;

	if (shadow_encoder_prepare(encoder, FREERDP_CODEC_AVC420) < 0)
	{
		WLog_ERR(TAG, "Failed to prepare encoder FREERDP_CODEC_AVC420");
		return FALSE;
	}

	WINPR_ASSERT(cmd->left <= UINT16_MAX);
	WINPR_ASSERT(cmd->top <= UINT16_MAX);
	WINPR_ASSERT(cmd->right <= UINT16_MAX);
	WINPR_ASSERT(cmd->bottom <= UINT16_MAX);
	regionRect.left = (UINT16)cmd->left;
	regionRect.top = (UINT16)cmd->top;
	regionRect.right = (UINT16)cmd->right;
	regionRect.bottom = (UINT16)cmd->bottom;
	rc = avc420_compress(encoder->h264, pSrcData, SrcFormat, nSrcStep, nWidth, nHeight, &regionRect,
	                     &avc420.data, &avc420.length, &avc420.meta);
	if (rc < 0 && encoder->server->h264HwAccel && !encoder->perf.software &&
	    h264_context_get_option(encoder->h264, H264_CONTEXT_OPTION_HW_ACCEL))
	{
		WLog_WARN(TAG, "Hardware encoding failed, restarting AVC420 in software");
		encoder->perf.software = TRUE;
		free_h264_metablock(&avc420.meta);
		memset(&avc420, 0, sizeof(avc420));
		if (!h264_context_set_option(encoder->h264, H264_CONTEXT_OPTION_HW_ACCEL, 0) ||
		    !h264_context_reset(encoder->h264, nWidth, nHeight))
			return FALSE;
		rc = avc420_compress(encoder->h264, pSrcData, SrcFormat, nSrcStep, nWidth, nHeight,
		                     &regionRect, &avc420.data, &avc420.length, &avc420.meta);
	}
	if (rc < 0)
	{
		WLog_ERR(TAG, "avc420_compress failed");
		return FALSE;
	}

	if (rc == 2)
	{
		/* The live surface can already belong to the capture thread. */
		shadow_client_mark_invalid(client, 1, &regionRect);
		encoder->perf.deferred = TRUE;
	}
	else if (rc > 0)
	{
		cmd->codecId = RDPGFX_CODECID_AVC420;
		encoder->perf.frameBytes += avc420.length;
		cmd->extra = (void*)&avc420;
		error =
		    wrapRdpgfxSurfaceFrameCommand(client->encoder, client->rdpgfx, cmd, cmdstart, cmdend);
		cmd->extra = nullptr;
	}
	free_h264_metablock(&avc420.meta);

	if (error)
	{
		WLog_ERR(TAG, "SurfaceFrameCommand failed with error %" PRIu32 "", error);
		return FALSE;
	}
	return TRUE;
}

WINPR_ATTR_NODISCARD
/* AVC is optional on mobile clients. For the RFX family compare against the
 * client's last frame, move matching pixels on the client first, and only
 * encode the corrections. The encoder source is always the entire desktop. */
static BOOL shadow_client_send_tiles(rdpShadowClient* client, const BYTE* data, UINT32 stride,
                                     UINT32 format, UINT16 width, UINT16 height, BOOL progressive,
                                     const RECTANGLE_16* damage, RDPGFX_SURFACE_COMMAND* cmd,
                                     const RDPGFX_START_FRAME_PDU* start,
                                     const RDPGFX_END_FRAME_PDU* end)
{
	rdpShadowEncoder* enc = client->encoder;
	RdpgfxServerContext* gfx = client->rdpgfx;
	const UINT32 codec = progressive ? FREERDP_CODEC_PROGRESSIVE : FREERDP_CODEC_REMOTEFX;
	if (shadow_encoder_prepare(enc, codec) < 0 || format != PIXEL_FORMAT_BGRX32 || !stride ||
	    height > UINT32_MAX / stride)
		return FALSE;
	UINT16 count = 0;
	RFX_RECT* tiles = nullptr;
	RFX_RECT* all = nullptr;
	wStream* stream = nullptr;
	BOOL ok = FALSE;
	RDPGFX_SURFACE_TO_SURFACE_PDU move = WINPR_C_ARRAY_INIT;
	RDPGFX_POINT16 destination = WINPR_C_ARRAY_INIT;
	RDPGFX_SURFACE_COMMAND bounds = *cmd;
	const BOOL valid = enc->gfxSnapshotValid && enc->gfxSnapshotWidth == width &&
	                   enc->gfxSnapshotHeight == height && enc->gfxSnapshotStep == stride;
	ShadowActivity* a = &enc->perf.activity;
	ShadowPen* pen = &enc->perf.pen;
	const UINT64 now = GetTickCount64();
	const BOOL drawing = valid && shadow_pen_active(enc, now);
	const BOOL keyPending =
	    enc->perf.predictive.active && a->key && !a->bypass && GetTickCount64() - a->key < 250;
	/* A copy mutates the reference before encoding its corrections. Keep
	 * that transaction atomic. Try the interactive pass before a new copy. */
	const BOOL tracking = enc->perf.predictive.active && GetTickCount64() < a->streamUntil &&
	                      (GetTickCount64() - a->lastKey < 250 || damage->left > a->anchor.right ||
	                       damage->right < a->anchor.left || damage->top > a->anchor.bottom ||
	                       damage->bottom < a->anchor.top);
	const BOOL moved = !drawing && !keyPending && !tracking && valid && gfx->SurfaceToSurface &&
	                   !getenv("FREERDP_SHADOW_NO_MOVE") &&
	                   shadow_rfx_plan_move(enc, data, stride, damage, &move, &destination);
	if (valid)
	{
		bounds.left = damage->left;
		bounds.right = damage->right;
		bounds.top = damage->top;
		bounds.bottom = damage->bottom;
	}
	BOOL unexamined = FALSE;
	if (drawing)
	{
		count = shadow_pen_plan(enc, data, damage, now, &tiles, &unexamined);
		const UINT64 last = shadow_device_gauge(&enc->perf.devices, SD_PEN_LAST);
		if (!count &&
		    (shadow_performance_bulk_wait(enc) ||
		     (!keyPending && now - a->lastScene < 100 && (last > now || now - last < 20))))
		{
			/* This capture may predate application paint. Never spend a
			 * pen pacing exception on unrelated damage. */
			a->remaining = TRUE;
			a->nextBulk = now + 16;
			shadow_client_mark_invalid(client, 1, damage);
			return TRUE;
		}
	}
	if (!count &&
	    shadow_rfx_plan_tiles(enc, data, stride, &bounds, width, height, &tiles, &count) < 0)
		goto out;
	if (!count && !moved)
	{
		a->remaining = FALSE;
		ok = TRUE;
		goto out;
	}

	enc->perf.codec = progressive ? "Progressive" : "RemoteFX";
	UINT16 chosen = count;
	if (pen->frameTiles)
	{
		/* No heuristic, prediction budget or Planar requirement. One small
		 * frame contains the stroke and any displaced embedded pointer. */
		chosen = shadow_activity_pointer(a, tiles, count, pen->frameTiles);
		a->nextBulk = now + 16;
		if (shadow_activity_grid(a, width, height))
		{
			for (UINT16 i = 0; i < chosen; i++)
			{
				const size_t idx = (tiles[i].y / 64u) * a->columns + tiles[i].x / 64u;
				a->regions[idx].changed = a->captured;
				a->regions[idx].ui = 0;
			}
		}
	}
	else
	{
		shadow_activity_observe(enc, data, stride, tiles, count, moved);
		if (valid && enc->perf.predictive.active && enc->gfxSnapshotValid &&
		    freerdp_settings_get_bool(client->context.settings, FreeRDP_GfxPlanar))
		{
			chosen = shadow_activity_select(enc, tiles, count, moved);
			if (chosen > a->pointerTiles && keyPending && a->captured >= a->key)
				a->bypass = TRUE;
		}
		if (drawing && chosen > SHADOW_PEN_BATCH && !a->urgent)
		{
			const UINT16 prefix = shadow_activity_pointer(a, tiles, chosen, 0);
			chosen = MAX(prefix, SHADOW_PEN_BATCH);
			a->nextBulk = now + 16;
		}
	}
	a->remaining = unexamined || chosen < count;
	if (a->remaining)
		shadow_client_mark_invalid(client, 1, damage);
	if (!chosen && !moved)
	{
		ok = TRUE;
		goto out;
	}
	count = chosen;
	const UINT32 level = shadow_performance_level(enc, count);
	RDPGFX_START_FRAME_PDU first = *start;
	RDPGFX_END_FRAME_PDU last = *end;
	first.frameId = last.frameId = shadow_encoder_create_frame_id(enc);
	if (gfx->StartFrame(gfx, &first) != CHANNEL_RC_OK)
		goto out;
	if (moved)
	{
		move.surfaceIdSrc = move.surfaceIdDest = cmd->surfaceId;
		if (gfx->SurfaceToSurface(gfx, &move) != CHANNEL_RC_OK)
			goto out;
	}
	const UINT16 original = count;
	if (count)
	{
		all = malloc(count * sizeof(RFX_RECT));
		if (!all)
			goto out;
		memcpy(all, tiles, count * sizeof(RFX_RECT));
	}
	if (moved)
		shadow_detail_copy(enc, &move);
	if (!shadow_detail_filter(enc, cmd, data, stride, tiles, &count, level, progressive, moved))
		goto out;
	const BYTE* encoded = shadow_activity_filter(enc, data, stride, tiles, count);
	if (count && progressive)
	{
		ShadowPlaybackBudget* music = &enc->perf.playback;
		const BOOL preview = level == 4 && count >= 768 && music->pace && music->pace < 1800 &&
		                     !a->urgent && !moved && !enc->perf.predictive.udpGfx;
		if (preview)
		{
			music->preview = music->pace;
			music->probeAt = 0;
		}
		if (!progressive_context_set_refinement(enc->progressive, TRUE, TRUE) ||
		    !progressive_context_set_compression(enc->progressive, preview ? 5 : level))
			goto out;
		REGION16 region;
		region16_init(&region);
		BOOL ready = TRUE;
		for (UINT16 i = 0; i < count; i++)
		{
			const RFX_RECT* t = &tiles[i];
			const RECTANGLE_16 r = { t->x, t->y, (UINT16)(t->x + t->width),
				                     (UINT16)(t->y + t->height) };
			if (!region16_union_rect(&region, &region, &r))
			{
				ready = FALSE;
				break;
			}
		}
		const int rc =
		    ready ? progressive_compress(enc->progressive, encoded, stride * height, format, width,
		                                 height, stride, &region, &cmd->data, &cmd->length)
		          : -1;
		region16_uninit(&region);
		if (rc <= 0)
			goto out;
		cmd->codecId = RDPGFX_CODECID_CAPROGRESSIVE;
	}
	else if (count)
	{
		stream = Stream_New(nullptr, 4096);
		if (!stream || !rfx_context_set_compression(enc->rfx, level) ||
		    !rfx_compose_message(enc->rfx, stream, tiles, count, encoded, width, height, stride) ||
		    Stream_GetPosition(stream) > UINT32_MAX)
			goto out;
		cmd->codecId = RDPGFX_CODECID_CAVIDEO;
		cmd->data = Stream_Buffer(stream);
		cmd->length = (UINT32)Stream_GetPosition(stream);
	}

	if ((count && gfx->SurfaceCommand(gfx, cmd) != CHANNEL_RC_OK) ||
	    gfx->EndFrame(gfx, &last) != CHANNEL_RC_OK)
		goto out;
	if (count)
		enc->perf.sentCodecId = cmd->codecId;
	enc->perf.frameBytes += cmd->length;
	shadow_rfx_commit_tiles(enc, data, stride, all, original, cmd->length);
	if (a->pointerTiles)
	{
		a->pointerSent = GetTickCount64();
		a->pointerFrames++;
	}
	if (!pen->frameTiles && !a->pointerOnly && !a->urgent)
		a->lastScene = GetTickCount64();
	if (!enc->tileLogged)
	{
		WLog_INFO(TAG, "Adaptive %s tile updates enabled",
		          progressive ? "Progressive" : "RemoteFX");
		enc->tileLogged = TRUE;
	}
	ok = TRUE;
out:
	if (!ok)
		shadow_rfx_invalidate_snapshot(enc);
	cmd->data = nullptr;
	Stream_Free(stream, TRUE);
	free(tiles);
	free(all);
	return ok;
}

WINPR_ATTR_NODISCARD
static BOOL shadow_client_send_rfx(rdpShadowClient* client, const BYTE* pSrcData, UINT32 nSrcStep,
                                   UINT32 SrcFormat, UINT16 nWidth, UINT16 nHeight,
                                   RDPGFX_SURFACE_COMMAND* cmd,
                                   const RDPGFX_START_FRAME_PDU* cmdstart,
                                   const RDPGFX_END_FRAME_PDU* cmdend)
{
	WINPR_ASSERT(client);

	rdpShadowEncoder* encoder = client->encoder;
	WINPR_ASSERT(encoder);

	UINT error = CHANNEL_RC_OK;
	BOOL rc = 0;
	RFX_RECT rect = WINPR_C_ARRAY_INIT;

	if (shadow_encoder_prepare(encoder, FREERDP_CODEC_REMOTEFX) < 0)
	{
		WLog_ERR(TAG, "Failed to prepare encoder FREERDP_CODEC_REMOTEFX");
		return FALSE;
	}

	const UINT32 rfxFormat = rfx_context_get_pixel_format(encoder->rfx);
	if (rfxFormat != SrcFormat)
	{
		WLog_ERR(TAG, "RFX context pixel format mismatch %s, expected %s",
		         FreeRDPGetColorFormatName(rfxFormat), FreeRDPGetColorFormatName(SrcFormat));
		return FALSE;
	}

	wStream* s = Stream_New(nullptr, 1024);
	WINPR_ASSERT(s);

	WINPR_ASSERT(cmd->left <= UINT16_MAX);
	WINPR_ASSERT(cmd->top <= UINT16_MAX);
	WINPR_ASSERT(cmd->right <= UINT16_MAX);
	WINPR_ASSERT(cmd->bottom <= UINT16_MAX);
	rect.x = (UINT16)cmd->left;
	rect.y = (UINT16)cmd->top;
	rect.width = WINPR_ASSERTING_INT_CAST(UINT16, cmd->right - cmd->left);
	rect.height = WINPR_ASSERTING_INT_CAST(UINT16, cmd->bottom - cmd->top);

	rc = rfx_compose_message(encoder->rfx, s, &rect, 1, pSrcData, nWidth, nHeight, nSrcStep);

	if (!rc)
	{
		WLog_ERR(TAG, "rfx_compose_message failed");
		Stream_Free(s, TRUE);
		return FALSE;
	}

	/* rc > 0 means new data */
	if (rc > 0)
	{
		const size_t pos = Stream_GetPosition(s);
		WINPR_ASSERT(pos <= UINT32_MAX);

		cmd->codecId = RDPGFX_CODECID_CAVIDEO;
		cmd->data = Stream_Buffer(s);
		cmd->length = (UINT32)pos;

		error =
		    wrapRdpgfxSurfaceFrameCommand(client->encoder, client->rdpgfx, cmd, cmdstart, cmdend);
		cmd->data = nullptr;
	}

	Stream_Free(s, TRUE);
	if (error)
	{
		WLog_ERR(TAG, "SurfaceFrameCommand failed with error %" PRIu32 "", error);
		return FALSE;
	}
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL shadow_client_send_progressive(rdpShadowClient* client, const BYTE* pSrcData,
                                           UINT32 nSrcStep, UINT32 SrcFormat, UINT16 nWidth,
                                           UINT16 nHeight, RDPGFX_SURFACE_COMMAND* cmd,
                                           const RDPGFX_START_FRAME_PDU* cmdstart,
                                           const RDPGFX_END_FRAME_PDU* cmdend)
{
	WINPR_ASSERT(client);

	rdpShadowEncoder* encoder = client->encoder;
	WINPR_ASSERT(encoder);

	UINT error = CHANNEL_RC_OK;
	INT32 rc = 0;
	REGION16 region;
	RECTANGLE_16 regionRect;

	if (shadow_encoder_prepare(encoder, FREERDP_CODEC_PROGRESSIVE) < 0)
	{
		WLog_ERR(TAG, "Failed to prepare encoder FREERDP_CODEC_PROGRESSIVE");
		return FALSE;
	}

	WINPR_ASSERT(cmd->left <= UINT16_MAX);
	WINPR_ASSERT(cmd->top <= UINT16_MAX);
	WINPR_ASSERT(cmd->right <= UINT16_MAX);
	WINPR_ASSERT(cmd->bottom <= UINT16_MAX);
	regionRect.left = (UINT16)cmd->left;
	regionRect.top = (UINT16)cmd->top;
	regionRect.right = (UINT16)cmd->right;
	regionRect.bottom = (UINT16)cmd->bottom;
	region16_init(&region);
	if (!region16_union_rect(&region, &region, &regionRect))
	{
		region16_uninit(&region);
		return FALSE;
	}
	rc = progressive_compress(encoder->progressive, pSrcData, nSrcStep * nHeight, SrcFormat, nWidth,
	                          nHeight, nSrcStep, &region, &cmd->data, &cmd->length);
	region16_uninit(&region);
	if (rc < 0)
	{
		WLog_ERR(TAG, "progressive_compress failed");
		return FALSE;
	}

	/* rc > 0 means new data */
	if (rc > 0)
	{
		cmd->codecId = RDPGFX_CODECID_CAPROGRESSIVE;

		error =
		    wrapRdpgfxSurfaceFrameCommand(client->encoder, client->rdpgfx, cmd, cmdstart, cmdend);
	}
	cmd->data = nullptr;

	if (error)
	{
		WLog_ERR(TAG, "SurfaceFrameCommand failed with error %" PRIu32 "", error);
		return FALSE;
	}
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL shadow_client_send_planar(rdpShadowClient* client, const BYTE* pSrcData,
                                      UINT32 nSrcStep, UINT32 SrcFormat,
                                      RDPGFX_SURFACE_COMMAND* cmd,
                                      const RDPGFX_START_FRAME_PDU* cmdstart,
                                      const RDPGFX_END_FRAME_PDU* cmdend)
{
	WINPR_ASSERT(client);

	rdpShadowEncoder* encoder = client->encoder;
	WINPR_ASSERT(encoder);

	UINT error = CHANNEL_RC_OK;
	const UINT32 w = cmd->right - cmd->left;
	const UINT32 h = cmd->bottom - cmd->top;
	const BYTE* src =
	    &pSrcData[cmd->top * nSrcStep + cmd->left * FreeRDPGetBytesPerPixel(SrcFormat)];
	if (shadow_encoder_prepare(encoder, FREERDP_CODEC_PLANAR) < 0)
	{
		WLog_ERR(TAG, "Failed to prepare encoder FREERDP_CODEC_PLANAR");
		return FALSE;
	}

	const BOOL rc = freerdp_bitmap_planar_context_reset(encoder->planar, w, h);
	if (!rc)
		return FALSE;

	freerdp_planar_topdown_image(encoder->planar, TRUE);

	cmd->data = freerdp_bitmap_compress_planar(encoder->planar, src, SrcFormat, w, h, nSrcStep,
	                                           nullptr, &cmd->length);
	WINPR_ASSERT(cmd->data || (cmd->length == 0));

	cmd->codecId = RDPGFX_CODECID_PLANAR;

	error = wrapRdpgfxSurfaceFrameCommand(client->encoder, client->rdpgfx, cmd, cmdstart, cmdend);
	free(cmd->data);
	cmd->data = nullptr;

	if (error)
	{
		WLog_ERR(TAG, "SurfaceFrameCommand failed with error %" PRIu32 "", error);
		return FALSE;
	}
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL shadow_client_send_uncompressed(rdpShadowClient* client, const BYTE* pSrcData,
                                            UINT32 nSrcStep, UINT32 SrcFormat,
                                            RDPGFX_SURFACE_COMMAND* cmd,
                                            const RDPGFX_START_FRAME_PDU* cmdstart,
                                            const RDPGFX_END_FRAME_PDU* cmdend)
{
	WINPR_ASSERT(client);
	WINPR_ASSERT(cmd);
	WINPR_ASSERT(pSrcData);
	WINPR_ASSERT(cmdstart);
	WINPR_ASSERT(cmdend);

	UINT error = CHANNEL_RC_OK;

	WINPR_ASSERT(cmd->right >= cmd->left);
	WINPR_ASSERT(cmd->bottom >= cmd->top);

	const UINT32 w = cmd->right - cmd->left;
	const UINT32 h = cmd->bottom - cmd->top;
	if ((w == 0) || (h == 0) || (w > UINT32_MAX / 4 / h))
	{
		WLog_ERR(TAG, "input width=%" PRIu32 " x height=%" PRIu32 " is 0 or exceeds UINT32_MAX", w,
		         h);
		return FALSE;
	}
	const UINT32 length = w * 4ul * h;

	if (length == 0)
	{
		WLog_ERR(TAG, "input length == 0");
		return FALSE;
	}

	BYTE* data = malloc(length);
	if (!data)
		return FALSE;

	BOOL rc = freerdp_image_copy_no_overlap(data, cmd->format, 0, 0, 0, w, h, pSrcData, SrcFormat,
	                                        nSrcStep, cmd->left, cmd->top, nullptr, 0);
	if (!rc)
	{
		free(data);
		return FALSE;
	}

	cmd->data = data;
	cmd->length = length;
	cmd->codecId = RDPGFX_CODECID_UNCOMPRESSED;

	error = wrapRdpgfxSurfaceFrameCommand(client->encoder, client->rdpgfx, cmd, cmdstart, cmdend);
	free(data);
	cmd->data = nullptr;
	if (error)
	{
		WLog_ERR(TAG, "SurfaceFrameCommand failed with error %" PRIu32 "", error);
		return FALSE;
	}
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL shadow_avc444_enabled(const rdpShadowClient* client)
{
	WINPR_ASSERT(client);
	switch (client->confirmedCaps.version)
	{
		case RDPGFX_CAPVERSION_10:
		case RDPGFX_CAPVERSION_101:
		case RDPGFX_CAPVERSION_102:
		case RDPGFX_CAPVERSION_103:
		case RDPGFX_CAPVERSION_104:
		case RDPGFX_CAPVERSION_105:
		case RDPGFX_CAPVERSION_106:
		case RDPGFX_CAPVERSION_106_ERR:
		case RDPGFX_CAPVERSION_107:
#if defined(WITH_GFX_AZURE)
		case RDPGFX_CAPVERSION_111:
		case RDPGFX_CAPVERSION_112:
		case RDPGFX_CAPVERSION_113:
		case RDPGFX_CAPVERSION_115:
#endif
			return (client->confirmedCaps.flags & RDPGFX_CAPS_FLAG_AVC_DISABLED) == 0;

		default:
			return FALSE;
	}
}

WINPR_ATTR_NODISCARD
static BOOL shadow_avc420_enabled(const rdpShadowClient* client)
{
	if (shadow_avc444_enabled(client))
		return TRUE;
	if (client->confirmedCaps.version != RDPGFX_CAPVERSION_81)
		return FALSE;
	return (client->confirmedCaps.flags & RDPGFX_CAPS_FLAG_AVC420_ENABLED) != 0;
}

/**
 * Function description
 *
 * @return TRUE on success
 */
WINPR_ATTR_NODISCARD
static BOOL shadow_client_send_surface_gfx(rdpShadowClient* client, const BYTE* pSrcData,
                                           UINT32 nSrcStep, UINT32 SrcFormat, UINT16 nXSrc,
                                           UINT16 nYSrc, UINT16 nWidth, UINT16 nHeight,
                                           UINT16 srcWidth, UINT16 srcHeight,
                                           const RECTANGLE_16* damage)
{
	const rdpContext* context = (const rdpContext*)client;
	RDPGFX_SURFACE_COMMAND cmd = WINPR_C_ARRAY_INIT;
	RDPGFX_START_FRAME_PDU cmdstart = WINPR_C_ARRAY_INIT;
	RDPGFX_END_FRAME_PDU cmdend = WINPR_C_ARRAY_INIT;
	SYSTEMTIME sTime = WINPR_C_ARRAY_INIT;

	if (!context || !pSrcData || !damage)
		return FALSE;

	const rdpSettings* settings = context->settings;
	rdpShadowEncoder* encoder = client->encoder;

	if (!settings || !encoder)
		return FALSE;

	const RECTANGLE_16 fullDamage = { 0, 0, srcWidth, srcHeight };
	if (client->first_frame || encoder->perf.forceRefresh)
	{
		damage = &fullDamage;
		encoder->perf.scrollUntil = 0;
		shadow_performance_clear(encoder);
		shadow_rfx_invalidate_snapshot(encoder);
		if (encoder->progressive)
			progressive_invalidate(encoder->progressive, nullptr);
#if defined(WITH_GFX_AV1)
		if (!encoder->perf.videoFailed && encoder->av1 &&
		    freerdp_settings_get_bool(settings, FreeRDP_GfxCodecAV1) &&
		    !freerdp_av1_context_reset(encoder->av1, nWidth, nHeight))
			encoder->perf.videoFailed = TRUE;
#endif
#if defined(WITH_GFX_AZURE)
		if (!encoder->perf.videoFailed && encoder->hevc &&
		    freerdp_settings_get_bool(settings, FreeRDP_GfxCodecHEVC) &&
		    !freerdp_hevc_context_reset(encoder->hevc, nWidth, nHeight))
			encoder->perf.videoFailed = TRUE;
#endif
		if (encoder->perf.videoFailed)
			encoder->perf.fallback = "video encoder unavailable, switched to tiles";
		if (encoder->h264 && freerdp_settings_get_bool(settings, FreeRDP_GfxH264) &&
		    !h264_context_reset(encoder->h264, nWidth, nHeight))
			return FALSE;
		encoder->perf.forceRefresh = FALSE;
		if (encoder->rfx)
		{
			if (!rfx_context_reset(encoder->rfx, nWidth, nHeight))
				return FALSE;
		}
		client->first_frame = FALSE;
	}

	GetSystemTime(&sTime);
	cmdstart.timestamp = (UINT32)(sTime.wHour << 22U | sTime.wMinute << 16U | sTime.wSecond << 10U |
	                              sTime.wMilliseconds);
	cmd.surfaceId = client->surfaceId;
	cmd.format = PIXEL_FORMAT_BGRX32;
	cmd.left = nXSrc;
	cmd.top = nYSrc;
	cmd.right = cmd.left + nWidth;
	cmd.bottom = cmd.top + nHeight;
	cmd.width = nWidth;
	cmd.height = nHeight;
	if (encoder->perf.scrollUntil)
		return shadow_client_send_tiles(client, pSrcData, nSrcStep, SrcFormat, srcWidth, srcHeight,
		                                TRUE, damage, &cmd, &cmdstart, &cmdend);

#if defined(WITH_GFX_AV2)
	if (freerdp_settings_get_bool(settings, FreeRDP_GfxCodecAV2))
	{
		if (client->confirmedCaps.version == RDPGFX_CAPVERSION_FRDP_2)
		{
			return shadow_client_send_av2(client, pSrcData, nSrcStep, SrcFormat, nWidth, nHeight,
			                              &cmd, &cmdstart, &cmdend);
		}
	}
#endif

#if defined(WITH_GFX_AV1)
	if (!encoder->perf.videoFailed && shadow_client_av1_enabled(client))
	{
		encoder->perf.codec = "AV1";
		if (SrcFormat == PIXEL_FORMAT_BGRX32)
			shadow_detail_avc(encoder, pSrcData, nSrcStep, &cmd, damage);
		const BOOL sent = shadow_client_send_av1(client, pSrcData, nSrcStep, SrcFormat, nWidth,
		                                         nHeight, damage, &cmd, &cmdstart, &cmdend);
		if (!encoder->perf.videoFailed)
			return sent; /* A write failure cannot be replayed. */
		damage = &fullDamage;
		encoder->gfxSnapshotValid = FALSE;
		encoder->perf.fallback = "video encoder failed, switched to tiles";
		WLog_WARN(TAG, "%s", encoder->perf.fallback);
	}
#endif

#if defined(WITH_GFX_AZURE)
	if (!encoder->perf.videoFailed && shadow_client_hevc_enabled(client))
	{
		encoder->perf.codec = "HEVC420";
		if (SrcFormat == PIXEL_FORMAT_BGRX32)
			shadow_detail_avc(encoder, pSrcData, nSrcStep, &cmd, damage);
		const BOOL sent = shadow_client_send_hevc(client, pSrcData, nSrcStep, SrcFormat, nWidth,
		                                          nHeight, damage, &cmd, &cmdstart, &cmdend);
		if (!encoder->perf.videoFailed)
			return sent; /* A write failure cannot be replayed. */
		damage = &fullDamage;
		encoder->gfxSnapshotValid = FALSE;
		encoder->perf.fallback = "video encoder failed, switched to tiles";
		WLog_WARN(TAG, "%s", encoder->perf.fallback);
	}
#endif

	const UINT32 id = freerdp_settings_get_uint32(settings, FreeRDP_RemoteFxCodecId);
#ifdef WITH_GFX_H264
	const BOOL GfxH264 = freerdp_settings_get_bool(settings, FreeRDP_GfxH264);
	const BOOL GfxAVC444 = freerdp_settings_get_bool(settings, FreeRDP_GfxAVC444);
	const BOOL GfxAVC444v2 = freerdp_settings_get_bool(settings, FreeRDP_GfxAVC444v2);
	if (GfxAVC444 || GfxAVC444v2)
	{
		if (shadow_avc444_enabled(client))
		{
			cmd.codecId = GfxAVC444v2 ? RDPGFX_CODECID_AVC444v2 : RDPGFX_CODECID_AVC444;
			encoder->perf.codec = GfxAVC444v2 ? "AVC444v2" : "AVC444";
			if (SrcFormat == PIXEL_FORMAT_BGRX32)
				shadow_detail_avc(encoder, pSrcData, nSrcStep, &cmd, damage);
			return shadow_client_send_avc444(client, pSrcData, nSrcStep, SrcFormat, nWidth, nHeight,
			                                 &cmd, &cmdstart, &cmdend);
		}
	}

	if (GfxH264 && shadow_avc420_enabled(client))
	{
		encoder->perf.codec = "AVC420";
		if (SrcFormat == PIXEL_FORMAT_BGRX32)
			shadow_detail_avc(encoder, pSrcData, nSrcStep, &cmd, damage);
		return shadow_client_send_avc420(client, pSrcData, nSrcStep, SrcFormat, nWidth, nHeight,
		                                 &cmd, &cmdstart, &cmdend);
	}

#endif
	const BOOL useRfx = freerdp_settings_get_bool(settings, FreeRDP_RemoteFxCodec) && (id != 0);
	if ((encoder->adaptive || shadow_device_counter(&encoder->perf.devices, SD_INPUT_PEN)) &&
	    !client->server->shareSubRect &&
	    (useRfx || freerdp_settings_get_bool(settings, FreeRDP_GfxProgressive)))
		return shadow_client_send_tiles(client, pSrcData, nSrcStep, SrcFormat, srcWidth, srcHeight,
		                                !useRfx, damage, &cmd, &cmdstart, &cmdend);
	if (freerdp_settings_get_bool(settings, FreeRDP_RemoteFxCodec) && (id != 0))
	{
		/* The RFX source image dims must be those of the image pSrcData
		 * points to (the surface, or its shared sub rect): the tile grid is
		 * aligned to that origin and edge tiles are truncated at its bounds. */
		return shadow_client_send_rfx(client, pSrcData, nSrcStep, SrcFormat, srcWidth, srcHeight,
		                              &cmd, &cmdstart, &cmdend);
	}

	if (freerdp_settings_get_bool(settings, FreeRDP_GfxProgressive))
	{
		return shadow_client_send_progressive(client, pSrcData, nSrcStep, SrcFormat, nWidth,
		                                      nHeight, &cmd, &cmdstart, &cmdend);
	}

	if (freerdp_settings_get_bool(settings, FreeRDP_GfxPlanar))
	{
		return shadow_client_send_planar(client, pSrcData, nSrcStep, SrcFormat, &cmd, &cmdstart,
		                                 &cmdend);
	}

	return shadow_client_send_uncompressed(client, pSrcData, nSrcStep, SrcFormat, &cmd, &cmdstart,
	                                       &cmdend);
}

WINPR_ATTR_NODISCARD
static BOOL stream_surface_bits_supported(const rdpSettings* settings)
{
	const UINT32 supported =
	    freerdp_settings_get_uint32(settings, FreeRDP_SurfaceCommandsSupported);
	return ((supported & SURFCMDS_STREAM_SURFACE_BITS) != 0);
}

WINPR_ATTR_NODISCARD
static BOOL set_surface_bits_supported(const rdpSettings* settings)
{
	const UINT32 supported =
	    freerdp_settings_get_uint32(settings, FreeRDP_SurfaceCommandsSupported);
	return ((supported & SURFCMDS_SET_SURFACE_BITS) != 0);
}

WINPR_ATTR_NODISCARD
static BOOL is_surface_command_supported(const rdpSettings* settings)
{
	if (stream_surface_bits_supported(settings))
	{
		const UINT32 rfxID = freerdp_settings_get_uint32(settings, FreeRDP_RemoteFxCodecId);
		const BOOL supported = freerdp_settings_get_bool(settings, FreeRDP_RemoteFxCodec);
		if (supported && (rfxID != 0))
			return TRUE;
	}
	if (set_surface_bits_supported(settings))
	{
		const UINT32 nsID = freerdp_settings_get_uint32(settings, FreeRDP_NSCodecId);
		const BOOL supported = freerdp_settings_get_bool(settings, FreeRDP_NSCodec);
		if (supported && (nsID != 0))
			return TRUE;
	}
	return FALSE;
}

/**
 * Function description
 *
 * @return TRUE on success
 */
WINPR_ATTR_NODISCARD
static BOOL shadow_client_send_surface_bits(rdpShadowClient* client, BYTE* pSrcData,
                                            UINT32 nSrcStep, UINT16 nXSrc, UINT16 nYSrc,
                                            UINT16 nWidth, UINT16 nHeight)
{
	BOOL ret = TRUE;
	BOOL first = 0;
	BOOL last = 0;
	wStream* s = nullptr;
	size_t numMessages = 0;
	UINT32 frameId = 0;
	rdpUpdate* update = nullptr;
	rdpContext* context = (rdpContext*)client;
	rdpSettings* settings = nullptr;
	rdpShadowEncoder* encoder = nullptr;
	SURFACE_BITS_COMMAND cmd = WINPR_C_ARRAY_INIT;

	if (!context || !pSrcData)
		return FALSE;

	update = context->update;
	settings = context->settings;
	encoder = client->encoder;

	if (!update || !settings || !encoder)
		return FALSE;

	if (encoder->frameAck)
		frameId = shadow_encoder_create_frame_id(encoder);

	// TODO: Check FreeRDP_RemoteFxCodecMode if we should send RFX IMAGE or VIDEO data
	const UINT32 nsID = freerdp_settings_get_uint32(settings, FreeRDP_NSCodecId);
	const UINT32 rfxID = freerdp_settings_get_uint32(settings, FreeRDP_RemoteFxCodecId);
	if (stream_surface_bits_supported(settings) &&
	    freerdp_settings_get_bool(settings, FreeRDP_RemoteFxCodec) && (rfxID != 0))
	{
		RFX_RECT rect = WINPR_C_ARRAY_INIT;

		if (shadow_encoder_prepare(encoder, FREERDP_CODEC_REMOTEFX) < 0)
		{
			WLog_ERR(TAG, "Failed to prepare encoder FREERDP_CODEC_REMOTEFX");
			return FALSE;
		}

		s = encoder->bs;
		rect.x = nXSrc;
		rect.y = nYSrc;
		rect.width = nWidth;
		rect.height = nHeight;

		const UINT32 MultifragMaxRequestSize =
		    freerdp_settings_get_uint32(settings, FreeRDP_MultifragMaxRequestSize);
		RFX_MESSAGE_LIST* messages =
		    rfx_encode_messages(encoder->rfx, &rect, 1, pSrcData,
		                        freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth),
		                        freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight),
		                        nSrcStep, &numMessages, MultifragMaxRequestSize);
		if (!messages)
		{
			WLog_ERR(TAG, "rfx_encode_messages failed");
			return FALSE;
		}

		cmd.cmdType = CMDTYPE_STREAM_SURFACE_BITS;
		WINPR_ASSERT(rfxID <= UINT16_MAX);
		cmd.bmp.codecID = (UINT16)rfxID;
		cmd.destLeft = 0;
		cmd.destTop = 0;
		cmd.destRight = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
		cmd.destBottom = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
		cmd.bmp.bpp = 32;
		cmd.bmp.flags = 0;
		WINPR_ASSERT(freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth) <= UINT16_MAX);
		WINPR_ASSERT(freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight) <= UINT16_MAX);
		cmd.bmp.width = (UINT16)freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
		cmd.bmp.height = (UINT16)freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
		cmd.skipCompression = TRUE;

		for (size_t i = 0; i < numMessages; i++)
		{
			Stream_ResetPosition(s);

			const RFX_MESSAGE* msg = rfx_message_list_get(messages, i);
			if (!rfx_write_message(encoder->rfx, s, msg))
			{
				WLog_ERR(TAG, "rfx_write_message failed");
				ret = FALSE;
				break;
			}

			cmd.bmp.bitmapDataLength = WINPR_ASSERTING_INT_CAST(UINT32, Stream_GetPosition(s));
			cmd.bmp.bitmapData = Stream_Buffer(s);
			first = (i == 0);
			last = ((i + 1) == numMessages);

			if (!encoder->frameAck)
				IFCALLRET(update->SurfaceBits, ret, update->context, &cmd);
			else
				IFCALLRET(update->SurfaceFrameBits, ret, update->context, &cmd, first, last,
				          frameId);

			if (!ret)
			{
				WLog_ERR(TAG, "Send surface bits(RemoteFxCodec) failed");
				break;
			}
		}

		rfx_message_list_free(messages);
	}
	else if (set_surface_bits_supported(settings) &&
	         freerdp_settings_get_bool(settings, FreeRDP_NSCodec) && (nsID != 0))
	{
		if (shadow_encoder_prepare(encoder, FREERDP_CODEC_NSCODEC) < 0)
		{
			WLog_ERR(TAG, "Failed to prepare encoder FREERDP_CODEC_NSCODEC");
			return FALSE;
		}

		s = encoder->bs;
		Stream_ResetPosition(s);
		pSrcData = &pSrcData[(nYSrc * nSrcStep) + (nXSrc * 4)];
		if (!nsc_compose_message(encoder->nsc, s, pSrcData, nWidth, nHeight, nSrcStep))
			return FALSE;

		cmd.cmdType = CMDTYPE_SET_SURFACE_BITS;
		cmd.bmp.bpp = 32;
		WINPR_ASSERT(nsID <= UINT16_MAX);
		cmd.bmp.codecID = (UINT16)nsID;
		cmd.destLeft = nXSrc;
		cmd.destTop = nYSrc;
		cmd.destRight = cmd.destLeft + nWidth;
		cmd.destBottom = cmd.destTop + nHeight;
		cmd.bmp.width = nWidth;
		cmd.bmp.height = nHeight;

		cmd.bmp.bitmapDataLength = WINPR_ASSERTING_INT_CAST(UINT32, Stream_GetPosition(s));
		cmd.bmp.bitmapData = Stream_Buffer(s);
		first = TRUE;
		last = TRUE;

		if (!encoder->frameAck)
			IFCALLRET(update->SurfaceBits, ret, update->context, &cmd);
		else
			IFCALLRET(update->SurfaceFrameBits, ret, update->context, &cmd, first, last, frameId);

		if (!ret)
		{
			WLog_ERR(TAG, "Send surface bits(NSCodec) failed");
		}
	}

	return ret;
}

/**
 * Function description
 * Copy the tile described by bitmap to pDstData and extend its width and height to a
 * multiple of 4 by repeating the last column and line. bitmap->width and bitmap->height
 * are updated to the padded size, the destination rectangle keeps describing the real area.
 *
 * @return TRUE on success
 */
WINPR_ATTR_NODISCARD
static BOOL shadow_client_pad_bitmap_tile(BYTE* pDstData, UINT32 nDstStep, const BYTE* pSrcData,
                                          UINT32 SrcFormat, UINT32 nSrcStep, BITMAP_DATA* bitmap)
{
	const UINT32 width = bitmap->width;
	const UINT32 height = bitmap->height;
	const UINT32 bpp = FreeRDPGetBytesPerPixel(SrcFormat);

	if (!freerdp_image_copy_no_overlap(pDstData, SrcFormat, nDstStep, 0, 0, width, height, pSrcData,
	                                   SrcFormat, nSrcStep, bitmap->destLeft, bitmap->destTop,
	                                   nullptr, FREERDP_FLIP_NONE))
		return FALSE;

	if ((width % 4) != 0)
		bitmap->width += (4 - (width % 4));

	if ((height % 4) != 0)
		bitmap->height += (4 - (height % 4));

	for (UINT32 y = 0; y < height; y++)
	{
		BYTE* line = &pDstData[1ull * y * nDstStep];

		for (UINT32 x = width; x < bitmap->width; x++)
			CopyMemory(&line[1ull * x * bpp], &line[1ull * (width - 1) * bpp], bpp);
	}

	for (UINT32 y = height; y < bitmap->height; y++)
		CopyMemory(&pDstData[1ull * y * nDstStep], &pDstData[1ull * (height - 1) * nDstStep],
		           1ULL * bitmap->width * bpp);

	return TRUE;
}

/**
 * Function description
 *
 * @return TRUE on success
 */
WINPR_ATTR_NODISCARD
static BOOL shadow_client_send_bitmap_update(rdpShadowClient* client, BYTE* pSrcData,
                                             UINT32 nSrcStep, UINT16 nXSrc, UINT16 nYSrc,
                                             UINT16 nWidth, UINT16 nHeight)
{
	BOOL ret = TRUE;
	const BYTE* data = nullptr;
	BYTE* buffer = nullptr;
	BYTE* padded = nullptr;
	UINT32 k = 0;
	UINT32 yIdx = 0;
	UINT32 xIdx = 0;
	UINT32 rows = 0;
	UINT32 cols = 0;
	UINT32 DstSize = 0;
	UINT32 SrcFormat = 0;
	BITMAP_DATA* bitmap = nullptr;
	rdpContext* context = (rdpContext*)client;
	UINT32 totalBitmapSize = 0;
	UINT32 updateSizeEstimate = 0;
	BITMAP_DATA* bitmapData = nullptr;
	BITMAP_UPDATE bitmapUpdate = WINPR_C_ARRAY_INIT;

	if (!context || !pSrcData)
		return FALSE;

	rdpUpdate* update = context->update;
	rdpSettings* settings = context->settings;
	rdpShadowEncoder* encoder = client->encoder;

	if (!update || !settings || !encoder)
		return FALSE;

	const UINT32 maxUpdateSize =
	    freerdp_settings_get_uint32(settings, FreeRDP_MultifragMaxRequestSize);
	if (freerdp_settings_get_uint32(settings, FreeRDP_ColorDepth) < 32)
	{
		if (shadow_encoder_prepare(encoder, FREERDP_CODEC_INTERLEAVED) < 0)
		{
			WLog_ERR(TAG, "Failed to prepare encoder FREERDP_CODEC_INTERLEAVED");
			return FALSE;
		}
	}
	else
	{
		if (shadow_encoder_prepare(encoder, FREERDP_CODEC_PLANAR) < 0)
		{
			WLog_ERR(TAG, "Failed to prepare encoder FREERDP_CODEC_PLANAR");
			return FALSE;
		}
	}

	SrcFormat = PIXEL_FORMAT_BGRX32;

	if ((nXSrc % 4) != 0)
	{
		nWidth += (nXSrc % 4);
		nXSrc -= (nXSrc % 4);
	}

	if ((nYSrc % 4) != 0)
	{
		nHeight += (nYSrc % 4);
		nYSrc -= (nYSrc % 4);
	}

	rows = (nHeight / 64) + ((nHeight % 64) ? 1 : 0);
	cols = (nWidth / 64) + ((nWidth % 64) ? 1 : 0);
	k = 0;
	totalBitmapSize = 0;
	bitmapUpdate.number = rows * cols;

	/* A fitted desktop can be larger than the capture surface. Size the
	 * legacy codec scratch space from the aligned outgoing rectangle. */
	if (!shadow_encoder_reserve_grid(encoder, bitmapUpdate.number))
		return FALSE;

	if (!(bitmapData = (BITMAP_DATA*)calloc(bitmapUpdate.number, sizeof(BITMAP_DATA))))
		return FALSE;

	bitmapUpdate.rectangles = bitmapData;

	/* The bitmap size must be a multiple of 4, but the caller already clipped the area to what
	 * is available and shared. Never read beyond it, pad a copy of the tile instead. */
	if (!(padded = (BYTE*)calloc(64ul * 64ul, 4)))
	{
		ret = FALSE;
		goto out;
	}

	for (yIdx = 0; yIdx < rows; yIdx++)
	{
		for (xIdx = 0; xIdx < cols; xIdx++)
		{
			bitmap = &bitmapData[k];
			bitmap->width = 64;
			bitmap->height = 64;
			bitmap->destLeft = nXSrc + (xIdx * 64);
			bitmap->destTop = nYSrc + (yIdx * 64);

			if (((INT64)bitmap->destLeft + bitmap->width) > (nXSrc + nWidth))
				bitmap->width = (UINT32)(nXSrc + nWidth) - bitmap->destLeft;

			if (((INT64)bitmap->destTop + bitmap->height) > (nYSrc + nHeight))
				bitmap->height = (UINT32)(nYSrc + nHeight) - bitmap->destTop;

			bitmap->destRight = bitmap->destLeft + bitmap->width - 1;
			bitmap->destBottom = bitmap->destTop + bitmap->height - 1;
			bitmap->compressed = TRUE;

			const BYTE* pTileData = pSrcData;
			UINT32 nTileStep = nSrcStep;
			UINT32 nXTile = bitmap->destLeft;
			UINT32 nYTile = bitmap->destTop;

			if (((bitmap->width % 4) != 0) || ((bitmap->height % 4) != 0))
			{
				pTileData = padded;
				nTileStep = 64 * 4;
				nXTile = 0;
				nYTile = 0;

				ret = shadow_client_pad_bitmap_tile(padded, nTileStep, pSrcData, SrcFormat,
				                                    nSrcStep, bitmap);
				if (!ret)
					goto out;
			}

			if (freerdp_settings_get_uint32(settings, FreeRDP_ColorDepth) < 32)
			{
				UINT32 bitsPerPixel = freerdp_settings_get_uint32(settings, FreeRDP_ColorDepth);
				UINT32 bytesPerPixel = (bitsPerPixel + 7) / 8;
				DstSize = 64 * 64 * 4;
				buffer = encoder->grid[k];

				ret = interleaved_compress(encoder->interleaved, buffer, &DstSize, bitmap->width,
				                           bitmap->height, pTileData, SrcFormat, nTileStep, nXTile,
				                           nYTile, nullptr, bitsPerPixel);
				if (!ret)
					goto out;
				bitmap->bitmapDataStream = buffer;
				bitmap->bitmapLength = DstSize;
				bitmap->bitsPerPixel = bitsPerPixel;
				bitmap->cbScanWidth = bitmap->width * bytesPerPixel;
				bitmap->cbUncompressedSize = bitmap->width * bitmap->height * bytesPerPixel;
			}
			else
			{
				UINT32 dstSize = 0;
				buffer = encoder->grid[k];
				data = &pTileData[(nYTile * nTileStep) + (nXTile * 4)];

				buffer =
				    freerdp_bitmap_compress_planar(encoder->planar, data, SrcFormat, bitmap->width,
				                                   bitmap->height, nTileStep, buffer, &dstSize);
				if (!buffer)
				{
					ret = FALSE;
					goto out;
				}
				bitmap->bitmapDataStream = buffer;
				bitmap->bitmapLength = dstSize;
				bitmap->bitsPerPixel = 32;
				bitmap->cbScanWidth = bitmap->width * 4;
				bitmap->cbUncompressedSize = bitmap->width * bitmap->height * 4;
			}

			bitmap->cbCompFirstRowSize = 0;
			bitmap->cbCompMainBodySize = bitmap->bitmapLength;
			totalBitmapSize += bitmap->bitmapLength;
			k++;
		}
	}

	bitmapUpdate.number = k;
	updateSizeEstimate = totalBitmapSize + (k * bitmapUpdate.number) + 16;

	if (updateSizeEstimate > maxUpdateSize)
	{
		UINT32 i = 0;
		UINT32 j = 0;
		UINT32 updateSize = 0;
		UINT32 newUpdateSize = 0;
		BITMAP_DATA* fragBitmapData = nullptr;

		if (k > 0)
			fragBitmapData = (BITMAP_DATA*)calloc(k, sizeof(BITMAP_DATA));

		if (!fragBitmapData)
		{
			WLog_ERR(TAG, "Failed to allocate memory for fragBitmapData");
			ret = FALSE;
			goto out;
		}

		bitmapUpdate.rectangles = fragBitmapData;
		i = j = 0;
		updateSize = 1024;

		while (i < k)
		{
			newUpdateSize = updateSize + (bitmapData[i].bitmapLength + 16);

			if (newUpdateSize < maxUpdateSize)
			{
				CopyMemory(&fragBitmapData[j++], &bitmapData[i++], sizeof(BITMAP_DATA));
				updateSize = newUpdateSize;
			}

			if ((newUpdateSize >= maxUpdateSize) || (i + 1) >= k)
			{
				bitmapUpdate.number = j;
				ret = BitmapUpdateProxy(client, &bitmapUpdate);

				if (!ret)
					break;

				updateSize = 1024;
				j = 0;
			}
		}

		free(fragBitmapData);
	}
	else
	{
		ret = BitmapUpdateProxy(client, &bitmapUpdate);
	}

out:
	free(padded);
	free(bitmapData);
	return ret;
}

/**
 * Function description
 *
 * @return TRUE on success (or nothing need to be updated)
 */
WINPR_ATTR_NODISCARD
static BOOL shadow_client_surface_pass(rdpShadowClient* client, SHADOW_GFX_STATUS* pStatus,
                                       void** subscriber)
{
	BOOL sent = FALSE;
	BOOL ret = TRUE;
	INT64 nXSrc = 0;
	INT64 nYSrc = 0;
	INT64 nWidth = 0;
	INT64 nHeight = 0;
	rdpContext* context = (rdpContext*)client;
	rdpSettings* settings = nullptr;
	rdpShadowServer* server = nullptr;
	rdpShadowSurface* surface = nullptr;
	REGION16 invalidRegion;
	RECTANGLE_16 surfaceRect;
	const RECTANGLE_16* extents = nullptr;
	BYTE* pSrcData = nullptr;
	UINT32 nSrcStep = 0;
	UINT32 SrcFormat = 0;
	UINT32 numRects = 0;
	const RECTANGLE_16* rects = nullptr;

	if (!context || !pStatus)
		return FALSE;

	settings = context->settings;
	server = client->server;

	if (!settings || !server)
		return FALSE;

	surface = client->inLobby ? server->lobby : server->surface;

	if (!surface)
		return FALSE;


	{
		EnterCriticalSection(&(client->lock));
		region16_init(&invalidRegion);

		const BOOL res = region16_copy(&invalidRegion, &(client->invalidRegion));
		region16_clear(&(client->invalidRegion));
		LeaveCriticalSection(&(client->lock));
		if (!res)
		{
			region16_uninit(&invalidRegion);
			return FALSE;
		}
	}

	EnterCriticalSection(&surface->lock);
	/* A layout change can complete between capture and encoding. Transfer
	 * ownership of the damage to the mandatory first full repaint. */
	/* The writer sets APPLYING before incrementing the generation. Read in
	 * reverse order so an old repaint cannot complete the next layout. */
	const LONG generation = InterlockedCompareExchange(&client->layoutGeneration, 0, 0);
	const LONG phase = InterlockedCompareExchange(&client->resizing, 0, 0);
	UINT32 width = 0, height = 0;
	const BOOL fitted = shadow_fit_size(client, surface, &width, &height);
	if (client->dynamicPeer &&
	    (phase == SHADOW_LAYOUT_APPLYING ||
	     width != freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth) ||
	     height != freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight)))
	{
		shadow_client_mark_invalid(client, 0, nullptr);
		goto out;
	}
	rects = region16_rects(&(surface->invalidRegion), &numRects);

	for (UINT32 index = 0; index < numRects; index++)
	{
		if (!region16_union_rect(&invalidRegion, &invalidRegion, &rects[index]))
			goto out;
	}

	surfaceRect.left = 0;
	surfaceRect.top = 0;
	surfaceRect.right = WINPR_ASSERTING_INT_CAST(UINT16, width);
	surfaceRect.bottom = WINPR_ASSERTING_INT_CAST(UINT16, height);
	if (phase == SHADOW_LAYOUT_REPAINT || (fitted && !region16_is_empty(&invalidRegion)))
	{
		/* A suppressed frame or a static display may have no new damage. */
		region16_clear(&invalidRegion);
		if (!region16_union_rect(&invalidRegion, &invalidRegion, &surfaceRect))
		{
			ret = FALSE;
			goto out;
		}
		/* Invalidate caches once. A delayed video encoder may need more
		 * than one call to emit its first frame after a reset. */
		if (phase == SHADOW_LAYOUT_REPAINT && client->encoder->repaintGeneration != generation)
		{
			client->encoder->repaintGeneration = generation;
			client->encoder->perf.forceRefresh = TRUE;
		}
	}
	if (!region16_intersect_rect(&invalidRegion, &invalidRegion, &surfaceRect))
		goto out;

	if (server->shareSubRect)
	{
		if (!region16_intersect_rect(&invalidRegion, &invalidRegion, &(server->subRect)))
			goto out;

		/* Only the shared part of the surface is the source image */
		if (!rectangles_intersection(&surfaceRect, &(server->subRect), &surfaceRect))
			goto out;
	}

	if (region16_is_empty(&invalidRegion))
	{
		/* No image region need to be updated. Success */
		goto out;
	}

	extents = region16_extents(&invalidRegion);
	nXSrc = extents->left;
	nYSrc = extents->top;
	nWidth = extents->right - extents->left;
	nHeight = extents->bottom - extents->top;
	const rdpShadowSurface* output = shadow_fit_render(client, surface);
	if (!output)
	{
		ret = FALSE;
		goto out;
	}
	pSrcData = output->data;
	nSrcStep = output->scanline;
	SrcFormat = output->format;

	/* Move to new pSrcData / nXSrc / nYSrc according to sub rect */
	if (server->shareSubRect)
	{
		INT32 subX = 0;
		INT32 subY = 0;
		subX = server->subRect.left;
		subY = server->subRect.top;
		nXSrc -= subX;
		nYSrc -= subY;
		WINPR_ASSERT(nXSrc >= 0);
		WINPR_ASSERT(nXSrc <= UINT16_MAX);
		WINPR_ASSERT(nYSrc >= 0);
		WINPR_ASSERT(nYSrc <= UINT16_MAX);
		pSrcData = &pSrcData[((UINT16)subY * nSrcStep) + ((UINT16)subX * 4U)];
	}

	// WLog_INFO(TAG, "shadow_client_send_surface_update: x: %" PRId64 " y: %" PRId64 " width: %"
	// PRId64 " height: %" PRId64 " right: %" PRId64 " bottom: %" PRId64, 	nXSrc, nYSrc, nWidth,
	// nHeight, nXSrc + nWidth, nYSrc + nHeight);

	if (freerdp_settings_get_bool(settings, FreeRDP_SupportGraphicsPipeline))
	{
		if (pStatus->gfxOpened && client->areGfxCapsReady)
		{
			/* Only codecs that need constant full-frame dimensions (SPS/PPS
			 * bind the resolution, AV1 the sequence header) must encode the
			 * whole desktop. rfx and progressive interpret nWidth/nHeight as
			 * source image dims with the cmd rect as the dirty region, and
			 * planar/uncompressed encode the cmd rect directly, so those may
			 * keep the dirty extents. */
			const RECTANGLE_16 damage = { .left = WINPR_ASSERTING_INT_CAST(UINT16, nXSrc),
				                          .top = WINPR_ASSERTING_INT_CAST(UINT16, nYSrc),
				                          .right = WINPR_ASSERTING_INT_CAST(UINT16, nXSrc + nWidth),
				                          .bottom =
				                              WINPR_ASSERTING_INT_CAST(UINT16, nYSrc + nHeight) };
			const BOOL fullframegfx =
			    client->encoder->perf.preferredCaps ||
#if defined(WITH_GFX_AV1)
			    shadow_client_av1_enabled(client) ||
#endif
			    freerdp_settings_get_bool(settings, FreeRDP_GfxH264) ||
			    freerdp_settings_get_bool(settings, FreeRDP_GfxAVC444) ||
			    freerdp_settings_get_bool(settings, FreeRDP_GfxAVC444v2) ||
			    (freerdp_settings_get_bool(settings, FreeRDP_RemoteFxCodec) &&
			     (freerdp_settings_get_uint32(settings, FreeRDP_RemoteFxCodecId) != 0)) ||
			    freerdp_settings_get_bool(settings, FreeRDP_GfxProgressive);
			if (fullframegfx)
			{
				nWidth = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
				nHeight = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
			}

			/* Create primary surface if have not */
			if (client->encoder->perf.resetSurface)
			{
				if (pStatus->gfxSurfaceCreated && !shadow_client_rdpgfx_release_surface(client))
				{
					ret = FALSE;
					goto out;
				}
				pStatus->gfxSurfaceCreated = FALSE;
				client->encoder->perf.resetSurface = FALSE;
			}
			if (!pStatus->gfxSurfaceCreated)
			{
				/* Only init surface when we have h264 supported */
				if (!(ret = shadow_client_rdpgfx_reset_graphic(client)))
					goto out;

				if (!(ret = shadow_client_rdpgfx_new_surface(client)))
					goto out;

				pStatus->gfxSurfaceCreated = TRUE;
			}

			WINPR_ASSERT(nWidth >= 0);
			WINPR_ASSERT(nWidth <= UINT16_MAX);
			WINPR_ASSERT(nHeight >= 0);
			WINPR_ASSERT(nHeight <= UINT16_MAX);
			/* Overlap X11 capture and video encoding. Copy once into a per-peer
			 * buffer also used for idle detail. Once consumed, never access
			 * the live surface again during this round. */
			ShadowPerformance* perf = &client->encoder->perf;
			perf->pen.frameInput = perf->pen.frameTiles = 0;
			perf->activity.urgent = FALSE;
			perf->activity.pointerTiles = 0;
			perf->activity.pointerOnly = FALSE;
			const BOOL overlay = output == surface && !server->shareSubRect && fullframegfx;
			const UINT64 cursorGeneration = overlay ? surface->cursorGeneration : 0;
			const RECTANGLE_16 cursorBounds = overlay ? surface->cursorBounds : (RECTANGLE_16){ 0 };
			perf->activity.pointerGeneration = cursorGeneration;
			perf->activity.pointer = cursorBounds;
			perf->activity.captured = surface->capturedAt;
			perf->activity.focus = (output == surface) ? surface->focusBounds : (RECTANGLE_16){ 0 };
			const UINT16 sw = (UINT16)(surfaceRect.right - surfaceRect.left);
			const UINT16 sh = (UINT16)(surfaceRect.bottom - surfaceRect.top);
			if (client->encoder->adaptive && !server->shareSubRect && fullframegfx &&
			    nWidth == sw && nHeight == sh && SrcFormat == PIXEL_FORMAT_BGRX32 &&
			    ((perf->preferredCaps && !perf->videoFailed) ||
			     (freerdp_settings_get_bool(settings, FreeRDP_GfxH264) &&
			      shadow_avc420_enabled(client))) &&
			    nSrcStep >= 4u * sw && sh && nSrcStep <= UINT32_MAX / sh)
			{
				const size_t bytes = nSrcStep * (size_t)sh;
				/* Prefer copy + tile corrections over re-encoding a shifted
				 * desktop as a movie. Re-enter AVC with a clean keyframe. */
				const UINT64 now = GetTickCount64();
				const BYTE* last = perf->scrollUntil ? client->encoder->gfxSnapshot : perf->video;
				const BOOL stable = !perf->forceRefresh && !client->first_frame && last &&
				                    perf->width == sw && perf->height == sh &&
				                    perf->stride == nSrcStep;
				const BOOL drawing = shadow_pen_active(client->encoder, now);
				if (stable && !perf->videoFailed &&
				    freerdp_settings_get_bool(settings, FreeRDP_GfxProgressive) &&
				    (drawing || perf->scrollUntil > now ||
				     (!getenv("FREERDP_SHADOW_NO_MOVE") &&
				      shadow_rfx_is_scroll(pSrcData, last, nSrcStep, &damage))))
				{
					if (!perf->scrollUntil)
					{
						/* Seed from the source of the previous AVC frame. Its
						 * decoded pixels are approximate, so revisit after motion. */
						if (client->encoder->progressive)
							progressive_invalidate(client->encoder->progressive, nullptr);
						if (shadow_rfx_seed(client->encoder, last, nSrcStep, sw, sh))
						{
							for (size_t i = 0; i < perf->activity.count; i++)
							{
								perf->activity.regions[i].exact = 0;
								perf->activity.regions[i].lastPen = 0;
							}
							perf->scrollUntil = now + 500;
							if (perf->dirty)
							{
								shadow_detail_cancel(perf);
								memset(perf->dirty, 1, perf->dirtyCount);
								perf->pending = (UINT32)perf->dirtyCount;
							}
						}
					}
					else if (perf->scrollUntil <= now)
						perf->scrollUntil = now + 500;
				}
				else if (perf->scrollUntil)
				{
					perf->forceRefresh = TRUE;
					perf->scrollUntil = 0;
				}
				if (!perf->scrollUntil)
				{
					if (bytes != perf->videoSize)
					{
						BYTE* tmp = realloc(perf->video, bytes);
						if (!tmp)
						{
							ret = FALSE;
							goto out;
						}
						perf->video = tmp;
						perf->videoSize = bytes;
					}
					memcpy(perf->video, pSrcData, bytes);
					pSrcData = perf->video;
					perf->width = sw;
					perf->height = sh;
					perf->stride = nSrcStep;
					LeaveCriticalSection(&surface->lock);
					surface = nullptr;
					if (subscriber && *subscriber)
					{
						(void)shadow_multiclient_consume(*subscriber);
						*subscriber = nullptr;
					}
				}
			}
			perf->deferred = FALSE;
			const UINT32 before = client->encoder->frameId;
			const UINT64 start = GetTickCount64();
			/* RDP-UDP has a separate congestion window. Pacing its input
			 * a second time makes it measure the pacer instead of the link. */
			const BOOL pace = perf->playback.pace && !perf->predictive.udpGfx;
			if (pace)
				WTSVirtualChannelManagerSetGraphicsPacing(client->vcm, perf->playback.pace);
			ret = shadow_client_send_surface_gfx(
			    client, pSrcData, nSrcStep, SrcFormat, fullframegfx ? 0 : (UINT16)nXSrc,
			    fullframegfx ? 0 : (UINT16)nYSrc, (UINT16)nWidth, (UINT16)nHeight, sw, sh, &damage);
			if (pace && !perf->playback.preview)
				WTSVirtualChannelManagerSetGraphicsPacing(client->vcm, 0);
			sent = ret && !perf->deferred && before != client->encoder->frameId;
			if (sent)
			{
				/* A pen frame can immediately follow a video frame. Track the last
				 * delivered cursor across codecs and mandatory keyframes. */
				perf->activity.sentPointer = cursorBounds;
				perf->activity.sentGeneration = cursorGeneration;
				shadow_performance_sent(client->encoder, start);
			}
		}
		else
		{
			ret = TRUE;
		}
	}
	else if (is_surface_command_supported(settings))
	{
		WINPR_ASSERT(nXSrc >= 0);
		WINPR_ASSERT(nXSrc <= UINT16_MAX);
		WINPR_ASSERT(nYSrc >= 0);
		WINPR_ASSERT(nYSrc <= UINT16_MAX);
		WINPR_ASSERT(nWidth >= 0);
		WINPR_ASSERT(nWidth <= UINT16_MAX);
		WINPR_ASSERT(nHeight >= 0);
		WINPR_ASSERT(nHeight <= UINT16_MAX);
		ret = shadow_client_send_surface_bits(client, pSrcData, nSrcStep, (UINT16)nXSrc,
		                                      (UINT16)nYSrc, (UINT16)nWidth, (UINT16)nHeight);
		sent = ret;
	}
	else
	{
		WINPR_ASSERT(nXSrc >= 0);
		WINPR_ASSERT(nXSrc <= UINT16_MAX);
		WINPR_ASSERT(nYSrc >= 0);
		WINPR_ASSERT(nYSrc <= UINT16_MAX);
		WINPR_ASSERT(nWidth >= 0);
		WINPR_ASSERT(nWidth <= UINT16_MAX);
		WINPR_ASSERT(nHeight >= 0);
		WINPR_ASSERT(nHeight <= UINT16_MAX);
		ret = shadow_client_send_bitmap_update(client, pSrcData, nSrcStep, (UINT16)nXSrc,
		                                       (UINT16)nYSrc, (UINT16)nWidth, (UINT16)nHeight);
		sent = ret;
	}

out:
	if (surface)
		LeaveCriticalSection(&surface->lock);
	region16_uninit(&invalidRegion);
	if (sent && phase == SHADOW_LAYOUT_REPAINT)
		shadow_dynamic_frame(client, generation, surfaceRect.right, surfaceRect.bottom);
	return ret;
}

static BOOL shadow_client_send_surface_update(rdpShadowClient* client, SHADOW_GFX_STATUS* status,
                                              void** subscriber)
{
	ShadowScheduler* s = &client->encoder->perf.scheduler;
	const UINT64 start = s->enabled ? shadow_scheduler_clock() : 0;
	const BOOL ok = shadow_client_surface_pass(client, status, subscriber);
	shadow_scheduler_observe(s, start);
	return ok;
}

/* A size change can go through the graphics pipeline once its surface exists */
WINPR_ATTR_NODISCARD
static BOOL shadow_client_gfx_can_reset(rdpShadowClient* client, const SHADOW_GFX_STATUS* pStatus)
{
	WINPR_ASSERT(client);
	WINPR_ASSERT(pStatus);

	return pStatus->gfxOpened && pStatus->gfxSurfaceCreated && client->areGfxCapsReady &&
	       client->rdpgfx &&
	       freerdp_settings_get_bool(client->context.settings, FreeRDP_SupportGraphicsPipeline);
}

/**
 * Function description
 * Resize a client that has the graphics pipeline with the [MS-RDPEGFX] Reset Graphics PDU: delete
 * the surface, Reset Graphics with the new size and monitors, then a new surface mapped to the
 * output. The client resizes its desktop on the Reset Graphics PDU, so there is no
 * Deactivate All and no reactivation: nothing else (pointer, sound, input) is held, and every
 * frame after this is for the new size, on the new surface.
 *
 * @return TRUE on success
 */
WINPR_ATTR_NODISCARD
static BOOL shadow_client_gfx_resize(rdpShadowClient* client, SHADOW_GFX_STATUS* pStatus)
{
	WINPR_ASSERT(client);
	WINPR_ASSERT(pStatus);
	WINPR_ASSERT(client->server);
	WINPR_ASSERT(client->server->surface);

	rdpSettings* settings = client->context.settings;
	WINPR_ASSERT(settings);

	UINT32 outWidth = 0, outHeight = 0;
	shadow_fit_size(client, client->server->surface, &outWidth, &outHeight);
	RECTANGLE_16 viewport = { .left = 0,
		                      .top = 0,
		                      .right = WINPR_ASSERTING_INT_CAST(UINT16, outWidth),
		                      .bottom = WINPR_ASSERTING_INT_CAST(UINT16, outHeight) };
	if (client->server->shareSubRect)
	{
		if (!rectangles_intersection(&viewport, &(client->server->subRect), &viewport))
			return FALSE;
	}
	const UINT32 width = viewport.right - viewport.left;
	const UINT32 height = viewport.bottom - viewport.top;

	if (!shadow_client_rdpgfx_release_surface(client))
		return FALSE;
	pStatus->gfxSurfaceCreated = FALSE;

	if (!freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, width))
		return FALSE;
	if (!freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, height))
		return FALSE;

	if (!shadow_client_rdpgfx_reset_graphic(client))
		return FALSE;
	if (!shadow_client_rdpgfx_new_surface(client))
		return FALSE;
	pStatus->gfxSurfaceCreated = TRUE;
	client->encoder->perf.resetSurface = FALSE;

	/* the codecs are sized for the old surface, the next frame is a whole one */
	if (shadow_encoder_reset(client->encoder) < 0)
	{
		WLog_ERR(TAG, "Failed to reset encoder");
		return FALSE;
	}

	EnterCriticalSection(&(client->lock));
	region16_clear(&(client->invalidRegion));
	LeaveCriticalSection(&(client->lock));
	shadow_client_mark_invalid(client, 0, nullptr);

	WLog_INFO(TAG, "Client %s resized to %" PRIu32 "x%" PRIu32 " by Reset Graphics",
	          client->context.peer->hostname, width, height);
	return TRUE;
}

/**
 * Function description
 * Notify client for resize. The new desktop width/height
 * should have already been updated in rdpSettings.
 *
 * @return TRUE on success
 */
WINPR_ATTR_NODISCARD
static BOOL shadow_client_send_resize(rdpShadowClient* client, SHADOW_GFX_STATUS* pStatus)
{
	rdpContext* context = (rdpContext*)client;
	rdpSettings* settings = nullptr;
	freerdp_peer* peer = nullptr;

	if (!context || !pStatus)
		return FALSE;

	peer = context->peer;
	settings = context->settings;

	if (!peer || !settings)
		return FALSE;

	/**
	 * Unset client activated flag to avoid sending update message during
	 * resize. DesktopResize will reactive the client and
	 * shadow_client_activate would be invoked later.
	 */
	client->activated = FALSE;

	/* Close Gfx surfaces */
	if (pStatus->gfxSurfaceCreated)
	{
		if (!shadow_client_rdpgfx_release_surface(client))
			return FALSE;

		pStatus->gfxSurfaceCreated = FALSE;
	}

	/* Send Resize */
	if (!shadow_send_desktop_resize(client))
		return FALSE;
	shadow_reset_desktop_resize(client);

	/* Clear my invalidRegion. shadow_client_activate refreshes fullscreen */
	EnterCriticalSection(&(client->lock));
	region16_clear(&(client->invalidRegion));
	LeaveCriticalSection(&(client->lock));
	return TRUE;
}

/**
 * Function description
 * Mark invalid region for client
 *
 * @return TRUE on success
 */
WINPR_ATTR_NODISCARD
static BOOL shadow_client_surface_update(rdpShadowClient* client, REGION16* region)
{
	UINT32 numRects = 0;
	const RECTANGLE_16* rects = nullptr;
	rects = region16_rects(region, &numRects);
	shadow_client_mark_invalid(client, numRects, rects);
	return TRUE;
}

/**
 * Function description
 * Only union invalid region from server surface
 *
 * @return TRUE on success
 */
WINPR_ATTR_NODISCARD
static inline BOOL shadow_client_no_surface_update(rdpShadowClient* client,
                                                   SHADOW_GFX_STATUS* pStatus)
{
	rdpShadowServer* server = nullptr;
	rdpShadowSurface* surface = nullptr;
	WINPR_UNUSED(pStatus);
	WINPR_ASSERT(client);
	server = client->server;
	WINPR_ASSERT(server);
	surface = client->inLobby ? server->lobby : server->surface;
	EnterCriticalSection(&surface->lock);
	const BOOL rc = shadow_client_surface_update(client, &(surface->invalidRegion));
	LeaveCriticalSection(&surface->lock);
	return rc;
}

WINPR_ATTR_NODISCARD
static int shadow_client_subsystem_process_message(rdpShadowClient* client, wMessage* message)
{
	rdpContext* context = (rdpContext*)client;

	WINPR_ASSERT(message);
	WINPR_ASSERT(context);

	rdpUpdate* update = context->update;
	WINPR_ASSERT(update);

	/* FIXME: the pointer updates appear to be broken when used with bulk compression and mstsc */

	switch (message->id)
	{
		case SHADOW_MSG_OUT_POINTER_POSITION_UPDATE_ID:
		{
			POINTER_POSITION_UPDATE pointerPosition;
			const SHADOW_MSG_OUT_POINTER_POSITION_UPDATE* msg =
			    (const SHADOW_MSG_OUT_POINTER_POSITION_UPDATE*)message->wParam;
			pointerPosition.xPos = msg->xPos;
			pointerPosition.yPos = msg->yPos;
			if (InterlockedCompareExchange(&client->resizing, 0, 0) ||
			    !shadow_fit_cursor(client, &pointerPosition.xPos, &pointerPosition.yPos))
				break;

			WINPR_ASSERT(client->server);
			if (client->server->shareSubRect)
			{
				pointerPosition.xPos -= client->server->subRect.left;
				pointerPosition.yPos -= client->server->subRect.top;
			}

			if (client->activated)
			{
				if ((msg->xPos != client->pointerX) || (msg->yPos != client->pointerY))
				{
					WINPR_ASSERT(update->pointer);
					if (!IFCALLRESULT(TRUE, update->pointer->PointerPosition, context,
					                  &pointerPosition))
						return -1;
					client->pointerX = msg->xPos;
					client->pointerY = msg->yPos;
				}
			}

			break;
		}

		case SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE_ID:
		{
			POINTER_NEW_UPDATE pointerNew = WINPR_C_ARRAY_INIT;
			POINTER_COLOR_UPDATE* pointerColor = WINPR_C_ARRAY_INIT;
			POINTER_CACHED_UPDATE pointerCached = WINPR_C_ARRAY_INIT;
			const SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE* msg =
			    (const SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE*)message->wParam;

			WINPR_ASSERT(msg);
			pointerNew.xorBpp = 24;
			pointerColor = &(pointerNew.colorPtrAttr);
			pointerColor->cacheIndex = 0;
			pointerColor->hotSpotX = WINPR_ASSERTING_INT_CAST(UINT16, msg->xHot);
			pointerColor->hotSpotY = WINPR_ASSERTING_INT_CAST(UINT16, msg->yHot);
			pointerColor->width = WINPR_ASSERTING_INT_CAST(UINT16, msg->width);
			pointerColor->height = WINPR_ASSERTING_INT_CAST(UINT16, msg->height);
			pointerColor->lengthAndMask = WINPR_ASSERTING_INT_CAST(UINT16, msg->lengthAndMask);
			pointerColor->lengthXorMask = WINPR_ASSERTING_INT_CAST(UINT16, msg->lengthXorMask);
			pointerColor->xorMaskData = msg->xorMaskData;
			pointerColor->andMaskData = msg->andMaskData;
			pointerCached.cacheIndex = pointerColor->cacheIndex;

			if (client->activated)
			{
				if (client->server->ShowMouseCursor)
				{
					if (!IFCALLRESULT(TRUE, update->pointer->PointerNew, context, &pointerNew))
						return -1;
					if (!IFCALLRESULT(TRUE, update->pointer->PointerCached, context,
					                  &pointerCached))
						return -1;
				}
				else
				{
					POINTER_SYSTEM_UPDATE pointer_system = WINPR_C_ARRAY_INIT;
					pointer_system.type = SYSPTR_DEFAULT;
					if (!IFCALLRESULT(TRUE, update->pointer->PointerSystem, context,
					                  &pointer_system))
						return -1;
				}
			}

			break;
		}

		case SHADOW_MSG_OUT_AUDIO_OUT_SAMPLES_ID:
		{
			const SHADOW_MSG_OUT_AUDIO_OUT_SAMPLES* msg =
			    (const SHADOW_MSG_OUT_AUDIO_OUT_SAMPLES*)message->wParam;

			WINPR_ASSERT(msg);
			/* Only the per-client Pulse monitor accounts queued frames. Other
			 * subsystems broadcast messages with their own source timestamps. */
			const BOOL monitor = message->context == client;
			ShadowDeviceMetrics* devices = &client->encoder->perf.devices;
			if (monitor)
			{
				shadow_device_adjust(&devices->gauges[SD_SPEAKER_QUEUE_FRAMES],
				                     -(LONG64)msg->nFrames);
				shadow_device_observe(devices, SD_SPEAKER_WAIT, GetTickCount64() - message->time);
			}

			/* Samples that arrive before the client agreed on a format (or when it
			 * agreed on none) are dropped */
			if (client->activated && client->rdpsnd)
			{
				rdpsnd_server_context_lock(client->rdpsnd);
				if (client->rdpsnd->Activated &&
				    (client->rdpsnd->selected_client_format < client->rdpsnd->num_client_formats))
				{
					client->rdpsnd->src_format = msg->audio_format;

					UINT error = CHANNEL_RC_OK;
					if (monitor)
					{
						static const BYTE quiet[960 * 4] = { 0 };
						/* Replay only the very end of a suppressed quiet interval.
						 * Preserve the source clock across the leading packets. */
						for (UINT_PTR n = MIN(7U, (UINT_PTR)message->lParam);
						     n && error == CHANNEL_RC_OK; n--)
							error = rdpsnd_server_send_samples_at(client->rdpsnd, quiet, 960,
							                                      message->time - n * 20);
						if (error == CHANNEL_RC_OK)
							error = rdpsnd_server_send_samples_at(client->rdpsnd, msg->buf,
							                                      msg->nFrames, message->time);
					}
					else
						error =
						    IFCALLRESULT(CHANNEL_RC_OK, client->rdpsnd->SendSamples, client->rdpsnd,
						                 msg->buf, msg->nFrames, msg->wTimestamp);
					if (CHANNEL_RC_OK != error)
					{
						shadow_device_add(devices, SD_SPEAKER_ERRORS, 1);
						client->encoder->audioFailed = TRUE;
					}
				}
				rdpsnd_server_context_unlock(client->rdpsnd);
			}

			break;
		}

		case SHADOW_MSG_OUT_AUDIO_OUT_VOLUME_ID:
		{
			const SHADOW_MSG_OUT_AUDIO_OUT_VOLUME* msg =
			    (const SHADOW_MSG_OUT_AUDIO_OUT_VOLUME*)message->wParam;

			if (client->activated && client->rdpsnd && client->rdpsnd->Activated &&
			    client->rdpsnd->selected_client_format < client->rdpsnd->num_client_formats)
			{
				const UINT error = IFCALLRESULT(CHANNEL_RC_OK, client->rdpsnd->SetVolume,
				                                client->rdpsnd, msg->left, msg->right);
				if (CHANNEL_RC_OK != error)
					client->encoder->audioFailed = TRUE;
			}

			break;
		}

		default:
			WLog_ERR(TAG, "Unknown message id: %" PRIu32 "", message->id);
			break;
	}

	shadow_client_free_queued_message(message);
	return 1;
}

/* Puts the queued channel data on the wire. The client thread and the sound thread both do it,
 * one at a time, so that the chunks of a channel keep their order. Only the client thread opens
 * channels (autoOpen). While a resize reactivation is in flight the data stays queued: it goes
 * once the client is active again (shadow_client_activate). */
WINPR_ATTR_NODISCARD
static BOOL shadow_client_drain_channels(rdpShadowClient* client, BOOL autoOpen)
{
	WINPR_ASSERT(client);

	ShadowScheduler* schedule = &client->encoder->perf.scheduler;
	const BOOL observe = InterlockedCompareExchange(&schedule->observe, 0, 0) != 0;
	const UINT64 begin = observe ? shadow_scheduler_clock() : 0;
	EnterCriticalSection(&client->vcmLock);
	const UINT64 acquired = observe ? shadow_scheduler_clock() : 0;
	const BOOL limited = InterlockedCompareExchange(&schedule->constrained, 0, 0) != 0;
	const BOOL rc = client->channelsHeld ||
	                WTSVirtualChannelManagerDrain(client->vcm, autoOpen, limited ? 32 : 0);
	const UINT64 end = observe && !client->channelsHeld ? shadow_scheduler_clock() : 0;
	LeaveCriticalSection(&client->vcmLock);
	if (observe)
		shadow_scheduler_channel(schedule, autoOpen, begin, acquired, end);
	return rc;
}

/* Sends the sound samples and volume as they come. On the client thread they waited for every
 * frame to be encoded first (40 to 120 ms a frame with AV2, its key frames 500 to 800 ms), and
 * the client ran dry: the sound crackled. */
static DWORD WINAPI shadow_client_sound_thread(LPVOID arg)
{
	rdpShadowClient* client = (rdpShadowClient*)arg;
	WINPR_ASSERT(client);
	wMessageQueue* queue = client->SoundQueue;
	WINPR_ASSERT(queue);
	BOOL warned = FALSE;
	BOOL broken = FALSE;
	ShadowScheduler* schedule = &client->encoder->perf.scheduler;
	shadow_scheduler_audio(schedule, TRUE);

	while (MessageQueue_Wait(queue))
	{
		wMessage message = WINPR_C_ARRAY_INIT;
		BOOL quit = FALSE;
		BOOL queued = FALSE;
		size_t batch = 0;

		while (MessageQueue_Peek(queue, &message, TRUE))
		{
			if (message.id == WMQ_QUIT)
			{
				quit = TRUE;
				break;
			}

			/* the connection is gone: drop the sound, the client thread ends the client */
			if (broken)
			{
				shadow_client_free_queued_message(&message);
				continue;
			}

			/* Serialize playback with format negotiation and channel replacement. */
			if (message.id == SHADOW_MSG_OUT_AUDIO_OUT_SAMPLES_ID && message.context == client)
				batch += ((const SHADOW_MSG_OUT_AUDIO_OUT_SAMPLES*)message.wParam)->nFrames;
			const BOOL timed = InterlockedCompareExchange(&schedule->observe, 0, 0) != 0;
			const UINT64 start = timed ? shadow_scheduler_clock() : 0;
			EnterCriticalSection(&client->vcmLock);
			const UINT64 acquired = timed ? shadow_scheduler_clock() : 0;
			const int rc = shadow_client_subsystem_process_message(client, &message);
			LeaveCriticalSection(&client->vcmLock);
			if (timed)
				shadow_scheduler_channel(schedule, FALSE, start, acquired, 0);
			if ((rc < 0) && !warned)
			{
				warned = TRUE;
				WLog_WARN(TAG, "sound: the samples or the volume could not be sent");
			}
			queued = TRUE;
			/* Submit one 20 ms quantum before consuming the rest of a burst.
			 * Leave the lock available for input and control messages. */
			if (batch >= 960)
				break;
		}

		/* A failed drain means the connection is gone. Draining on held the channel lock and
		 * wrote every chunk again into the dead transport, and the client thread waited for
		 * the lock instead of ending the client. */
		if (queued && !broken && !shadow_client_drain_channels(client, FALSE))
		{
			shadow_device_add(&client->encoder->perf.devices, SD_SPEAKER_ERRORS, 1);
			broken = TRUE;
			WLog_DBG(TAG, "sound: the channel data was not sent, no more sound for this client");
		}

		if (quit)
			break;
	}

	shadow_scheduler_audio(schedule, FALSE);
	ExitThread(0);
	return 0;
}

static void shadow_client_sound_thread_stop(rdpShadowClient* client)
{
	WINPR_ASSERT(client);

	if (!client->soundThread)
		return;

	/* fails only without memory; the thread uses the channels, so it must be gone anyway */
	if (!MessageQueue_PostQuit(client->SoundQueue, 0))
		WLog_ERR(TAG, "sound: cannot ask the sound thread to stop");
	(void)WaitForSingleObject(client->soundThread, INFINITE);
	(void)CloseHandle(client->soundThread);
	client->soundThread = nullptr;
}

/* A client that has never acknowledged a frame (and did not suspend the acknowledgements) still
 * gets one frame this often, so it is not frozen. A client that acknowledges is held at the limit:
 * one that stops reading for longer than TcpAckTimeout (9 s) is disconnected by TCP anyway. */
#define SHADOW_GFX_ACK_STALL_MS 2000u

/* GFX flow control: TRUE when this round's frame must wait. The server sent every damaged frame
 * however far the client was behind, and on a slow link the frames queued up in TCP for seconds:
 * the client showed old pictures, the sound and the pointer came late. Like xrdp, at most
 * maxInFlight frames go out without an acknowledgement; the damage of the rounds in between
 * waits in the client's region and goes out in one frame when an acknowledgement comes. */
WINPR_ATTR_NODISCARD
static BOOL shadow_client_gfx_must_wait(rdpShadowClient* client, const SHADOW_GFX_STATUS* status)
{
	WINPR_ASSERT(client);
	WINPR_ASSERT(status);
	rdpShadowEncoder* encoder = client->encoder;
	WINPR_ASSERT(encoder);

	if (!status->gfxOpened || !client->areGfxCapsReady ||
	    !freerdp_settings_get_bool(client->context.settings, FreeRDP_SupportGraphicsPipeline))
		return FALSE;

	if (WTSVirtualChannelManagerGraphicsPending(client->vcm) || shadow_performance_wait(encoder))
		return TRUE;
	if (!encoder->maxInFlight)
		return FALSE;
	/* 0 when the client suspended its acknowledgements */
	const UINT32 inFlight = shadow_encoder_inflight_frames(encoder);
	encoder->statsMaxInFlight = MAX(encoder->statsMaxInFlight, inFlight);
	if (inFlight < encoder->maxInFlight)
		return FALSE;

	const UINT64 now = GetTickCount64();
	if (now - encoder->lastAckTick >= SHADOW_GFX_ACK_STALL_MS)
	{
		if (!encoder->warnedNoAck)
		{
			encoder->warnedNoAck = TRUE;
			WLog_WARN(TAG,
			          "gfx: the client acknowledges no frame, one frame every %u ms (%" PRIu32
			          " in flight)",
			          SHADOW_GFX_ACK_STALL_MS, inFlight);
		}
		/* Bound the ledger even for a client which never resumes ACKs. */
		encoder->lastAckframeId = encoder->frameId - encoder->maxInFlight + 1;
		encoder->lastAckTick = now;
		return FALSE;
	}
	return TRUE;
}

/* the 5 s line for the flow control, at debug level */
static void shadow_client_gfx_stats(rdpShadowClient* client)
{
	WINPR_ASSERT(client);
	rdpShadowEncoder* encoder = client->encoder;
	WINPR_ASSERT(encoder);

	const UINT64 now = GetTickCount64();
	if (now - encoder->statsLogged < 5000)
		return;
	if (encoder->statsLogged != 0)
		WLog_DBG(TAG,
		         "gfx: at most %" PRIu32 " of %" PRIu32 " frames in flight, %" PRIu64
		         " round(s) waited",
		         encoder->statsMaxInFlight, encoder->maxInFlight, encoder->statsHeld);
	encoder->statsMaxInFlight = 0;
	encoder->statsHeld = 0;
	encoder->statsLogged = now;
}

/* How often the output a client has not taken yet is written on: nothing signals that its socket
 * takes more. */
#define SHADOW_OUTPUT_DRAIN_INTERVAL_MS 10u

/* A client that takes nothing is disconnected by TCP after TcpAckTimeout. One that takes a little
 * now and then is not, and what is no frame (sound, pointer, channel data) is still written for
 * it: when its output has not drained once in this time it is disconnected here. */
#define SHADOW_OUTPUT_BLOCKED_TIMEOUT_MS 30000u

/* Output flow control: TRUE when this round's frame must wait. The writes of a client do not wait
 * for the peer (see shadow_client_context_new), what the socket does not take stays in the output
 * buffer of the transport. No new frame is added to it until it is empty: the damage waits in the
 * client's region, as it does for the GFX flow control. */
WINPR_ATTR_NODISCARD
static BOOL shadow_client_output_blocked(rdpShadowClient* client)
{
	WINPR_ASSERT(client);
	freerdp_peer* peer = client->context.peer;
	WINPR_ASSERT(peer);
	WINPR_ASSERT(peer->IsWriteBlocked);

#if defined(WITH_RDPEUDP_SERVER)
	/* Route saturated UDP through the same damage and retry path as TCP.
	 * This also holds idle refinements until the graphics tunnel drains. */
	FreeRDP_UdpSendState sendState = WINPR_C_ARRAY_INIT;
	sendState.size = sizeof(sendState);
	if (freerdp_peer_get_udp_send_state(peer, &sendState) && sendState.writeBlocked)
		return TRUE;
#endif

	/* the sound thread writes with this lock: a write in progress looks like no output left */
	EnterCriticalSection(&client->vcmLock);
	const BOOL blocked = peer->IsWriteBlocked(peer);
	LeaveCriticalSection(&client->vcmLock);
	return blocked;
}

/* Writes on with the output the client has not taken yet. blockedSince: the tick since when
 * there has always been some left, 0 when there is none.
 *
 * @return FALSE when the client must be disconnected */
WINPR_ATTR_NODISCARD
static BOOL shadow_client_drain_output(rdpShadowClient* client, UINT64* blockedSince)
{
	WINPR_ASSERT(client);
	WINPR_ASSERT(blockedSince);
	freerdp_peer* peer = client->context.peer;
	WINPR_ASSERT(peer);
	WINPR_ASSERT(peer->DrainOutputBuffer);

	/* the lock: see shadow_client_output_blocked */
	EnterCriticalSection(&client->vcmLock);
	const int blocked = peer->DrainOutputBuffer(peer);
	LeaveCriticalSection(&client->vcmLock);
	if (blocked < 0)
	{
		WLog_ERR(TAG, "Failed to write the buffered output");
		return FALSE;
	}
	if (blocked == 0)
	{
		*blockedSince = 0;
		return TRUE;
	}

	const UINT64 now = GetTickCount64();
	if (*blockedSince == 0)
		*blockedSince = now;
	if (now - *blockedSince >= SHADOW_OUTPUT_BLOCKED_TIMEOUT_MS)
	{
		WLog_WARN(TAG, "the client did not take its output for %u ms, disconnecting",
		          SHADOW_OUTPUT_BLOCKED_TIMEOUT_MS);
		return FALSE;
	}
	return TRUE;
}

WINPR_ATTR_NODISCARD
static DWORD WINAPI shadow_client_thread(LPVOID arg)
{
	rdpShadowClient* client = (rdpShadowClient*)arg;
	BOOL rc = FALSE;
	DWORD status = 0;
	wMessage message = WINPR_C_ARRAY_INIT;
	wMessage pointerPositionMsg = WINPR_C_ARRAY_INIT;
	wMessage pointerAlphaMsg = WINPR_C_ARRAY_INIT;
	wMessage audioVolumeMsg = WINPR_C_ARRAY_INIT;
	HANDLE ChannelEvent = nullptr;
	void* UpdateSubscriber = nullptr;
	BOOL activeSubscription = FALSE;
#ifdef WITH_SHADOW_CAMERA
	x11ShadowCamera* camera = nullptr;
	BOOL cameraStarted = FALSE;
#endif
#ifdef WITH_SHADOW_TOUCH
	x11ShadowTouch* touch = nullptr;
	BOOL touchStarted = FALSE;
#endif
#ifdef WITH_SHADOW_LOCATION
	x11ShadowLocation* location = nullptr;
	BOOL locationStarted = FALSE;
#endif
#ifdef WITH_SHADOW_X11_DRIVES
	x11Drives* drives = nullptr;
#endif
	HANDLE UpdateEvent = nullptr;
	freerdp_peer* peer = nullptr;
	rdpContext* context = nullptr;
	rdpSettings* settings = nullptr;
	rdpShadowServer* server = nullptr;
	rdpShadowSubsystem* subsystem = nullptr;
	wMessageQueue* MsgQueue = nullptr;
	/* This should only be visited in client thread */
	SHADOW_GFX_STATUS gfxstatus = WINPR_C_ARRAY_INIT;
	BOOL dispTried = FALSE;
	UINT64 outputBlockedSince = 0;
	UINT64 nextChannelCheck = 0;
	rdpUpdate* update = nullptr;

	WINPR_ASSERT(client);

	MsgQueue = client->MsgQueue;
	WINPR_ASSERT(MsgQueue);

	server = client->server;
	WINPR_ASSERT(server);
	subsystem = server->subsystem;
	context = (rdpContext*)client;
	peer = context->peer;
	WINPR_ASSERT(peer);
	WINPR_ASSERT(peer->context);

	settings = peer->context->settings;
	WINPR_ASSERT(settings);

	peer->Capabilities = shadow_client_capabilities;
	peer->AdjustMonitorsLayout = shadow_client_adjust_monitors;
	peer->PostConnect = shadow_client_post_connect;
	peer->Activate = shadow_client_activate;
	peer->Logon = shadow_client_logon;
	shadow_input_register_callbacks(peer->context->input);

	if (!shadow_performance_transport(client))
		goto out;
	rc = peer->Initialize(peer);
	if (!rc)
		goto out;

	update = peer->context->update;
	WINPR_ASSERT(update);

	update->RefreshRect = shadow_client_refresh_rect;
	update->SuppressOutput = shadow_client_suppress_output;
	update->SurfaceFrameAcknowledge = shadow_client_surface_frame_acknowledge;

	if ((!client->vcm) || (!subsystem->updateEvent))
		goto out;

	ChannelEvent = WTSVirtualChannelManagerGetEventHandle(client->vcm);
	WINPR_ASSERT(ChannelEvent);

	rc = freerdp_settings_set_bool(settings, FreeRDP_UnicodeInput, TRUE);
	WINPR_ASSERT(rc);
	rc = freerdp_settings_set_bool(settings, FreeRDP_HasHorizontalWheel, TRUE);
	WINPR_ASSERT(rc);
	rc = freerdp_settings_set_bool(settings, FreeRDP_HasExtendedMouseEvent, TRUE);
	WINPR_ASSERT(rc);
	rc = freerdp_settings_set_bool(settings, FreeRDP_SupportMonitorLayoutPdu, TRUE);
	WINPR_ASSERT(rc);

	client->soundThread = CreateThread(nullptr, 0, shadow_client_sound_thread, client, 0, nullptr);
	if (!client->soundThread)
	{
		WLog_ERR(TAG, "Failed to start the sound thread");
		goto fail;
	}

	while (1)
	{
		HANDLE events[MAXIMUM_WAIT_OBJECTS] = WINPR_C_ARRAY_INIT;
		DWORD nCount = 0;

		/* The subsystem and all other clients wait until every subscriber has
		 * consumed the current frame. Only subscribe once the connection sequence
		 * is done: peer->CheckFileDescriptor blocks this thread during the TLS
		 * and NLA handshake for as long as the (not yet authenticated) peer wants,
		 * and before activation there is nothing to send anyway. */
		if (!UpdateSubscriber && client->activated)
		{
			UpdateSubscriber = shadow_multiclient_get_subscriber(subsystem->updateEvent);

			if (!UpdateSubscriber)
				goto fail;

			UpdateEvent = shadow_multiclient_getevent(UpdateSubscriber);
			WINPR_ASSERT(UpdateEvent);

			/* Never publish desktop resources before authenticated activation. */
			if (server->authentication && client->mayView && !client->inLobby)
			{
				if (subsystem->ClientActivated && !subsystem->ClientActivated(subsystem, client))
					goto fail;
				activeSubscription = TRUE;
				shadow_telemetry_connected(client->encoder);
				if (client->mayInteract && shadow_client_cliprdr_init(client) < 0)
					WLog_WARN(TAG, "Clipboard redirection unavailable");
#ifdef WITH_SHADOW_X11_DRIVES
				const char* mount = getenv("FREERDP_SHADOW_DRIVES");
				if (mount && client->mayInteract &&
				    (strcmp(mount, "1") == 0 || strcmp(mount, "rw") == 0))
					drives = x11_drives_start(client);
#endif
			}

			/* The full screen refresh requested by shadow_client_activate may
			 * already have been published without us, request it again */
			if (!shadow_client_refresh_request(client))
				goto fail;
		}

		if (UpdateEvent)
			events[nCount++] = UpdateEvent;
		{
			DWORD tmp = peer->GetEventHandles(peer, &events[nCount], 64 - nCount);

			if (tmp == 0)
			{
				WLog_ERR(TAG, "Failed to get FreeRDP transport event handles");
				goto fail;
			}

			nCount += tmp;
		}
		/* channel data held during a reactivation: its event would wake this loop for nothing */
		if (!client->channelsHeld)
			events[nCount++] = ChannelEvent;
		events[nCount++] = MessageQueue_Event(MsgQueue);

#if defined(CHANNEL_RDPGFX_SERVER)
		HANDLE gfxevent = rdpgfx_server_get_event_handle(client->rdpgfx);

		if (gfxevent)
			events[nCount++] = gfxevent;
#endif

		/* a frame that waits for an acknowledgement also goes out after a stall */
		rdpShadowEncoder* enc = client->encoder;
		shadow_performance_tick(enc);
		ShadowPerformance* perf = &enc->perf;
		if (perf->playback.preview)
		{
			const ShadowPredictiveLink* link = &perf->predictive.tcp;
			perf->playback.preview =
			    WTSVirtualChannelManagerGraphicsPending(client->vcm)
			        ? shadow_playback_preview(&perf->playback, &perf->devices, GetTickCount64(),
			                                  link->baseMs, enc->targetBitrate / 1000, link->queued)
			        : 0;
			WTSVirtualChannelManagerSetGraphicsPacing(client->vcm, perf->playback.preview);
		}
		const UINT64 due = perf->handoff.tiles ? perf->handoff.due
		                   : enc->perf.predictive.active && enc->perf.activity.regions
		                       ? enc->perf.activity.nextDetail
		                       : enc->perf.deadline;
		const UINT64 tick = GetTickCount64();
		const BOOL penActive = shadow_pen_active(enc, tick);
		DWORD timeout = enc->adaptive && client->activated ? 80 : INFINITE;
		if (enc->gfxHeld || perf->deferred ||
		    (perf->pending && tick >= due && !client->suppressOutput && !penActive))
			timeout = 4;
		/* Revisit omitted damage even when no further desktop event arrives.
		 * Coalesce attempts until the earliest allowed send time. */
		if (perf->activity.remaining && !client->suppressOutput)
		{
			const UINT64 bulk = perf->activity.nextBulk;
			timeout = MIN(timeout, bulk > tick ? (DWORD)MIN(bulk - tick, 80u) : 4u);
		}
		if (penActive)
			timeout = MIN(timeout, SHADOW_PEN_TAIL_MS);
		if (WTSVirtualChannelManagerGraphicsPending(client->vcm))
			timeout = MIN(timeout, 4u);
		if (client->rdpsnd)
			timeout = MIN(timeout, 100u);
		if (activeSubscription)
		{
			const DWORD telemetryTimeout = shadow_telemetry_tick(enc);
			timeout = MIN(timeout, telemetryTimeout);
		}
		timeout = MIN(timeout, shadow_client_autodetect_timeout(client));
		/* With a UDP tunnel on offer the channel manager is checked every second: it moves
		 * the channels to the tunnel once it has waited long enough for the client's answers
		 * to their creation, and nothing signals that moment. Use a deadline rather than
		 * WAIT_TIMEOUT: frequent frame or input events must not starve the check. */
		const BOOL udp = (freerdp_settings_get_uint32(settings, FreeRDP_MultitransportFlags) &
		                  SOFTSYNC_TCP_TO_UDP) != 0;
		if (udp && client->activated)
		{
			const UINT64 now = GetTickCount64();
			if (nextChannelCheck == 0)
				nextChannelCheck = now + 1000;
			const UINT64 left = (now < nextChannelCheck) ? nextChannelCheck - now : 0;
			if (left < timeout)
				timeout = (DWORD)left;
		}
		else if (udp && (timeout > 1000))
			timeout = 1000;
		/* Output the client has not taken yet is written on, now and again soon. Once it is
		 * gone the frame that waited for that goes out without another wait. */
		const BOOL outputBlocked = (outputBlockedSince != 0);
		if (!shadow_client_drain_output(client, &outputBlockedSince))
			goto fail;
		if (outputBlockedSince != 0)
			timeout = MIN(timeout, SHADOW_OUTPUT_DRAIN_INTERVAL_MS);
		else if (outputBlocked)
			timeout = 0;
		status = WaitForMultipleObjects(nCount, events, FALSE, timeout);

		if (status == WAIT_FAILED)
			goto fail;

		/* Rounds the subsystem dropped because this client did not take them in time (it waits a
		 * second for each): their damage is gone, so the whole screen goes again. */
		const UINT32 missed =
		    UpdateSubscriber ? shadow_multiclient_take_missed(UpdateSubscriber) : 0;
		if (missed > 0)
		{
			WLog_INFO(TAG,
			          "the client missed %" PRIu32 " update round(s), the whole screen goes again",
			          missed);
			shadow_client_mark_invalid(client, 0, nullptr);
			if (!shadow_client_refresh_request(client))
				goto fail;
		}

		const BOOL cpuBusy = perf->scheduler.pressure >= SS_BUSY;
		const BOOL resuming = perf->handoff.tiles != nullptr;
		BOOL earlyInput = perf->predictive.active || cpuBusy || resuming;
#ifdef WITH_SHADOW_TOUCH
		earlyInput |= touch != nullptr;
#endif
		earlyInput = earlyInput && client->activated;
		const UINT64 passStart = cpuBusy ? GetTickCount64() : 0;
		WINPR_ASSERT(peer->CheckFileDescriptor);
		if (earlyInput && !peer->CheckFileDescriptor(peer))
			goto fail;
		/* A continually animated pane can claim every eligible frame.
		 * Let a small, due detail batch compete before background damage.
		 * Never overtake input, transport backpressure or a layout change. */
		/* Even if each pass takes the entire slice, give stable text a
		 * bounded opportunity for repair as soon as input and sound allow. */
		const BOOL detailDue = !cpuBusy || passStart - perf->scheduler.detailTick >= 400;
		if (earlyInput && detailDue && enc->perf.pending && !enc->perf.activity.remaining &&
		    (resuming ? !enc->gfxHeld : enc->perf.activity.regions != nullptr) &&
		    !enc->perf.deferred &&
		    GetTickCount64() >= (resuming ? perf->handoff.due : enc->perf.activity.nextDetail) &&
		    GetTickCount64() - enc->perf.activity.lastKey >= 400 &&
		    InterlockedCompareExchange(&client->resizing, 0, 0) == SHADOW_LAYOUT_STABLE &&
		    !client->inLobby && client->mayView && !client->suppressOutput &&
		    gfxstatus.gfxSurfaceCreated && client->areGfxCapsReady &&
		    !shadow_client_output_blocked(client) &&
		    !shadow_client_gfx_must_wait(client, &gfxstatus) && !shadow_detail_idle(enc))
			goto fail;
		if (UpdateEvent && (WaitForSingleObject(UpdateEvent, 0) == WAIT_OBJECT_0))
		{
			void* round = UpdateSubscriber;
			/* The UpdateEvent means to start sending current frame. It is
			 * triggered from subsystem implementation and it should ensure
			 * that the screen and primary surface meta data (width, height,
			 * scanline, invalid region, etc) is not changed until it is reset
			 * (at shadow_multiclient_consume). As best practice, subsystem
			 * implementation should invoke shadow_subsystem_frame_update which
			 * triggers the event and then wait for completion */
			if (client->activated && !client->suppressOutput &&
			    InterlockedCompareExchange(&client->resizing, 0, 0) != SHADOW_LAYOUT_APPLYING)
			{
				/* Send screen update or resize to this client */

				/* Check resize */
				if (shadow_client_recalc_desktop_size(client))
				{
					if (shadow_client_gfx_can_reset(client, &gfxstatus))
					{
						/* the new size and this update's frame for it, in that order */
						if (!shadow_client_gfx_resize(client, &gfxstatus))
						{
							WLog_ERR(TAG, "Failed to resize the graphics pipeline");
							break;
						}
						if (!shadow_client_send_surface_update(client, &gfxstatus, &round))
						{
							WLog_ERR(TAG, "Failed to send surface update");
							break;
						}
						client->encoder->gfxHeld = FALSE;
					}
					/* Screen size changed, do resize */
					else if (!shadow_client_send_resize(client, &gfxstatus))
					{
						WLog_ERR(TAG, "Failed to send resize message");
						break;
					}
				}
				else if (shadow_client_output_blocked(client) ||
				         shadow_client_gfx_must_wait(client, &gfxstatus))
				{
					/* the client is behind: keep the damage for when it caught up */
					if (!shadow_client_no_surface_update(client, &gfxstatus))
					{
						WLog_ERR(TAG, "Failed to handle surface update");
						break;
					}
					client->encoder->gfxHeld = TRUE;
					client->encoder->statsHeld++;
				}
				else
				{
					/* Send frame */
					if (!shadow_client_send_surface_update(client, &gfxstatus, &round))
					{
						WLog_ERR(TAG, "Failed to send surface update");
						break;
					}
					client->encoder->gfxHeld = FALSE;
				}
			}
			else
			{
				/* Our client don't receive graphic updates. Just save the invalid region */
				if (!shadow_client_no_surface_update(client, &gfxstatus))
				{
					WLog_ERR(TAG, "Failed to handle surface update");
					break;
				}
			}

			/*
			 * The return value of shadow_multiclient_consume is whether or not
			 * the subscriber really consumes the event. It's not cared currently.
			 */
			if (round)
				(void)shadow_multiclient_consume(round);
		}

		if ((!earlyInput || (cpuBusy && GetTickCount64() - passStart >= 2)) &&
		    !peer->CheckFileDescriptor(peer))
		{
			WLog_ERR(TAG, "Failed to check FreeRDP file descriptor");
			goto fail;
		}

		if (!shadow_client_autodetect_poll(client))
		{
			WLog_ERR(TAG, "Failed to send an RTT Measure Request");
			goto fail;
		}

		if (client->activated &&
		    WTSVirtualChannelManagerIsChannelJoined(client->vcm, DRDYNVC_SVC_CHANNEL_NAME))
		{
			switch (WTSVirtualChannelManagerGetDrdynvcState(client->vcm))
			{
				/* Dynamic channel status may have been changed after processing */
				case DRDYNVC_STATE_NONE:

					/* Call this routine to Initialize drdynvc channel */
					if (!shadow_client_drain_channels(client, TRUE))
					{
						WLog_ERR(TAG, "Failed to initialize drdynvc channel");
						goto fail;
					}

					break;

				case DRDYNVC_STATE_READY:
#ifdef WITH_SHADOW_TOUCH
					if (!touchStarted && server->authentication && client->mayView &&
					    client->mayInteract && !client->inLobby)
					{
						touchStarted = TRUE;
						touch = x11_touch_start(client);
					}
#endif
#ifdef WITH_SHADOW_CAMERA
					if (!cameraStarted && server->authentication && client->mayView &&
					    client->mayInteract && !client->inLobby)
					{
						cameraStarted = TRUE;
						camera = x11_camera_start(client);
					}
#endif
#ifdef WITH_SHADOW_LOCATION
					if (!locationStarted && server->authentication && client->mayView &&
					    client->mayInteract && !client->inLobby)
					{
						locationStarted = TRUE;
						location = x11_location_start(client);
					}
#endif
#if defined(CHANNEL_AUDIN_SERVER)
					if (client->audin && !IFCALLRESULT(TRUE, client->audin->IsOpen, client->audin))
					{
						if (!IFCALLRESULT(FALSE, client->audin->Open, client->audin))
						{
							WLog_ERR(TAG, "Failed to initialize audin channel");
							goto fail;
						}
					}
#endif

					/* Without it the client only keeps the size it connected with */
					if (client->disp && !dispTried)
					{
						dispTried = TRUE;
						if (client->disp->Open(client->disp) != CHANNEL_RC_OK)
							WLog_WARN(TAG, "Failed to open Display Control");
					}

					/* Init RDPGFX dynamic channel */
					if (freerdp_settings_get_bool(settings, FreeRDP_SupportGraphicsPipeline) &&
					    client->rdpgfx && !gfxstatus.gfxOpened)
					{
						client->rdpgfx->FrameAcknowledge = shadow_client_rdpgfx_frame_acknowledge;
						client->rdpgfx->CapsAdvertise = shadow_client_rdpgfx_caps_advertise;

						if (!client->rdpgfx->Open(client->rdpgfx))
						{
							WLog_WARN(TAG, "Failed to open GraphicsPipeline");
							if (!freerdp_settings_set_bool(settings,
							                               FreeRDP_SupportGraphicsPipeline, FALSE))
								goto fail;
						}
						else
						{
							gfxstatus.gfxOpened = TRUE;
							WLog_INFO(TAG, "Gfx Pipeline Opened");
						}
					}

					break;

				default:
					break;
			}
		}

		const UINT64 now = GetTickCount64();
		const BOOL channelCheckDue =
		    udp && client->activated && (nextChannelCheck != 0) && (now >= nextChannelCheck);
		if ((WaitForSingleObject(ChannelEvent, 0) == WAIT_OBJECT_0) || channelCheckDue ||
		    WTSVirtualChannelManagerGraphicsPending(client->vcm))
		{
			if (!shadow_client_drain_channels(client, TRUE))
			{
				WLog_ERR(TAG, "WTSVirtualChannelManagerCheckFileDescriptor failure");
				goto fail;
			}
			if (udp && client->activated)
				nextChannelCheck = now + 1000;
		}

		EnterCriticalSection(&client->vcmLock);
		if (client->encoder->audioFailed)
		{
			client->encoder->audioFailed = FALSE;
			shadow_client_rdpsnd_failed(client);
		}
		shadow_client_rdpsnd_tick(client);
		LeaveCriticalSection(&client->vcmLock);
#if defined(CHANNEL_RDPGFX_SERVER)
		if (gfxevent)
		{
			if (WaitForSingleObject(gfxevent, 0) == WAIT_OBJECT_0)
			{
				const UINT error = rdpgfx_server_handle_messages(client->rdpgfx);
				if (error != CHANNEL_RC_OK)
					goto fail;
			}
		}
#endif

		/* an acknowledgement (or a stall), or the output that drained, let the waiting damage
		 * go: one frame of the surface as it is now, not the frames that were skipped */
		const LONG layoutPhase = InterlockedCompareExchange(&client->resizing, 0, 0);
		if (layoutPhase != SHADOW_LAYOUT_APPLYING &&
		    (client->encoder->gfxHeld || enc->perf.deferred ||
		     (enc->perf.activity.remaining && GetTickCount64() >= enc->perf.activity.nextBulk)) &&
		    client->activated && !client->suppressOutput && !shadow_client_output_blocked(client) &&
		    !shadow_client_gfx_must_wait(client, &gfxstatus))
		{
			if (!shadow_client_send_surface_update(client, &gfxstatus, nullptr))
			{
				WLog_ERR(TAG, "Failed to send surface update");
				goto fail;
			}
			client->encoder->gfxHeld = FALSE;
		}
		if (client->activated)
			shadow_client_gfx_stats(client);
		if ((!cpuBusy || GetTickCount64() - passStart < 4) && layoutPhase == SHADOW_LAYOUT_STABLE &&
		    enc->perf.pending && !enc->perf.activity.remaining && client->activated &&
		    !client->inLobby && client->mayView && !client->suppressOutput && !enc->gfxHeld &&
		    gfxstatus.gfxSurfaceCreated && client->areGfxCapsReady && !enc->perf.deferred &&
		    !shadow_client_output_blocked(client) &&
		    !shadow_client_gfx_must_wait(client, &gfxstatus) && !shadow_detail_idle(enc))
			goto fail;

		if (WaitForSingleObject(MessageQueue_Event(MsgQueue), 0) == WAIT_OBJECT_0)
		{
			/* Drain messages. Pointer update could be accumulated. */
			pointerPositionMsg.id = 0;
			pointerPositionMsg.Free = nullptr;
			pointerAlphaMsg.id = 0;
			pointerAlphaMsg.Free = nullptr;
			audioVolumeMsg.id = 0;
			audioVolumeMsg.Free = nullptr;

			while (MessageQueue_Peek(MsgQueue, &message, TRUE))
			{
				if (message.id == WMQ_QUIT)
				{
					break;
				}

				switch (message.id)
				{
					case SHADOW_MSG_OUT_POINTER_POSITION_UPDATE_ID:
						/* Abandon previous message */
						shadow_client_free_queued_message(&pointerPositionMsg);
						pointerPositionMsg = message;
						break;

					case SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE_ID:
						/* Abandon previous message */
						shadow_client_free_queued_message(&pointerAlphaMsg);
						pointerAlphaMsg = message;
						break;

					case SHADOW_MSG_OUT_AUDIO_OUT_VOLUME_ID:
						/* Abandon previous message */
						shadow_client_free_queued_message(&audioVolumeMsg);
						audioVolumeMsg = message;
						break;

					default:
						if (!shadow_client_subsystem_process_message(client, &message))
							goto fail;
						break;
				}
			}

			if (message.id == WMQ_QUIT)
			{
				/* Release stored message */
				shadow_client_free_queued_message(&pointerPositionMsg);
				shadow_client_free_queued_message(&pointerAlphaMsg);
				shadow_client_free_queued_message(&audioVolumeMsg);
				goto fail;
			}
			else
			{
				/* Process accumulated messages if needed */
				if (pointerPositionMsg.id)
				{
					if (!shadow_client_subsystem_process_message(client, &pointerPositionMsg))
						goto fail;
				}

				if (pointerAlphaMsg.id)
				{
					if (!shadow_client_subsystem_process_message(client, &pointerAlphaMsg))
						goto fail;
				}

				if (audioVolumeMsg.id)
				{
					if (!shadow_client_subsystem_process_message(client, &audioVolumeMsg))
						goto fail;
				}
			}
		}
	}

fail:
	/* A broken link may first surface in a frame write during the repaint,
	 * before the next read. Preserve the same reconnect grace in both cases. */
	client->transportLost =
	    activeSubscription && !client->context.disconnectUltimatum &&
	    freerdp_get_last_error(&client->context) == FREERDP_ERROR_CONNECT_TRANSPORT_FAILED;

	/* This thread never consumes another frame once it enters teardown. Release
	 * its subscriber before channel shutdown: shutdown writes may block on a
	 * stalled peer, and keeping the subscription would make every frame round
	 * wait for a client that can no longer consume it. */
	if (activeSubscription && subsystem->ClientDeactivated)
		subsystem->ClientDeactivated(subsystem, client);
	if (UpdateSubscriber)
	{
		shadow_multiclient_release_subscriber(UpdateSubscriber);
		UpdateSubscriber = nullptr;
	}

	/* Finish outstanding geometry work before releasing input devices. */
	if (client->dynamicPeer)
		shadow_client_disp_uninit(client);
#ifdef WITH_SHADOW_TOUCH
	x11_touch_stop(touch);
#endif
	/* Don't retain the user's display through potentially slow drive unmounts
	 * or media shutdown. The out path also handles early handshake failures. */
	if (client->dynamicPrepared)
	{
		if (!shadow_input_release_keys(client) || !shadow_input_release_buttons(client))
			WLog_WARN(TAG, "Incomplete input release before display restoration");
		shadow_dynamic_disconnect(client);
		client->dynamicPrepared = FALSE;
	}
	/* Stop the sound thread before closing its channels. */
	shadow_client_sound_thread_stop(client);
#ifdef WITH_SHADOW_LOCATION
	x11_location_stop(location);
#endif
#ifdef WITH_SHADOW_CAMERA
	x11_camera_stop(camera);
#endif
#ifdef WITH_SHADOW_X11_DRIVES
	x11_drives_stop(drives);
#endif

	/* Free channels early because we establish channels in post connect */
#if defined(CHANNEL_AUDIN_SERVER)
	if (client->audin && !IFCALLRESULT(TRUE, client->audin->IsOpen, client->audin))
	{
		if (!IFCALLRESULT(FALSE, client->audin->Close, client->audin))
		{
			WLog_WARN(TAG, "AUDIN shutdown failure!");
		}
	}
#endif

	if (gfxstatus.gfxOpened)
	{
		if (gfxstatus.gfxSurfaceCreated)
		{
			if (!shadow_client_rdpgfx_release_surface(client))
				WLog_WARN(TAG, "GFX release surface failure!");
		}

		WINPR_ASSERT(client->rdpgfx);
		WINPR_ASSERT(client->rdpgfx->Close);
		rc = client->rdpgfx->Close(client->rdpgfx);
		WINPR_ASSERT(rc);
	}

	shadow_client_channels_free(client);

	if (activeSubscription)
	{
		shadow_telemetry_disconnected(client->encoder);
		shadow_scheduler_reset(client->encoder);
	}

	if (peer->connected && subsystem->ClientDisconnect)
	{
		subsystem->ClientDisconnect(subsystem, client);
	}

out:
	/* however the client went, no key or button it held stays down on the shared desktop */
	if (!shadow_input_release_keys(client))
		WLog_WARN(TAG, "not every key the client held could be released");
	if (!shadow_input_release_buttons(client))
		WLog_WARN(TAG, "not every mouse button the client held could be released");
	shadow_dynamic_disconnect(client);
	WINPR_ASSERT(peer->Disconnect);
	peer->Disconnect(peer);
	freerdp_peer_context_free(peer);
	freerdp_peer_free(peer);
	ExitThread(0);
	return 0;
}

BOOL shadow_client_accepted(freerdp_listener* listener, freerdp_peer* peer)
{
	rdpShadowClient* client = nullptr;
	rdpShadowServer* server = nullptr;

	if (!listener || !peer)
		return FALSE;

	server = (rdpShadowServer*)listener->info;
	WINPR_ASSERT(server);

	peer->ContextExtra = (void*)server;
	peer->ContextSize = sizeof(rdpShadowClient);
	peer->ContextNew = shadow_client_context_new;
	peer->ContextFree = shadow_client_context_free;

	/* Context creation transfers ownership to the transport and clears peer->sockfd.
	 * Borrow its descriptor for TCP_INFO only during this connection. */
	const int acceptedFd = peer->sockfd;
	if (!freerdp_peer_context_new_ex(peer, server->settings))
		return FALSE;

	client = (rdpShadowClient*)peer->context;
	WINPR_ASSERT(client);

	client->dynamicPeer = listener != server->listener;
	client->encoder->perf.tcpFd = acceptedFd;
#if defined(WITH_RDPEUDP_SERVER)
	FreeRDP_UdpPeerCallbacks callbacks = WINPR_C_ARRAY_INIT;
	callbacks.size = sizeof(callbacks);
	callbacks.WriteUnblocked = shadow_client_udp_write_unblocked;
	if (!freerdp_peer_set_udp_callbacks(peer, &callbacks, client))
	{
		freerdp_peer_context_free(peer);
		return FALSE;
	}
#endif

	/* The client thread owns peer and its context (client) from the moment it exists and
	 * frees both when the connection ends: do not touch either of them after this call. */
	/* The client thread runs the GFX encoders, and some of them (libavm's AV2 bitstream packer, for
	 * one) need more stack than the 512 KiB a secondary thread gets by default on macOS. Ask for
	 * the 8 MiB a Linux thread usually gets; on Windows it is only reserved, not committed. */
	HANDLE hThread = CreateThread(nullptr, SHADOW_CLIENT_THREAD_STACK_SIZE, shadow_client_thread,
	                              client, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
	if (!hThread)
	{
		freerdp_peer_context_free(peer);
		return FALSE;
	}

	/* Close the thread handle to make it detached. */
	(void)CloseHandle(hThread);

	return TRUE;
}

static void shadow_msg_out_addref(wMessage* message)
{
	SHADOW_MSG_OUT* msg = nullptr;

	WINPR_ASSERT(message);
	msg = (SHADOW_MSG_OUT*)message->wParam;
	WINPR_ASSERT(msg);

	InterlockedIncrement(&(msg->refCount));
}

static void shadow_msg_out_release(wMessage* message)
{
	SHADOW_MSG_OUT* msg = nullptr;

	WINPR_ASSERT(message);
	msg = (SHADOW_MSG_OUT*)message->wParam;
	WINPR_ASSERT(msg);

	if (InterlockedDecrement(&(msg->refCount)) <= 0)
	{
		IFCALL(msg->Free, message->id, msg);
	}
}

WINPR_ATTR_NODISCARD
static BOOL shadow_client_dispatch_msg(rdpShadowClient* client, wMessage* message)
{
	if (!client || !message)
		return FALSE;

	/* Add reference when it is posted */
	shadow_msg_out_addref(message);

	/* the sound has a thread of its own: see shadow_client_sound_thread */
	wMessageQueue* queue = client->MsgQueue;
	if ((message->id == SHADOW_MSG_OUT_AUDIO_OUT_SAMPLES_ID) ||
	    (message->id == SHADOW_MSG_OUT_AUDIO_OUT_VOLUME_ID))
		queue = client->SoundQueue;

	WINPR_ASSERT(queue);
	if (MessageQueue_Dispatch(queue, message))
		return TRUE;
	else
	{
		/* Release the reference since post failed */
		shadow_msg_out_release(message);
		return FALSE;
	}
}

BOOL shadow_client_post_msg(rdpShadowClient* client, void* context, UINT32 type,
                            SHADOW_MSG_OUT* msg, void* lParam)
{
	wMessage message = WINPR_C_ARRAY_INIT;
	message.context = context;
	message.id = type;
	message.wParam = (void*)msg;
	message.lParam = lParam;
	message.Free = shadow_msg_out_release;
	return shadow_client_dispatch_msg(client, &message);
}

int shadow_client_boardcast_msg(rdpShadowServer* server, void* context, UINT32 type,
                                SHADOW_MSG_OUT* msg, void* lParam)
{
	wMessage message = WINPR_C_ARRAY_INIT;
	int count = 0;

	WINPR_ASSERT(server);
	WINPR_ASSERT(msg);

	message.context = context;
	message.id = type;
	message.wParam = (void*)msg;
	message.lParam = lParam;
	message.Free = shadow_msg_out_release;
	/* First add reference as we reference it in this function.
	 * Therefore it would not be free'ed during post. */
	shadow_msg_out_addref(&message);

	WINPR_ASSERT(server->clients);
	ArrayList_Lock(server->clients);

	for (size_t index = 0; index < ArrayList_Count(server->clients); index++)
	{
		rdpShadowClient* client = (rdpShadowClient*)ArrayList_GetItem(server->clients, index);

		if (shadow_client_dispatch_msg(client, &message))
		{
			count++;
		}
	}

	ArrayList_Unlock(server->clients);
	/* Release the reference for this function */
	shadow_msg_out_release(&message);
	return count;
}

int shadow_client_boardcast_quit(rdpShadowServer* server, int nExitCode)
{
	wMessageQueue* queue = nullptr;
	int count = 0;

	WINPR_ASSERT(server);
	WINPR_ASSERT(server->clients);

	ArrayList_Lock(server->clients);

	for (size_t index = 0; index < ArrayList_Count(server->clients); index++)
	{
		queue = ((rdpShadowClient*)ArrayList_GetItem(server->clients, index))->MsgQueue;

		if (MessageQueue_PostQuit(queue, nExitCode))
		{
			count++;
		}
	}

	ArrayList_Unlock(server->clients);
	return count;
}
