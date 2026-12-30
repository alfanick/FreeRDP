/* SPDX-License-Identifier: Apache-2.0 */
/* TestShadowPen.py loads these two shims only in its disposable X11 sessions. */
#include <freerdp/config.h>
#ifdef PEN_CLIENT
#include <freerdp/client.h>
#include <freerdp/client/rdpei.h>

BOOL freerdp_client_send_button_event(rdpClientContext* client, BOOL relative, UINT16 flags,
                                      INT32 x, INT32 y)
{
	static BOOL down, lifted;
	RdpeiClientContext* pen = client->rdpei;
	if (!pen || relative)
		return TRUE;
	pcRdpeiPen emit = nullptr;
	if (flags & PTR_FLAGS_BUTTON1)
	{
		down = (flags & PTR_FLAGS_DOWN) != 0;
		lifted = !down;
		emit = down ? pen->PenBegin : pen->PenEnd;
	}
	else if (down)
		emit = pen->PenUpdate;
	else if (lifted)
	{
		lifted = FALSE;
		emit = pen->PenHoverCancel;
	}
	return !emit || emit(pen, 1, RDPINPUT_PEN_CONTACT_PRESSURE_PRESENT, x, y,
	                     down ? 100u + (UINT32)x % 900u : 0u) == CHANNEL_RC_OK;
}
#else
#include <fcntl.h>
#include <linux/uinput.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* As in TestShadowTouch, replace all device operations at compile time. Never
 * set FREERDP_SHADOW_TOUCH in the real server's environment. */
static ssize_t sink_write(int fd, const void* data, size_t size)
{
	static int sample[3];
	const struct input_event* event = data;
	if (fd == 102 && size == sizeof(*event))
	{
		if (event->type == EV_ABS)
		{
			if (event->code == ABS_X)
				sample[0] = event->value;
			if (event->code == ABS_Y)
				sample[1] = event->value;
			if (event->code == ABS_PRESSURE)
				sample[2] = event->value;
		}
		else if (event->type == EV_SYN && event->code == SYN_REPORT)
		{
			if (send(atoi(getenv("PEN_TEST_FD")), sample, sizeof(sample), MSG_NOSIGNAL) < 0)
				return -1;
		}
	}
	return (ssize_t)size;
}
static int device = 101;
#define getenv(name) "1"
#define open(path, flags) (device++)
#define write sink_write
#define close(fd) 0
#define ioctl(...) 0
#define access(path, mode) 0
#include "x11_touch.c"
#endif
