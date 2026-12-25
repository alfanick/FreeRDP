/* SPDX-License-Identifier: Apache-2.0 */
/* Only preloaded by test_dynamic.py on its isolated Xorg dummy server. */
#define _GNU_SOURCE
#include <X11/Xlib.h>
#include <dlfcn.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

/* Pause the transaction after the real RandR server grab is released.
 * A separate client can now change the layout before verification. */
int XUngrabServer(Display* display)
{
	int (*ungrab)(Display*) = (int (*)(Display*))dlsym(RTLD_NEXT, "XUngrabServer");
	if (!ungrab)
		_exit(120);
	const int rc = ungrab(display);
	const char* channel = getenv("TEST_SETTLE_FD");
	if (channel)
	{
		const int fd = atoi(channel);
		char trigger = 0;
		if (recv(fd, &trigger, 1, MSG_DONTWAIT) == 1)
		{
			XSync(display, False);
			if (trigger != '!' || send(fd, "?", 1, MSG_NOSIGNAL) != 1 ||
			    recv(fd, &trigger, 1, 0) != 1 || trigger != '+')
				_exit(121);
		}
	}
	return rc;
}
