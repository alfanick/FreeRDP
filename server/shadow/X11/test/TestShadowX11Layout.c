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
	/* Real _GTK_EDGE_CONSTRAINTS observed on a two-corners-plus-right
	 * layout. All three have MAXIMIZED_VERT, including the corner tiles. */
	const unsigned maxV = 2;
	CHECK(x11_muffin_tile(maxV, 109) == 0x90);
	CHECK(x11_muffin_tile(maxV, 90) == 0xc0);
	CHECK(x11_muffin_tile(maxV, 149) == 0x70);
	/* Any unfixed edge can be shared with another tile or be free. */
	for (unsigned edges = 0; edges <= 0xff; edges++)
	{
		unsigned fixed = 0;
		bool valid = true;
		for (unsigned k = 0; k < 4; k++)
		{
			const unsigned tiled = 1u << (2 * k);
			const unsigned resizable = 2u << (2 * k);
			if (!(edges & (tiled | resizable)))
				valid = false;
			else if (!(edges & resizable))
				fixed |= 1u << k;
		}
		/* A snap has adjacent fixed edges and at least one unfixed edge. */
		const bool adjacent = (fixed & (fixed >> 1)) || (fixed & 9) == 9;
		const unsigned expected = valid && adjacent && fixed != 15 ? fixed << 4 : 0;
		CHECK(x11_muffin_tile(maxV, edges) == expected);
		CHECK(x11_muffin_tile(maxV | 8, edges) == expected); /* minimized */
		CHECK(!x11_muffin_tile(0, edges));
		CHECK(!x11_muffin_tile(1, edges));
		CHECK(!x11_muffin_tile(3, edges));
		CHECK(!x11_muffin_tile(maxV | 4, edges));
	}
	CHECK(!x11_muffin_tile(maxV, 0x100 | 109));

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
	/* A phone can report an odd portrait height, which becomes the scan
	 * width after rotation. Place the other head against the real edge. */
	int width = 1004, height = 1873;
	CHECK(x11_layout_align(RR_Rotate_90, &width, &height));
	CHECK(width == 1004 && height == 1872);
	remote = desktop;
	CHECK(x11_layout_fit(&remote, 1, width, height));
	CHECK(at(remote.heads[1].box, 916, 0, 1004, 1872));
	CHECK(at(remote.heads[0].box, 0, 1872, 1920, 480));
	CHECK(!x11_layout_align(RR_Rotate_270, &width, &height));
	for (int gap = 1; gap <= 7; gap++)
	{
		height = 1872 + gap;
		CHECK(x11_layout_align(RR_Rotate_270 | RR_Reflect_X, &width, &height));
		CHECK(width == 1004 && height == 1872);
	}
	width = 1878;
	height = 1005;
	CHECK(x11_layout_align(RR_Rotate_0, &width, &height));
	CHECK(width == 1872 && height == 1005);
	CHECK(!x11_layout_align(RR_Rotate_180, &width, &height));
	width = 318;
	CHECK(!x11_layout_align(RR_Rotate_0, &width, &height));
	remote = desktop;
	CHECK(!x11_layout_fit(&remote, 2, 800, 600));
	CHECK(!x11_layout_fit(&remote, 1, 800, 199));
	CHECK(!x11_layout_fit(&remote, 1, 701, 480));
	CHECK(!x11_layout_fit(&remote, 1, 8192, 8192));
	CHECK(!x11_layout_fit(&remote, 1, 16384, 720));
	return EXIT_SUCCESS;
}
