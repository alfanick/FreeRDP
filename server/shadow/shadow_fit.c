/* SPDX-License-Identifier: Apache-2.0 */
#include <freerdp/config.h>
#include <freerdp/codec/color.h>

#include "shadow_fit.h"
#include "shadow_surface.h"

/* Use the actual picture, excluding the bars of the regular listener. Fitting
 * the desktop into the client canvas also bounds memory on tall displays. */
static BOOL fit_geometry(struct shadow_fit* fit, const rdpShadowSurface* src)
{
	const RECTANGLE_16 r = src->server->subsystem->captureContent;
	if (r.left >= r.right || r.top >= r.bottom || r.right > src->width || r.bottom > src->height ||
	    src->format != PIXEL_FORMAT_BGRX32)
		return FALSE;
	const UINT32 sw = r.right - r.left;
	const UINT32 sh = r.bottom - r.top;
	const UINT32 w = fit->canvas->width;
	const UINT32 h = fit->canvas->height;
	UINT32 pw = w;
	UINT32 ph = h;
	if (sw * h > sh * w)
		ph = MAX(1U, (w * sh + sw / 2) / sw);
	else
		pw = MAX(1U, (h * sw + sh / 2) / sh);
	const UINT32 x = (w - pw) / 2;
	const UINT32 y = (h - ph) / 2;
	fit->source = r;
	fit->picture = (RECTANGLE_16){ (UINT16)x, (UINT16)y, (UINT16)(x + pw), (UINT16)(y + ph) };
	return TRUE;
}

BOOL shadow_fit_set(rdpShadowClient* client, UINT32 width, UINT32 height)
{
	const BOOL clear = !width && !height;
	if (!client->dynamicPeer)
		return clear;
	rdpShadowServer* server = client->server;
	rdpShadowSurface* src = server->surface;
	EnterCriticalSection(&src->lock);
	struct shadow_fit* fit = client->fit;
	if (fit)
	{
		shadow_surface_free(fit->canvas);
		free(fit);
		client->fit = nullptr;
	}
	if (!clear && !server->shareSubRect && !server->subsystem->useVirtualScreen && width >= 200 &&
	    height >= 200 && width <= 8192 && height <= 8192 && !(width & 1) &&
	    width * height <= 16777216)
	{
		fit = calloc(1, sizeof(*fit));
		if (fit)
		{
			fit->canvas = shadow_surface_new(server, 0, 0, width, height);
			if (fit->canvas && fit_geometry(fit, src))
				client->fit = fit;
			else
			{
				shadow_surface_free(fit->canvas);
				free(fit);
			}
		}
	}
	const LONG size = client->fit ? (LONG)((height << 16) | width) : 0;
	const LONG old = InterlockedExchange(&client->fitSize, size);
	WINPR_UNUSED(old);
	LeaveCriticalSection(&src->lock);
	return clear || size != 0;
}

BOOL shadow_fit_size(rdpShadowClient* client, const rdpShadowSurface* surface, UINT32* width,
                     UINT32* height)
{
	const UINT32 size = client->dynamicPeer && surface == client->server->surface
	                        ? (UINT32)InterlockedCompareExchange(&client->fitSize, 0, 0)
	                        : 0;
	*width = size ? size & 0xffffU : surface->width;
	*height = size ? size >> 16 : surface->height;
	return size != 0;
}

const rdpShadowSurface* shadow_fit_render(rdpShadowClient* client, const rdpShadowSurface* surface)
{
	if (!client->dynamicPeer || surface != client->server->surface || !client->fit)
		return surface;
	struct shadow_fit* fit = client->fit;
	rdpShadowSurface* dst = fit->canvas;
	/* A layout change outside RDP can move the captured picture. Never read
	 * with stale offsets or leave pixels from an old frame in the bars. */
	const RECTANGLE_16 old = fit->source;
	if (!fit_geometry(fit, surface))
		return nullptr;
	if (memcmp(&old, &fit->source, sizeof(old)) != 0)
		memset(dst->data, 0, (size_t)dst->height * dst->scanline);
	const RECTANGLE_16 src = fit->source;
	const RECTANGLE_16 pic = fit->picture;
	const UINT32 sw = src.right - src.left, sh = src.bottom - src.top;
	const UINT32 pw = pic.right - pic.left, ph = pic.bottom - pic.top;
	if (!freerdp_image_scaling_supported() ||
	    !freerdp_image_scale(dst->data, dst->format, dst->scanline, pic.left, pic.top, pw, ph,
	                         surface->data, surface->format, surface->scanline, src.left, src.top,
	                         sw, sh))
	{
		/* A minimal FreeRDP build may lack both swscale and Cairo. */
		for (UINT32 y = 0; y < ph; y++)
		{
			const UINT32 sy = src.top + shadow_fit_axis(y, ph, sh);
			const UINT32* row = (const UINT32*)(surface->data + (size_t)sy * surface->scanline);
			UINT32* out = (UINT32*)(dst->data + (size_t)(pic.top + y) * dst->scanline);
			for (UINT32 x = 0; x < pw; x++)
				out[pic.left + x] = row[src.left + shadow_fit_axis(x, pw, sw)];
		}
	}
	return dst;
}

BOOL shadow_fit_cursor(rdpShadowClient* client, UINT32* x, UINT32* y)
{
	if (!client->dynamicPeer || !InterlockedCompareExchange(&client->fitSize, 0, 0))
		return TRUE;
	rdpShadowSurface* src = client->server->surface;
	EnterCriticalSection(&src->lock);
	const struct shadow_fit* fit = client->fit;
	const BOOL ok = fit && shadow_fit_map(&fit->source, &fit->picture, x, y);
	LeaveCriticalSection(&src->lock);
	return ok;
}
