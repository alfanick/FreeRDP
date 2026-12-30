/* SPDX-License-Identifier: Apache-2.0 */
/* Build with TestShadowTouch.sh. No real uinput, X11, or RDP session. */
#undef NDEBUG
#include <assert.h>
#include <fcntl.h>
#include <linux/uinput.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <X11/Xlib.h>
#include <X11/extensions/XShm.h>
#include "../X11/x11_shadow.h"
#include "../shadow_dynamic.h"
#include "../shadow_input.c"
#undef TAG

enum
{
	SCREEN_FD = 101,
	PEN_FD = 102
};
static int devices;
static int created;
static int destroyed;
static struct input_event recorded[512];
static int sources[512];
static size_t count;
static BOOL failReport;

static int sink_open(const char* path, int flags)
{
	assert(strcmp(path, "/dev/uinput") == 0);
	assert(flags & O_WRONLY);
	return SCREEN_FD + devices++;
}

static int sink_ioctl(int fd, unsigned long op, ...)
{
	assert(fd == SCREEN_FD || fd == PEN_FD);
	created += op == UI_DEV_CREATE;
	destroyed += op == UI_DEV_DESTROY;
	return 0;
}

static int sink_close(int fd)
{
	assert(fd == SCREEN_FD || fd == PEN_FD);
	return 0;
}

static ssize_t sink_write(int fd, const void* data, size_t size)
{
	assert(fd == SCREEN_FD || fd == PEN_FD);
	assert(size == sizeof(struct input_event) && count < ARRAYSIZE(recorded));
	if (failReport && ((const struct input_event*)data)->type == EV_SYN)
		return 0;
	memcpy(&recorded[count], data, size);
	sources[count++] = fd;
	return (ssize_t)size;
}

#define open(path, flags) sink_open(path, flags)
#define write sink_write
#define close sink_close
#define ioctl sink_ioctl
static int sink_access(const char* path, int mode)
{
	assert(strcmp(path, "/dev/uinput") == 0 && mode == W_OK);
	return -1;
}
#define access sink_access
#include "../X11/x11_touch.c"
#undef open
#undef write
#undef close
#undef ioctl
#undef access

static int last(int fd, UINT16 type, UINT16 code)
{
	for (size_t i = count; i-- > 0;)
		if (fd == sources[i] && recorded[i].type == type && recorded[i].code == code)
			return recorded[i].value;
	assert(!"expected event not received");
	return -1;
}

static ShadowTouchAction actions[16];
static size_t nActions;

static BOOL native_geometry(rdpShadowSubsystem* sub, ShadowTouchGeometry* geometry)
{
	assert(sub);
	*geometry = (ShadowTouchGeometry){ .content = { 0, 90, 960, 630 },
		                               .width = 960,
		                               .height = 540,
		                               .num = 1,
		                               .den = 1,
		                               .desktopWidth = 960,
		                               .desktopHeight = 720 };
	return TRUE;
}

static BOOL native_contact(rdpShadowSubsystem* sub, ShadowTouchAction action, UINT32 slot, int x,
                           int y)
{
	assert(sub && slot < 2 && nActions < ARRAYSIZE(actions));
	if (action == SHADOW_TOUCH_DOWN)
		assert(slot == 0 ? (x == 0 && y == 0) : (x == 65535 && y == 65535));
	actions[nActions++] = action;
	return TRUE;
}

int main(void)
{
	/* A 1920x1080 monitor on the right, scaled 1:2 with letterboxing. */
	x11ShadowSubsystem sub = {
		.width = 3840, .height = 1080, .scaleNum = 1, .scaleDen = 2, .content = { 0, 90, 960, 630 }
	};
	rdpShadowSurface surface = { .x = 1920 };
	InitializeCriticalSection(&surface.lock);
	rdpShadowServer server = { .authentication = TRUE,
		                       .mayView = TRUE,
		                       .mayInteract = TRUE,
		                       .surface = &surface,
		                       .subsystem = &sub.common };
	rdpShadowEncoder encoder = { .inputWidth = 480, .inputHeight = 360 };
	rdpShadowClient client = { .activated = TRUE,
		                       .mayView = TRUE,
		                       .mayInteract = TRUE,
		                       .encoder = &encoder,
		                       .server = &server };
	rdpSettings* settings = freerdp_settings_new(FREERDP_SETTINGS_SERVER_MODE);
	assert(settings);
	assert(freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, 960));
	assert(freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, 720));
	client.context.settings = settings;
	InitializeCriticalSection(&client.lock);
	InitializeCriticalSection(&server.lock);
	const ShadowTouchBackend backend = { .geometry = x11_touch_geometry };
	sub.common.server = &server;
	sub.common.touchBackend = &backend;
	sub.common.monitors[0] = (MONITOR_DEF){ .left = 1920, .right = 2879, .bottom = 719 };
	x11_publish_input_geometry(&sub);
	x11ShadowTouch t = { .client = &client, .backend = &backend };
	RdpeiServerContext ctx = { .user_data = &t,
		                       .clientVersion = RDPINPUT_PROTOCOL_V300,
		                       .maxTouchPoints = 10 };
	t.screen = create_device(FALSE, sub.width, sub.height);
	t.pen = create_device(TRUE, sub.width, sub.height);
	assert(created == 2 && t.screen == SCREEN_FD && t.pen == PEN_FD);
	const UINT32 down = RDPINPUT_CONTACT_FLAG_DOWN | RDPINPUT_CONTACT_FLAG_INRANGE |
	                    RDPINPUT_CONTACT_FLAG_INCONTACT;
	const UINT32 update = RDPINPUT_CONTACT_FLAG_UPDATE | RDPINPUT_CONTACT_FLAG_INRANGE;
	RDPINPUT_CONTACT_DATA contacts[] = {
		{ .contactId = 210, .contactFlags = down, .x = 0, .y = 45 },
		{ .contactId = 7,
		  .contactFlags = down,
		  .x = 479,
		  .y = 314,
		  .fieldsPresent = CONTACT_DATA_PRESSURE_PRESENT,
		  .pressure = 900 },
		{ .contactId = 250, .contactFlags = down, .x = 17, .y = 3 }
	};
	RDPINPUT_TOUCH_FRAME frame = { .contactCount = 3, .contacts = contacts };
	RDPINPUT_TOUCH_EVENT fingers = { .frameCount = 1, .frames = &frame };
	assert(touch_event(&ctx, &fingers) == ERROR_INVALID_STATE && count == 0);
	assert(client_ready(&ctx) == CHANNEL_RC_OK);
	assert(touch_event(&ctx, &fingers) == CHANNEL_RC_OK);
	assert(shadow_device_counter(&encoder.perf.devices, SD_INPUT_TOUCH) == 2);
	assert(t.slots[0].active && t.slots[1].active && !t.slots[2].active);
	assert(t.slots[0].x > 32767 && t.slots[0].x < 32800 && t.slots[0].y == 0);
	assert(t.slots[1].x == AXIS_MAX && t.slots[1].y == AXIS_MAX);
	assert(last(SCREEN_FD, EV_ABS, ABS_MT_TRACKING_ID) == 7);
	assert(last(SCREEN_FD, EV_ABS, ABS_MT_PRESSURE) == 900);
	assert(last(SCREEN_FD, EV_KEY, BTN_TOUCH) == 1);
	assert(dismiss_touch(&ctx, 210) == CHANNEL_RC_OK && !t.slots[0].active);
	assert(last(SCREEN_FD, EV_ABS, ABS_MT_TRACKING_ID) == -1);
	assert(last(SCREEN_FD, EV_KEY, BTN_TOUCH) == 1);
	contacts[0].contactFlags = contacts[1].contactFlags = contacts[2].contactFlags =
	    update | RDPINPUT_CONTACT_FLAG_INCONTACT;
	contacts[1].y = 359;
	contacts[2].y = 50;
	assert(touch_event(&ctx, &fingers) == CHANNEL_RC_OK);
	assert(last(SCREEN_FD, EV_KEY, BTN_TOUCH) == 0);

	RDPINPUT_PEN_CONTACT pen = { .deviceId = 4,
		                         .contactFlags = down,
		                         .x = 110,
		                         .y = 180,
		                         .fieldsPresent = 31,
		                         .pressure = 2000,
		                         .tiltX = -100,
		                         .tiltY = 60,
		                         .rotation = 90,
		                         .penFlags = RDPINPUT_PEN_FLAG_BARREL_PRESSED };
	RDPINPUT_PEN_FRAME ink = { .contactCount = 1, .contacts = &pen };
	RDPINPUT_PEN_EVENT pens = { .frameCount = 1, .frames = &ink };
	ctx.clientVersion = RDPINPUT_PROTOCOL_V10;
	assert(pen_event(&ctx, &pens) == ERROR_INVALID_STATE);
	ctx.clientVersion = RDPINPUT_PROTOCOL_V200;
	assert(pen_event(&ctx, &pens) == CHANNEL_RC_OK);
	assert(last(PEN_FD, EV_KEY, BTN_TOUCH) == 1 && last(PEN_FD, EV_KEY, BTN_STYLUS) == 1);
	assert(last(PEN_FD, EV_ABS, ABS_PRESSURE) == 1024 && last(PEN_FD, EV_ABS, ABS_Z) == 90);
	assert(last(PEN_FD, EV_ABS, ABS_TILT_X) == -90 && last(PEN_FD, EV_ABS, ABS_TILT_Y) == 60);
	ShadowPenPath* path = &encoder.perf.pen.path;
	ShadowDeviceMetrics* metrics = &encoder.perf.devices;
	assert(path->count == 1 && path->points[0].ink && !path->points[0].join);
	assert(path->points[0].x == 220 && path->points[0].y == 361);
	pen.penFlags = RDPINPUT_PEN_FLAG_INVERTED;
	pen.contactFlags = update;
	assert(pen_event(&ctx, &pens) == CHANNEL_RC_OK);
	assert(last(PEN_FD, EV_KEY, BTN_TOOL_PEN) == 0 && last(PEN_FD, EV_KEY, BTN_TOOL_RUBBER) == 1);
	assert(last(PEN_FD, EV_KEY, BTN_TOUCH) == 0 && last(PEN_FD, EV_ABS, ABS_PRESSURE) == 0);
	assert(path->count == 2 && !path->points[0].ink && !path->points[0].join);
	pen.contactFlags |= RDPINPUT_CONTACT_FLAG_CANCELED;
	assert(pen_event(&ctx, &pens) == CHANNEL_RC_OK && !t.penTool);
	assert(!path->count && !shadow_device_gauge(metrics, SD_PEN_LAST));
	client.inLobby = TRUE;
	pen.contactFlags = down;
	assert(pen_event(&ctx, &pens) == CHANNEL_RC_OK && !t.penTool);
	assert(shadow_device_counter(&encoder.perf.devices, SD_INPUT_PEN) == 3);
	client.inLobby = FALSE;

	/* RDPEI batches retain every pressure and report boundary. Missing
	 * pressure uses the device default without reporting a pressure change. */
	RDPINPUT_PEN_CONTACT samples[3] = { pen, pen, pen };
	RDPINPUT_PEN_FRAME batch[3] = { 0 };
	for (size_t i = 0; i < ARRAYSIZE(samples); i++)
	{
		samples[i].x += (INT32)i;
		samples[i].contactFlags = i ? update | RDPINPUT_CONTACT_FLAG_INCONTACT : down;
		samples[i].pressure = (UINT16)(80 + 150 * i);
		batch[i].contactCount = 1;
		batch[i].contacts = &samples[i];
	}
	samples[2].fieldsPresent &= ~RDPINPUT_PEN_CONTACT_PRESSURE_PRESENT;
	const RDPINPUT_PEN_EVENT stroke = { .frameCount = 3, .frames = batch };
	const size_t first = count;
	assert(pen_event(&ctx, &stroke) == CHANNEL_RC_OK);
	const int pressures[] = { 80, 230, 512 };
	size_t reports = 0;
	int pressure = -1;
	for (size_t i = first; i < count; i++)
	{
		assert(sources[i] == PEN_FD);
		if (recorded[i].type == EV_ABS && recorded[i].code == ABS_PRESSURE)
			pressure = recorded[i].value;
		if (recorded[i].type == EV_SYN)
		{
			assert(reports < ARRAYSIZE(pressures) && pressure == pressures[reports]);
			reports++;
			pressure = -1;
		}
	}
	assert(reports == 3 && path->count == 3 && path->points[0].join && !path->points[2].join);
	assert(shadow_device_counter(metrics, SD_PEN_STROKES) == 2);
	assert(shadow_device_counter(metrics, SD_PEN_CONTACTS) == 4);
	assert(shadow_device_counter(metrics, SD_PEN_PRESSURES) == 3);
	assert(shadow_device_counter(metrics, SD_PEN_CHANGES) == 2);
	/* Lift without a position, followed by cancellation. */
	pen.contactFlags = RDPINPUT_CONTACT_FLAG_UP;
	assert(pen_event(&ctx, &pens) == CHANNEL_RC_OK && !t.penTool);
	assert(!path->points[0].ink && path->points[0].x == path->points[1].x);
	pen.contactFlags = RDPINPUT_CONTACT_FLAG_CANCELED;
	assert(pen_event(&ctx, &pens) == CHANNEL_RC_OK && !path->count);
	pen.contactFlags = down;
	sub.inputGeometry.pen = FALSE;
	assert(pen_event(&ctx, &pens) == CHANNEL_RC_OK && !t.penTool && !path->count);
	sub.inputGeometry.pen = TRUE;
	failReport = TRUE;
	assert(pen_event(&ctx, &pens) == ERROR_WRITE_FAULT && !path->count);
	failReport = FALSE;
	assert(shadow_device_counter(metrics, SD_PEN_CONTACTS) == 4);
	release_contacts(&t);

	/* A 320x480 portrait client sees the whole physical monitor centered
	 * from y=150 to y=329. The regular profile's bars are excluded. */
	struct shadow_fit fit = { .source = sub.content, .picture = { 0, 150, 320, 330 } };
	client.dynamicPeer = TRUE;
	client.fit = &fit;
	client.fitSize = (480 << 16) | 320;
	pen.x = 319;
	pen.y = 329;
	for (LONG phase = SHADOW_LAYOUT_APPLYING; phase <= SHADOW_LAYOUT_REPAINT; phase++)
	{
		client.resizing = phase;
		const size_t before = count;
		assert(touch_event(&ctx, &fingers) == CHANNEL_RC_OK &&
		       pen_event(&ctx, &pens) == CHANNEL_RC_OK);
		assert(count == before);
	}
	client.resizing = SHADOW_LAYOUT_STABLE;
	assert(pen_event(&ctx, &pens) == CHANNEL_RC_OK && t.penTool);
	assert(last(PEN_FD, EV_ABS, ABS_X) == AXIS_MAX && last(PEN_FD, EV_ABS, ABS_Y) == AXIS_MAX);
	assert(path->count == 1 && path->points[0].x == 319 && path->points[0].y == 329);
	pen.y = 330;
	assert(pen_event(&ctx, &pens) == CHANNEL_RC_OK && !t.penTool);
	assert(!path->count);
	client.dynamicPeer = FALSE;
	client.fit = nullptr;
	client.fitSize = 0;
	pen.x = 110;
	pen.y = 180;
	client.mayInteract = FALSE;
	assert(!allowed(&client));
	client.mayInteract = TRUE;
	assert(pen_event(&ctx, &pens) == CHANNEL_RC_OK && t.penTool);
	contacts[0].contactFlags = down;
	assert(touch_event(&ctx, &fingers) == CHANNEL_RC_OK && t.slots[0].active);
	close_devices(&t);
	assert(!path->count && !shadow_device_gauge(metrics, SD_PEN_LAST));
	assert(destroyed == 2 && !t.penTool && t.pen < 0 && t.screen < 0);
	assert(last(PEN_FD, EV_KEY, BTN_TOOL_RUBBER) == 0 && last(SCREEN_FD, EV_KEY, BTN_TOUCH) == 0);
	/* A compositor backend uses a plain subsystem with no X11 fields. */
	const ShadowTouchBackend native = { .geometry = native_geometry, .contact = native_contact };
	rdpShadowSubsystem common = { .server = &server, .touchBackend = &native };
	server.subsystem = &common;
	t = (x11ShadowTouch){ .client = &client, .backend = &native, .screen = -1, .pen = -1 };
	assert(client_ready(&ctx) == CHANNEL_RC_OK);
	contacts[1].contactFlags = down;
	contacts[1].y = 314;
	assert(touch_event(&ctx, &fingers) == CHANNEL_RC_OK);
	assert(nActions == 3 && actions[0] == SHADOW_TOUCH_DOWN && actions[1] == SHADOW_TOUCH_DOWN &&
	       actions[2] == SHADOW_TOUCH_FRAME);
	contacts[0].contactFlags = update | RDPINPUT_CONTACT_FLAG_INCONTACT;
	contacts[0].x = 11;
	contacts[1].contactFlags = RDPINPUT_CONTACT_FLAG_UP;
	assert(touch_event(&ctx, &fingers) == CHANNEL_RC_OK);
	assert(nActions == 6 && actions[3] == SHADOW_TOUCH_MOVE && actions[4] == SHADOW_TOUCH_UP &&
	       actions[5] == SHADOW_TOUCH_FRAME);
	close_devices(&t);
	assert(nActions == 8 && actions[6] == SHADOW_TOUCH_UP && actions[7] == SHADOW_TOUCH_FRAME);
	client.dynamicPeer = TRUE;
	client.fit = &fit;
	client.fitSize = (480 << 16) | 320;
	contacts[0] = (RDPINPUT_CONTACT_DATA){ .contactId = 3, .contactFlags = down, .x = 0, .y = 150 };
	contacts[1] =
	    (RDPINPUT_CONTACT_DATA){ .contactId = 4, .contactFlags = down, .x = 319, .y = 329 };
	contacts[2] =
	    (RDPINPUT_CONTACT_DATA){ .contactId = 5, .contactFlags = down, .x = 30, .y = 149 };
	assert(touch_event(&ctx, &fingers) == CHANNEL_RC_OK);
	assert(nActions == 11 && actions[8] == SHADOW_TOUCH_DOWN && actions[9] == SHADOW_TOUCH_DOWN &&
	       actions[10] == SHADOW_TOUCH_FRAME);
	close_devices(&t);
	assert(nActions == 14);
	assert(created == 2 && destroyed == 2);
	freerdp_settings_free(settings);
	DeleteCriticalSection(&client.lock);
	DeleteCriticalSection(&server.lock);
	DeleteCriticalSection(&surface.lock);
	puts("RDPEI fake sink: multitouch, pen, offsets, scaling, padding and release passed");
	return 0;
}
