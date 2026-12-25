/* SPDX-License-Identifier: Apache-2.0 */
/* Pure geometry checks. No display is opened. */
#include "../x11_layout.h"

#include <stdio.h>
#include <stdlib.h>

#define CHECK(x)                                                      \
	do                                                                \
	{                                                                 \
		if (!(x))                                                     \
		{                                                             \
			fprintf(stderr, "failed at line %d: %s\n", __LINE__, #x); \
			return EXIT_FAILURE;                                      \
		}                                                             \
	} while (0)

static bool at(X11Box box, int x, int y, int width, int height)
{
	return box.x == x && box.y == y && box.w == width && box.h == height;
}

int main(void)
{
	const X11Layout desktop = {
		.width = 3840,
		.height = 2640,
		.mmWidth = 1016,
		.mmHeight = 699,
		.count = 2,
		.primary = 23,
		.heads = { { .output = 26,
		             .mode = 9,
		             .rotation = RR_Rotate_180,
		             .box = { 1920, 2160, 1920, 480 } },
		           { .output = 23,
		             .mode = 6,
		             .rotation = RR_Rotate_0,
		             .box = { 0, 0, 3840, 2160 } } },
	};
	X11Layout remote = desktop;
	CHECK(x11_layout_fit(&remote, 1, 2752, 1976));
	CHECK(remote.width == 2752 && remote.height == 2456 && remote.primary == 23);
	CHECK(at(remote.heads[0].box, 832, 1976, 1920, 480));
	CHECK(remote.heads[0].rotation == RR_Rotate_180 && remote.heads[0].mode == 9);
	CHECK(at(remote.heads[1].box, 0, 0, 2752, 1976));
	const X11Box secondary = { 1980, 2180, 1600, 400 };
	CHECK(at(x11_window_map(secondary, desktop.heads[0].box, remote.heads[0].box), 892, 1996, 1600,
	         400));
	const X11Box primary = { 960, 576, 1920, 1056 };
	const X11Box work = { 0, 48, 3840, 2112 };
	const X11Box resized = { 0, 48, 2752, 1928 };
	CHECK(at(x11_window_map(primary, work, resized), 688, 530, 1376, 964));
	const X11Box offscreen = { -280, 0, 4100, 6400 };
	CHECK(at(x11_window_map(offscreen, work, resized), 0, 48, 2752, 1928));
	remote = desktop;
	CHECK(x11_layout_fit(&remote, 1, 1976, 2752));
	CHECK(at(remote.heads[0].box, 56, 2752, 1920, 480));
	remote = desktop;
	CHECK(x11_layout_fit(&remote, 1, 1280, 720));
	CHECK(at(remote.heads[0].box, 0, 720, 1920, 480));
	CHECK(at(remote.heads[1].box, 640, 0, 1280, 720));
	CHECK(remote.width == 1920 && remote.height == 1200);
	remote = desktop;
	CHECK(!x11_layout_fit(&remote, 2, 800, 600));
	CHECK(!x11_layout_fit(&remote, 1, 800, 199));
	CHECK(!x11_layout_fit(&remote, 1, 701, 480));
	CHECK(!x11_layout_fit(&remote, 1, 8192, 8192));
	CHECK(!x11_layout_fit(&remote, 1, 16384, 720));
	return EXIT_SUCCESS;
}
