/* FreeRDP X11 Shadow: one MS-RDPEL base position per local request.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <winpr/synch.h>
#include <winpr/sysinfo.h>
#include <winpr/thread.h>
#include <freerdp/channels/location.h>
#include <freerdp/channels/wtsvc.h>
#include <freerdp/log.h>
#include <freerdp/utils/encoded_types.h>

#include "x11_geolocation.h"
#include "x11_location.h"

#define TAG SERVER_TAG("shadow.x11.location")
#define LOCATION_POLL_MS 150
#define LOCATION_TIMEOUT_MS 18000
#define LOCATION_MAX_PDU (LOCATION_HEADER_SIZE + 25)

struct x11_shadow_location
{
	DWORD session;
	HANDLE stop;
	HANDLE thread;
};

static BOOL query_channel(HANDLE channel, WTS_VIRTUAL_CLASS type, void* value, size_t size)
{
	DWORD bytes = 0;
	void* data = nullptr;
	if (!WTSVirtualChannelQuery(channel, type, &data, &bytes))
		return FALSE;
	const BOOL valid = data && bytes == size;
	if (valid)
		memcpy(value, data, size);
	WTSFreeMemory(data);
	return valid;
}

static BOOL send_server_ready(HANDLE channel)
{
	BYTE packet[LOCATION_HEADER_SIZE + 8];
	wStream storage = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&storage, packet, sizeof(packet));
	Stream_Write_UINT16(s, PDUTYPE_SERVER_READY);
	Stream_Write_UINT32(s, sizeof(packet));
	Stream_Write_UINT32(s, RDPLOCATION_PROTOCOL_VERSION_200);
	Stream_Write_UINT32(s, 0); /* reserved flags */
	ULONG written = 0;
	return WTSVirtualChannelWrite(channel, (PCHAR)packet, sizeof(packet), &written) &&
	       written == sizeof(packet);
}

static const char* read_pdu(HANDLE channel, wStream* stream, UINT16* type)
{
	ULONG length = 0;
	ULONG bytes = 0;
	if (!WTSVirtualChannelRead(channel, 0, nullptr, 0, &length))
		return "client closed the channel";
	if (length < LOCATION_HEADER_SIZE || length > Stream_Capacity(stream))
		return "invalid message size";
	Stream_ResetPosition(stream);
	if (!WTSVirtualChannelRead(channel, 0, Stream_BufferAs(stream, char), length, &bytes) ||
	    bytes != length || !Stream_SetLength(stream, length))
		return "incomplete message";
	*type = Stream_Get_UINT16(stream);
	return Stream_Get_UINT32(stream) == length ? nullptr : "incorrect message length";
}

static BOOL read_client_ready(wStream* s)
{
	const size_t size = Stream_GetRemainingLength(s);
	if (size != 4 && size != 8)
		return FALSE;
	const UINT32 version = Stream_Get_UINT32(s);
	return version == RDPLOCATION_PROTOCOL_VERSION_100 ||
	       version == RDPLOCATION_PROTOCOL_VERSION_200;
}

/* MS-RDPEL 2.2.2.3. Only deliver degrees and horizontal accuracy in metres.
 * Older clients can omit accuracy. Preserve that distinction in the result. */
static BOOL read_base_location(wStream* s, double* latitude, double* longitude, double* accuracy)
{
	INT32 altitude = 0;
	if (!freerdp_read_four_byte_float(s, latitude) || !freerdp_read_four_byte_float(s, longitude) ||
	    !freerdp_read_four_byte_signed_integer(s, &altitude))
		return FALSE;
	if (!isfinite(*latitude) || fabs(*latitude) > 90 || !isfinite(*longitude) ||
	    fabs(*longitude) > 180)
		return FALSE;

	*accuracy = -1.0;
	if (Stream_GetRemainingLength(s) == 0)
		return TRUE;
	double ignored = 0;
	if (!freerdp_read_four_byte_float(s, &ignored) || !freerdp_read_four_byte_float(s, &ignored) ||
	    !freerdp_read_four_byte_float(s, accuracy) || Stream_GetRemainingLength(s) != 1 ||
	    Stream_Get_UINT8(s) > LOCATIONSOURCE_GNSS)
		return FALSE;
	return isfinite(*accuracy) && *accuracy >= 0.0 && *accuracy <= 40075017.0;
}

static BOOL wanted(const x11ShadowLocation* location, x11Geolocation* geo)
{
	return WaitForSingleObject(location->stop, 0) == WAIT_TIMEOUT && x11_geolocation_wanted(geo);
}

/* Report protocol stages only. Keep payloads and coordinates out of diagnostics. */
static const char* request_position(const x11ShadowLocation* location, x11Geolocation* geo,
                                    HANDLE channel, INT32* status)
{
	/* LocationServerContext hides the DVC handle. Poll this channel directly
	 * so a refusal is local and the camera's VCM creation callback stays intact. */
	const UINT64 start = GetTickCount64();
	BOOL ready = FALSE;
	while (!ready)
	{
		if (!query_channel(channel, WTSVirtualChannelReady, &ready, sizeof(ready)))
		{
			if (query_channel(channel, WTSVirtualChannelOpenStatus, status, sizeof(*status)) &&
			    *status < 0)
				return "client refused the channel";
			return "channel closed during setup";
		}
		if (GetTickCount64() - start >= LOCATION_TIMEOUT_MS)
			return "channel open timed out";
		if (!ready && (WaitForSingleObject(location->stop, LOCATION_POLL_MS) != WAIT_TIMEOUT ||
		               !x11_geolocation_wanted(geo)))
			return "cancelled";
	}
	HANDLE events[2] = { location->stop, nullptr };
	if (!wanted(location, geo))
		return "cancelled";
	if (!query_channel(channel, WTSVirtualEventHandle, &events[1], sizeof(events[1])) ||
	    !events[1] || !send_server_ready(channel))
		return "could not send ServerReady";

	BYTE packet[LOCATION_MAX_PDU];
	wStream storage = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&storage, packet, sizeof(packet));
	BOOL clientReady = FALSE;
	BOOL unexpected = FALSE;
	while (GetTickCount64() - start < LOCATION_TIMEOUT_MS)
	{
		const DWORD rc = WaitForMultipleObjects(ARRAYSIZE(events), events, FALSE, LOCATION_POLL_MS);
		if ((rc != WAIT_OBJECT_0 + 1 && rc != WAIT_TIMEOUT) || !wanted(location, geo))
			return "cancelled";
		if (rc == WAIT_TIMEOUT)
			continue;
		UINT16 type = 0;
		const char* error = read_pdu(channel, s, &type);
		if (error)
			return error;
		if (type != (clientReady ? PDUTYPE_BASE_LOCATION3D : PDUTYPE_CLIENT_READY))
		{
			/* Ignore out-of-order messages. Never apply a delta without a base. */
			unexpected = TRUE;
			continue;
		}
		if (!clientReady)
		{
			if (!read_client_ready(s))
				return "invalid ClientReady";
			clientReady = TRUE;
			unexpected = FALSE;
			continue;
		}

		/* A delta cannot establish a position on a new channel. Close after
		 * the first base fix and never carry coordinates across requests. */
		double latitude = 0;
		double longitude = 0;
		double accuracy = 0;
		if (!read_base_location(s, &latitude, &longitude, &accuracy))
			return "invalid base location";
		if (!wanted(location, geo))
			return "cancelled";
		x11_geolocation_publish(geo, latitude, longitude, accuracy);
		return nullptr;
	}
	if (unexpected)
		return clientReady ? "expected a base location" : "expected ClientReady";
	return clientReady ? "first fix timed out" : "ClientReady timed out";
}

static DWORD WINAPI location_thread(LPVOID arg)
{
	const x11ShadowLocation* location = arg;
	x11Geolocation* geo = x11_geolocation_new();
	if (!geo)
		return 0;
	const char* last = "";
	INT32 lastStatus = 0;
	while (WaitForSingleObject(location->stop, LOCATION_POLL_MS) == WAIT_TIMEOUT)
	{
		if (!x11_geolocation_wanted(geo))
			continue;
		HANDLE channel = WTSVirtualChannelOpenEx(location->session, LOCATION_DVC_CHANNEL_NAME,
		                                         WTS_CHANNEL_OPTION_DYNAMIC);
		INT32 status = 0;
		const char* error =
		    channel ? request_position(location, geo, channel, &status) : "channel creation failed";
		if (error)
			x11_geolocation_unavailable(geo);
		if (channel)
			(void)WTSVirtualChannelClose(channel);
		const char* result = error ? error : "fix received";
		if ((status != lastStatus) || (strcmp(last, result) != 0))
		{
			if (status)
				WLog_INFO(TAG, "Location %s (0x%08" PRIx32 ")", result, (UINT32)status);
			else
				WLog_INFO(TAG, "Location %s", result);
			last = result;
			lastStatus = status;
		}
	}
	x11_geolocation_free(geo);
	return 0;
}

x11ShadowLocation* x11_location_start(rdpShadowClient* client)
{
	const char* enabled = getenv("FREERDP_SHADOW_LOCATION");
	if (!enabled || strcmp(enabled, "1") || !client || !client->server ||
	    !client->server->authentication || !client->activated || !client->mayView ||
	    !client->mayInteract || client->inLobby || !client->vcm)
		return nullptr;

	LPSTR session = nullptr;
	DWORD bytes = 0;
	if (!WTSQuerySessionInformationA(client->vcm, WTS_CURRENT_SESSION, WTSSessionId, &session,
	                                 &bytes))
		return nullptr;
	x11ShadowLocation* location = nullptr;
	if (session && bytes == sizeof(DWORD))
		location = calloc(1, sizeof(*location));
	if (location)
		memcpy(&location->session, session, sizeof(location->session));
	WTSFreeMemory(session);
	if (!location)
		return nullptr;
	location->stop = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	if (location->stop)
		location->thread = CreateThread(nullptr, 0, location_thread, location, 0, nullptr);
	if (!location->thread)
	{
		x11_location_stop(location);
		return nullptr;
	}
	return location;
}

void x11_location_stop(x11ShadowLocation* location)
{
	if (!location)
		return;
	if (location->thread)
	{
		(void)SetEvent(location->stop);
		(void)WaitForSingleObject(location->thread, INFINITE);
		(void)CloseHandle(location->thread);
	}
	if (location->stop)
		(void)CloseHandle(location->stop);
	free(location);
}
