// SPDX-License-Identifier: Apache-2.0
// One Progressive surface for the gateway viewer. No network, RDP state,
// credentials or media pipeline in this decoder.
#include <freerdp/config.h>
#include <freerdp/codec/progressive.h>
#include <freerdp/codec/color.h>
#include <freerdp/settings_types.h>
#include <emscripten.h>
#include <stdlib.h>

static PROGRESSIVE_CONTEXT* decoder;
static BYTE* image;
static UINT32 surface, width, height;

EMSCRIPTEN_KEEPALIVE void tiles_reset(void)
{
	progressive_context_free(decoder);
	decoder = NULL;
	free(image);
	image = NULL;
}

EM_JS(void, draw_tile, (int x, int y, int w, int h, const BYTE* src, int stride),
      { Module['webTile'](x, y, w, h, src, stride); })

EMSCRIPTEN_KEEPALIVE int tiles_decode(UINT32 id, UINT32 w, UINT32 h, UINT32 frame, BYTE* p,
                                      UINT32 length)
{
	if (id > UINT16_MAX || !w || !h || w > 8192 || h > 8192 || w * h > 16777216 || !length || !p)
		return 0;
	if (!decoder || id != surface || w != width || h != height)
	{
		tiles_reset();
		surface = id;
		width = w;
		height = h;
		image = calloc((size_t)w * h, 4);
		decoder = progressive_context_new_ex(FALSE, THREADING_FLAGS_DISABLE_THREADS);
		if (!image || !decoder || progressive_create_surface_context(decoder, id, w, h) < 0)
		{
			tiles_reset();
			return 0;
		}
	}

	REGION16 dirty;
	region16_init(&dirty);
	int ok = progressive_decompress(decoder, p, length, image, PIXEL_FORMAT_RGBA32, w * 4u, 0, 0,
	                                &dirty, id, frame) >= 0;
	UINT32 count = 0;
	const RECTANGLE_16* rects = region16_rects(&dirty, &count);
	for (UINT32 i = 0; ok && i < count; i++)
	{
		const RECTANGLE_16 r = rects[i];
		if (r.right > w || r.bottom > h || r.left >= r.right || r.top >= r.bottom)
		{
			ok = 0;
			break;
		}
		BYTE* base = image + (r.top * w + r.left) * 4u;
		for (UINT32 y = r.top; y < r.bottom; y++)
		{
			BYTE* row = image + y * w * 4u;
			for (UINT32 x = r.left; x < r.right; x++)
				row[x * 4u + 3] = 255;
		}
		draw_tile(r.left, r.top, r.right - r.left, r.bottom - r.top, base, w * 4u);
	}
	region16_uninit(&dirty);
	return ok;
}
