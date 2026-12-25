/* SPDX-License-Identifier: Apache-2.0 */
/* Replay single-monitor DISP updates through the parser and Shadow worker
 * with a deterministic clock. No real RDP, display or sleeps. */
#undef NDEBUG
#include <assert.h>
#include "../../../channels/disp/server/disp_main.c"
#undef TAG
#include "../shadow_dynamic.h"

typedef struct
{
	UINT64 at;
	UINT32 width, height, orientation;
} Layout;

static const Layout requests[] = {
	/* A client retrying every 100 ms must not starve the first resize. */
	{ 0, 1976, 2752, 90 },
	{ 100, 1976, 2752, 90 },
	{ 200, 1976, 2752, 90 },
	{ 249, 1976, 2752, 999 },
	/* Invalid orientation is ignored. The channel still accepts the next layout. */
	{ 300, 2752, 1976, 45 },
	{ 600, 1976, 2752, 0 },
	/* The last of several quick changes wins, even on the deadline. */
	{ 900, 2752, 1976, 180 },
	{ 990, 1976, 2752, 90 },
	{ 1240, 1976, 2752, 270 },
	{ 1500, 2752, 1976, 180 },
	/* FreeRDP Android sends the new viewport even if its angle stays zero. */
	{ 1800, 2400, 1080, 0 },
	{ 2100, 1080, 2400, 0 },
	{ 2400, 2400, 1080, 0 },
};
static const Layout expected[] = {
	{ 250, 1976, 2752, 90 },   { 550, 2752, 1976, UINT32_MAX }, { 850, 1976, 2752, 0 },
	{ 1490, 1976, 2752, 270 }, { 1750, 2752, 1976, 180 },
	{ 2050, 2400, 1080, 0 },
	{ 2350, 1080, 2400, 0 },
	{ 2650, 2400, 1080, 0 },
};
static size_t sent, applied;
static UINT64 nowMs;
static DispServerContext channel;

static void send_layout(const Layout* layout)
{
	BYTE data[8 + DISPLAY_CONTROL_MONITOR_LAYOUT_SIZE] = { 0 };
	wStream stream = { 0 };
	wStream* s = Stream_StaticInit(&stream, data, sizeof(data));
	assert(s);
	Stream_Write_UINT32(s, DISPLAY_CONTROL_MONITOR_LAYOUT_SIZE);
	Stream_Write_UINT32(s, 1);
	Stream_Write_UINT32(s, DISPLAY_CONTROL_MONITOR_PRIMARY);
	Stream_Zero(s, 8); /* origin */
	Stream_Write_UINT32(s, layout->width);
	Stream_Write_UINT32(s, layout->height);
	Stream_Zero(s, 8); /* physical size unspecified */
	Stream_Write_UINT32(s, layout->orientation);
	Stream_Write_UINT32(s, 100);
	Stream_Write_UINT32(s, 100);
	Stream_ResetPosition(s);
	assert(disp_recv_display_control_monitor_layout_pdu(s, &channel) == CHANNEL_RC_OK);
}

static DWORD next_event(DWORD count, const HANDLE* events, BOOL all, DWORD wait)
{
	assert(count == 2 && !all && wait);
	const UINT64 deadline = (wait == INFINITE) ? UINT64_MAX : nowMs + wait;
	while (sent < ARRAYSIZE(requests) && requests[sent].at <= deadline)
	{
		nowMs = requests[sent].at;
		send_layout(&requests[sent++]);
		if (nowMs == deadline)
			return WAIT_TIMEOUT; /* incoming change races with the timeout */
		if (WaitForSingleObject(events[1], 0) == WAIT_OBJECT_0)
			return WAIT_OBJECT_0 + 1;
	}
	if (wait == INFINITE)
		return WAIT_OBJECT_0; /* stop */
	nowMs = deadline;
	return WAIT_TIMEOUT;
}

ShadowDynamicStats shadow_dynamic_stats(const rdpShadowServer* server)
{
	WINPR_UNUSED(server);
	return (ShadowDynamicStats){ .pending = FALSE };
}

BOOL shadow_dynamic_layout(rdpShadowClient* client, UINT32 w, UINT32 h, UINT32 orientation)
{
	assert(client->dynamicPeer && applied < ARRAYSIZE(expected));
	const Layout* layout = &expected[applied++];
	assert(nowMs == layout->at && w == layout->width && h == layout->height);
	assert(orientation == layout->orientation);
	return TRUE;
}

#undef GetTickCount64
#define GetTickCount64() nowMs
#define WaitForMultipleObjects next_event
#include "../shadow_disp.c"

int main(void)
{
	rdpShadowSubsystem sub = { 0 };
	rdpShadowClient client = { .dynamicPeer = TRUE, .mayInteract = TRUE, .subsystem = &sub };
	ShadowDisp sd = { .client = &client };
	channel.custom = &sd;
	channel.MaxNumMonitors = 1;
	channel.DispMonitorLayout = shadow_disp_monitor_layout;
	InitializeCriticalSection(&sd.lock);
	sd.event = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	assert(sd.event);
	assert(shadow_disp_thread(&sd) == 0);
	assert(sd.received == ARRAYSIZE(requests) && sd.applied == ARRAYSIZE(expected));
	assert(applied == sd.applied && !sd.pending);
	assert(CloseHandle(sd.event));
	DeleteCriticalSection(&sd.lock);
	return 0;
}
