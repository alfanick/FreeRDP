/* SPDX-License-Identifier: Apache-2.0 */
/* MS-RDPEI to Linux type-B multitouch and a single pressure-sensitive pen. */
#include <freerdp/config.h>

#include <errno.h>
#include <fcntl.h>
#include <linux/uinput.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <X11/Xlib.h>
#include <X11/extensions/XShm.h>

#include <freerdp/log.h>
#include <freerdp/server/rdpei.h>
#include <winpr/sysinfo.h>
#include <winpr/thread.h>
#include "x11_shadow.h"
#include "x11_touch.h"
#include "../shadow_input.h"

#define TAG SERVER_TAG("shadow.x11.touch")
#define TOUCH_SLOTS 16
#define AXIS_MAX 65535

typedef struct
{
	BOOL active;
	UINT32 id;
	int x;
	int y;
} TouchSlot;

struct x11_shadow_touch
{
	rdpShadowClient* client;
	HANDLE stop;
	HANDLE worker;
	int screen;
	int pen;
	BOOL ready;
	TouchSlot slots[TOUCH_SLOTS];
	int penTool;
	UINT8 penId;
};

static BOOL axis(int fd, UINT16 code, int min, int max, int resolution)
{
	struct uinput_abs_setup setup = {
		.code = code, .absinfo = { .minimum = min, .maximum = max, .resolution = resolution }
	};
	return ioctl(fd, UI_SET_ABSBIT, (int)code) == 0 && ioctl(fd, UI_ABS_SETUP, &setup) == 0;
}

static int create_device(BOOL pen, UINT32 width, UINT32 height)
{
	int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -1;
	struct uinput_setup setup = { .id = { .bustype = BUS_VIRTUAL, .product = pen ? 2 : 1 } };
	const char* name = pen ? "FreeRDP Pen" : "FreeRDP Touchscreen";
	(void)snprintf(setup.name, sizeof(setup.name), "%s", name);
	/* Approximate physical size at four pixels/mm. Use the full root for both
	 * axes, including unshared monitors. Input positions are normalized below. */
	const int rx = (int)(4U * AXIS_MAX / MAX(width, 1U));
	const int ry = (int)(4U * AXIS_MAX / MAX(height, 1U));
	if (ioctl(fd, UI_SET_EVBIT, EV_KEY) || ioctl(fd, UI_SET_EVBIT, EV_ABS) ||
	    ioctl(fd, UI_SET_PROPBIT, INPUT_PROP_DIRECT) || ioctl(fd, UI_SET_KEYBIT, BTN_TOUCH) ||
	    !axis(fd, ABS_X, 0, AXIS_MAX, rx) || !axis(fd, ABS_Y, 0, AXIS_MAX, ry))
		goto fail;
	if (pen)
	{
		if (ioctl(fd, UI_SET_KEYBIT, BTN_TOOL_PEN) || ioctl(fd, UI_SET_KEYBIT, BTN_TOOL_RUBBER) ||
		    ioctl(fd, UI_SET_KEYBIT, BTN_STYLUS) || !axis(fd, ABS_PRESSURE, 0, 1024, 0) ||
		    !axis(fd, ABS_TILT_X, -90, 90, 0) || !axis(fd, ABS_TILT_Y, -90, 90, 0) ||
		    !axis(fd, ABS_Z, 0, 359, 0))
			goto fail;
	}
	else if (!axis(fd, ABS_MT_SLOT, 0, TOUCH_SLOTS - 1, 0) ||
	         !axis(fd, ABS_MT_TRACKING_ID, 0, UINT8_MAX, 0) ||
	         !axis(fd, ABS_MT_POSITION_X, 0, AXIS_MAX, rx) ||
	         !axis(fd, ABS_MT_POSITION_Y, 0, AXIS_MAX, ry) ||
	         !axis(fd, ABS_MT_PRESSURE, 0, 1024, 0))
		goto fail;

	if (ioctl(fd, UI_DEV_SETUP, &setup) || ioctl(fd, UI_DEV_CREATE))
		goto fail;
	return fd;
fail:
	close(fd);
	return -1;
}

static BOOL emit_event(int fd, UINT16 type, UINT16 code, int value)
{
	const struct input_event event = { .type = type, .code = code, .value = value };
	ssize_t n = 0;
	do
		n = write(fd, &event, sizeof(event));
	while (n < 0 && errno == EINTR);
	return n == sizeof(event);
}

static BOOL allowed(const rdpShadowClient* client)
{
	return client && client->server && client->server->authentication &&
	       client->server->mayInteract && client->server->mayView && client->activated &&
	       client->mayView && client->mayInteract && !client->inLobby;
}

static int map_axis(UINT32 pixel, UINT32 num, UINT32 den, UINT32 origin, UINT32 root)
{
	/* Same pixel-centre sampler as the XTEST mouse, then normalize for uinput. */
	const UINT64 absolute = origin + (pixel ? ((2ULL * pixel + 1) * den) / (2ULL * num) : 0);
	if (root < 2 || absolute >= root)
		return -1;
	return (int)((absolute * AXIS_MAX + (root - 1U) / 2U) / (root - 1U));
}

static BOOL point(x11ShadowTouch* touch, INT32 x, INT32 y, int* px, int* py)
{
	rdpShadowClient* client = touch->client;
	if (!allowed(client) || x < 0 || y < 0 || x > UINT16_MAX || y > UINT16_MAX)
		return FALSE;
	rdpShadowSurface* surface = client->server->surface;
	const x11ShadowSubsystem* sub = (const x11ShadowSubsystem*)client->server->subsystem;
	UINT16 u = (UINT16)x;
	UINT16 v = (UINT16)y;
	shadow_input_map_point(client, &u, &v);
	EnterCriticalSection(&surface->lock);
	const RECTANGLE_16 rect = sub->content;
	const UINT32 num = sub->scaleNum, den = sub->scaleDen;
	const UINT32 ox = surface->x, oy = surface->y;
	const UINT32 width = sub->width, height = sub->height;
	LeaveCriticalSection(&surface->lock);
	if (!num || !den || u < rect.left || v < rect.top || u >= rect.right || v >= rect.bottom)
		return FALSE;
	*px = map_axis(u - rect.left, num, den, ox, width);
	*py = map_axis(v - rect.top, num, den, oy, height);
	return *px >= 0 && *py >= 0;
}

static BOOL touch_contact(x11ShadowTouch* touch, const RDPINPUT_CONTACT_DATA* c)
{
	int active = -1, empty = -1;
	for (int i = 0; i < TOUCH_SLOTS; i++)
	{
		if (touch->slots[i].active && touch->slots[i].id == c->contactId)
			active = i;
		else if (!touch->slots[i].active && empty < 0)
			empty = i;
	}
	const UINT32 flags = c->contactFlags;
	const BOOL end = flags & (RDPINPUT_CONTACT_FLAG_UP | RDPINPUT_CONTACT_FLAG_CANCELED);
	int x = 0, y = 0;
	if (end || !(flags & RDPINPUT_CONTACT_FLAG_INCONTACT) || !point(touch, c->x, c->y, &x, &y))
	{
		if (active < 0)
			return TRUE;
		touch->slots[active].active = FALSE;
		return emit_event(touch->screen, EV_ABS, ABS_MT_SLOT, active) &&
		       emit_event(touch->screen, EV_ABS, ABS_MT_TRACKING_ID, -1);
	}
	/* An update after a press in the padding must not create a new touch. */
	if (active < 0 && (!(flags & RDPINPUT_CONTACT_FLAG_DOWN) || empty < 0))
		return TRUE;
	const int index = active < 0 ? empty : active;
	touch->slots[index] = (TouchSlot){ TRUE, c->contactId, x, y };
	const int pressure =
	    (c->fieldsPresent & CONTACT_DATA_PRESSURE_PRESENT) ? (int)MIN(c->pressure, 1024u) : 512;
	return emit_event(touch->screen, EV_ABS, ABS_MT_SLOT, index) &&
	       (active >= 0 ||
	        emit_event(touch->screen, EV_ABS, ABS_MT_TRACKING_ID, (int)c->contactId)) &&
	       emit_event(touch->screen, EV_ABS, ABS_MT_POSITION_X, x) &&
	       emit_event(touch->screen, EV_ABS, ABS_MT_POSITION_Y, y) &&
	       emit_event(touch->screen, EV_ABS, ABS_MT_PRESSURE, pressure);
}

static BOOL sync_screen(x11ShadowTouch* touch)
{
	for (size_t i = 0; i < TOUCH_SLOTS; i++)
	{
		const TouchSlot* slot = &touch->slots[i];
		if (slot->active)
			return emit_event(touch->screen, EV_KEY, BTN_TOUCH, 1) &&
			       emit_event(touch->screen, EV_ABS, ABS_X, slot->x) &&
			       emit_event(touch->screen, EV_ABS, ABS_Y, slot->y) &&
			       emit_event(touch->screen, EV_SYN, SYN_REPORT, 0);
	}
	return emit_event(touch->screen, EV_KEY, BTN_TOUCH, 0) &&
	       emit_event(touch->screen, EV_SYN, SYN_REPORT, 0);
}

static UINT touch_event(RdpeiServerContext* context, const RDPINPUT_TOUCH_EVENT* event)
{
	x11ShadowTouch* touch = context->user_data;
	if (!touch->ready)
		return ERROR_INVALID_STATE;
	for (UINT16 i = 0; i < event->frameCount; i++)
	{
		const RDPINPUT_TOUCH_FRAME* frame = &event->frames[i];
		if (frame->contactCount > 256)
			return ERROR_INVALID_DATA;
		for (UINT16 j = 0; j < frame->contactCount; j++)
			if (!touch_contact(touch, &frame->contacts[j]))
				return ERROR_WRITE_FAULT;
		if (!sync_screen(touch))
			return ERROR_WRITE_FAULT;
	}
	return CHANNEL_RC_OK;
}

static UINT dismiss_touch(RdpeiServerContext* context, BYTE id)
{
	x11ShadowTouch* touch = context->user_data;
	const RDPINPUT_CONTACT_DATA c = { .contactId = id, .contactFlags = RDPINPUT_CONTACT_FLAG_UP };
	if (!touch->ready)
		return ERROR_INVALID_STATE;
	return touch_contact(touch, &c) && sync_screen(touch) ? CHANNEL_RC_OK : ERROR_WRITE_FAULT;
}

static BOOL pen_out(x11ShadowTouch* touch)
{
	if (!touch->penTool)
		return TRUE;
	const int tool = touch->penTool;
	touch->penTool = 0;
	return emit_event(touch->pen, EV_KEY, BTN_TOUCH, 0) &&
	       emit_event(touch->pen, EV_KEY, BTN_STYLUS, 0) &&
	       emit_event(touch->pen, EV_ABS, ABS_PRESSURE, 0) &&
	       emit_event(touch->pen, EV_KEY, (UINT16)tool, 0) &&
	       emit_event(touch->pen, EV_SYN, SYN_REPORT, 0);
}

static BOOL pen_contact(x11ShadowTouch* touch, const RDPINPUT_PEN_CONTACT* c)
{
	if (touch->penTool && touch->penId != c->deviceId)
		return TRUE;
	int x = 0, y = 0;
	const UINT32 flags = c->contactFlags;
	if (!(flags & RDPINPUT_CONTACT_FLAG_INRANGE) || (flags & RDPINPUT_CONTACT_FLAG_CANCELED) ||
	    !point(touch, c->x, c->y, &x, &y))
		return pen_out(touch);

	const UINT32 buttons =
	    (c->fieldsPresent & RDPINPUT_PEN_CONTACT_PENFLAGS_PRESENT) ? c->penFlags : 0;
	const UINT16 tool = buttons & (RDPINPUT_PEN_FLAG_INVERTED | RDPINPUT_PEN_FLAG_ERASER_PRESSED)
	                        ? BTN_TOOL_RUBBER
	                        : BTN_TOOL_PEN;
	if (tool != touch->penTool && !pen_out(touch))
		return FALSE;
	touch->penTool = tool;
	touch->penId = c->deviceId;
	const BOOL down =
	    (flags & RDPINPUT_CONTACT_FLAG_INCONTACT) && !(flags & RDPINPUT_CONTACT_FLAG_UP);
	const int pressure = (c->fieldsPresent & RDPINPUT_PEN_CONTACT_PRESSURE_PRESENT)
	                         ? (int)MIN(c->pressure, 1024u)
	                         : 512;
	const int tiltX =
	    (c->fieldsPresent & RDPINPUT_PEN_CONTACT_TILTX_PRESENT) ? MAX(-90, MIN(90, c->tiltX)) : 0;
	const int tiltY =
	    (c->fieldsPresent & RDPINPUT_PEN_CONTACT_TILTY_PRESENT) ? MAX(-90, MIN(90, c->tiltY)) : 0;
	const int rotation =
	    (c->fieldsPresent & RDPINPUT_PEN_CONTACT_ROTATION_PRESENT) ? c->rotation % 360 : 0;
	return emit_event(touch->pen, EV_KEY, tool, 1) && emit_event(touch->pen, EV_ABS, ABS_X, x) &&
	       emit_event(touch->pen, EV_ABS, ABS_Y, y) &&
	       emit_event(touch->pen, EV_ABS, ABS_PRESSURE, down ? pressure : 0) &&
	       emit_event(touch->pen, EV_ABS, ABS_TILT_X, tiltX) &&
	       emit_event(touch->pen, EV_ABS, ABS_TILT_Y, tiltY) &&
	       emit_event(touch->pen, EV_ABS, ABS_Z, rotation) &&
	       emit_event(touch->pen, EV_KEY, BTN_STYLUS,
	                  !!(buttons & RDPINPUT_PEN_FLAG_BARREL_PRESSED)) &&
	       emit_event(touch->pen, EV_KEY, BTN_TOUCH, down) &&
	       emit_event(touch->pen, EV_SYN, SYN_REPORT, 0);
}

static UINT pen_event(RdpeiServerContext* context, const RDPINPUT_PEN_EVENT* event)
{
	x11ShadowTouch* touch = context->user_data;
	if (!touch->ready || context->clientVersion < RDPINPUT_PROTOCOL_V200)
		return ERROR_INVALID_STATE;
	for (UINT16 i = 0; i < event->frameCount; i++)
	{
		const RDPINPUT_PEN_FRAME* frame = &event->frames[i];
		if (frame->contactCount > 1)
			return ERROR_INVALID_DATA;
		if (frame->contactCount && !pen_contact(touch, frame->contacts))
			return ERROR_WRITE_FAULT;
	}
	return CHANNEL_RC_OK;
}

static UINT client_ready(RdpeiServerContext* context)
{
	x11ShadowTouch* touch = context->user_data;
	switch (context->clientVersion)
	{
		case RDPINPUT_PROTOCOL_V10:
		case RDPINPUT_PROTOCOL_V101:
		case RDPINPUT_PROTOCOL_V200:
		case RDPINPUT_PROTOCOL_V300:
			touch->ready = TRUE;
			WLog_INFO(TAG, "RDPEI ready (up to %u touches, %s)",
			          MIN(context->maxTouchPoints, TOUCH_SLOTS),
			          context->clientVersion >= RDPINPUT_PROTOCOL_V200 ? "pen enabled"
			                                                           : "touch only");
			return CHANNEL_RC_OK;
		default:
			return ERROR_INVALID_DATA;
	}
}

static void close_devices(x11ShadowTouch* touch)
{
	if (touch->screen >= 0)
	{
		for (int i = 0; i < TOUCH_SLOTS; i++)
		{
			if (!touch->slots[i].active)
				continue;
			(void)emit_event(touch->screen, EV_ABS, ABS_MT_SLOT, i);
			(void)emit_event(touch->screen, EV_ABS, ABS_MT_TRACKING_ID, -1);
		}
		(void)emit_event(touch->screen, EV_KEY, BTN_TOUCH, 0);
		(void)emit_event(touch->screen, EV_SYN, SYN_REPORT, 0);
		(void)ioctl(touch->screen, UI_DEV_DESTROY);
		close(touch->screen);
		touch->screen = -1;
	}
	if (touch->pen >= 0)
	{
		(void)pen_out(touch);
		(void)ioctl(touch->pen, UI_DEV_DESTROY);
		close(touch->pen);
		touch->pen = -1;
	}
}

static DWORD WINAPI touch_worker(LPVOID arg)
{
	x11ShadowTouch* touch = arg;
	RdpeiServerContext* ctx = rdpei_server_context_new(touch->client->vcm);
	if (!ctx)
		return 0;
	ctx->user_data = touch;
	ctx->onClientReady = client_ready;
	ctx->onTouchEvent = touch_event;
	ctx->onTouchReleased = dismiss_touch;
	ctx->onPenEvent = pen_event;
	if (rdpei_server_init(ctx))
		goto out;
	const UINT64 start = GetTickCount64();
	BOOL open = FALSE;
	while (!open)
	{
		if (!rdpei_server_channel_ready(ctx, &open))
		{
			WLog_INFO(TAG, "Client declined extended input");
			goto out;
		}
		if (!open && (WaitForSingleObject(touch->stop, 40) != WAIT_TIMEOUT ||
		              GetTickCount64() - start > 10000))
			goto out;
	}
	const x11ShadowSubsystem* sub = (const x11ShadowSubsystem*)touch->client->server->subsystem;
	touch->screen = create_device(FALSE, sub->width, sub->height);
	touch->pen = create_device(TRUE, sub->width, sub->height);
	if (touch->screen < 0 || touch->pen < 0)
	{
		WLog_WARN(TAG, "Cannot create uinput devices, closing extended input");
		goto out;
	}
	HANDLE events[] = { touch->stop, rdpei_server_get_event_handle(ctx) };
	if (rdpei_server_send_sc_ready(ctx, RDPINPUT_PROTOCOL_V300, 0))
		goto out;
	while (WaitForSingleObject(touch->stop, 0) == WAIT_TIMEOUT)
	{
		const DWORD rc = WaitForMultipleObjects(ARRAYSIZE(events), events, FALSE, 500);
		if ((rc != WAIT_TIMEOUT && rc != WAIT_OBJECT_0 + 1) ||
		    !rdpei_server_channel_ready(ctx, &open) || !open || !allowed(touch->client) ||
		    (!touch->ready && GetTickCount64() - start > 15000))
			break;
		if (rc == WAIT_OBJECT_0 + 1 && rdpei_server_handle_messages(ctx))
			break;
	}
out:
	close_devices(touch);
	rdpei_server_context_free(ctx);
	return 0;
}

x11ShadowTouch* x11_touch_start(rdpShadowClient* client)
{
	const char* enabled = getenv("FREERDP_SHADOW_TOUCH");
	if (!enabled || strcmp(enabled, "1") != 0 || !allowed(client) || !client->vcm ||
	    !client->server->subsystem || !client->server->surface || client->server->shareSubRect)
		return nullptr;
	if (access("/dev/uinput", W_OK))
	{
		WLog_WARN(TAG, "No writable /dev/uinput, keeping standard RDP input");
		return nullptr;
	}
	x11ShadowTouch* touch = calloc(1, sizeof(*touch));
	if (!touch)
		return nullptr;
	touch->client = client;
	touch->screen = touch->pen = -1;
	touch->stop = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	if (touch->stop)
		touch->worker = CreateThread(nullptr, 0, touch_worker, touch, 0, nullptr);
	if (!touch->worker)
	{
		x11_touch_stop(touch);
		return nullptr;
	}
	return touch;
}

void x11_touch_stop(x11ShadowTouch* touch)
{
	if (!touch)
		return;
	if (touch->worker)
	{
		(void)SetEvent(touch->stop);
		(void)WaitForSingleObject(touch->worker, INFINITE);
		(void)CloseHandle(touch->worker);
	}
	if (touch->stop)
		(void)CloseHandle(touch->stop);
	free(touch);
}
