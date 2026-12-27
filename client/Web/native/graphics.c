// SPDX-License-Identifier: Apache-2.0
// One Shadow output per worker. The browser owns the composite surface. The
// scratch buffer here only holds the regions written by non-video codecs.
#include "worker.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>
#include <freerdp/codec/color.h>
#include <freerdp/codec/planar.h>
#include <freerdp/codec/progressive.h>
#include <freerdp/codec/region.h>

static struct
{
	UINT16 id, width, height;
	BYTE* pixels;
	PROGRESSIVE_CONTEXT* progressive;
	BITMAP_PLANAR_CONTEXT* planar;
} surface;

/* The channel owns frame construction. The main loop receives presentation
 * notices. Do not interleave its acknowledgements with StartFrame accounting. */
static pthread_mutex_t frameLock = PTHREAD_MUTEX_INITIALIZER;
static struct
{
	RdpgfxClientContext* gfx;
	pcRdpgfxCapsAdvertise advertise;
	BYTE flags;
	BOOL building;
	UINT32 id, decoded;
	struct
	{
		UINT32 id, depth;
	} pending[256];
	unsigned sent, shown, queued;
} frames;

static void clear_surface(void)
{
	progressive_context_free(surface.progressive);
	freerdp_bitmap_planar_context_free(surface.planar);
	free(surface.pixels);
	memset(&surface, 0, sizeof(surface));
}

static UINT open_channel(WINPR_ATTR_UNUSED RdpgfxClientContext* gfx, BOOL* caps,
                         BOOL* automaticAcks)
{
	*automaticAcks = FALSE;
	*caps = TRUE;
	return CHANNEL_RC_OK;
}

static UINT advertise(RdpgfxClientContext* gfx,
                      WINPR_ATTR_UNUSED const RDPGFX_CAPS_ADVERTISE_PDU* ignored)
{
	/* The codecs are supplied by WebCodecs. Local software decoder discovery
	 * cannot determine which video formats the browser can consume. Use 8.1
	 * for AVC420 because the later AVC capsets would imply AVC444 support. */
	RDPGFX_CAPSET offers[3] = { { RDPGFX_CAPVERSION_8, 4, RDPGFX_CAPS_FLAG_SMALL_CACHE },
		                        { RDPGFX_CAPVERSION_81, 4, RDPGFX_CAPS_FLAG_SMALL_CACHE } };
	UINT16 count = 2;
	if (frames.flags & WEB_AVC_FLAG)
		offers[1].flags |= RDPGFX_CAPS_FLAG_AVC420_ENABLED;
#if defined(WITH_GFX_AZURE)
	if (frames.flags & WEB_HEVC_FLAG)
		offers[count++] =
		    (RDPGFX_CAPSET){ RDPGFX_CAPVERSION_112, 4,
			                 RDPGFX_CAPS_FLAG_SMALL_CACHE | RDPGFX_CAPS_FLAG_SCALEDMAP_DISABLE |
			                     RDPGFX_CAPS_FLAG_AVC_DISABLED | RDPGFX_CAPS_FLAG_HEVC_ENABLE };
#endif
	const RDPGFX_CAPS_ADVERTISE_PDU caps = { .capsSetCount = count, .capsSets = offers };
	return frames.advertise(gfx, &caps);
}

static UINT start_frame(RdpgfxClientContext* gfx, const RDPGFX_START_FRAME_PDU* p)
{
	pthread_mutex_lock(&frameLock);
	const BOOL ok = !frames.building && frames.gfx == gfx;
	frames.building = TRUE;
	frames.id = p->frameId;
	pthread_mutex_unlock(&frameLock);
	return ok ? CHANNEL_RC_OK : ERROR_INVALID_DATA;
}

static UINT end_frame(RdpgfxClientContext* gfx, const RDPGFX_END_FRAME_PDU* p)
{
	pthread_mutex_lock(&frameLock);
	const BOOL valid = frames.gfx == gfx && frames.building && frames.id == p->frameId &&
	                   frames.queued - frames.sent < ARRAYSIZE(frames.pending);
	if (valid)
		frames.pending[frames.queued++ % ARRAYSIZE(frames.pending)].id = p->frameId;
	frames.building = FALSE;
	pthread_mutex_unlock(&frameLock);
	BYTE msg[5] = { WEB_END_FRAME };
	put32(msg + 1, p->frameId);
	return valid && emit(msg, sizeof(msg), NULL, 0) ? CHANNEL_RC_OK : ERROR_INVALID_DATA;
}

BOOL graphics_ack(UINT32 id, UINT32 depth)
{
	pthread_mutex_lock(&frameLock);
	const size_t slot = frames.shown % ARRAYSIZE(frames.pending);
	const BOOL valid = frames.gfx && frames.shown != frames.queued && frames.pending[slot].id == id;
	if (valid)
	{
		/* A snapshot per presented frame, never a sum over outstanding frames. */
		frames.pending[slot].depth = depth;
		frames.shown++;
	}
	pthread_mutex_unlock(&frameLock);
	return valid;
}

BOOL graphics_flush(void)
{
	BOOL ok = TRUE;
	pthread_mutex_lock(&frameLock);
	while (frames.gfx && !frames.building && frames.sent != frames.shown)
	{
		const size_t slot = frames.sent % ARRAYSIZE(frames.pending);
		const RDPGFX_FRAME_ACKNOWLEDGE_PDU ack = {
			.queueDepth = frames.pending[slot].depth,
			.frameId = frames.pending[slot].id,
			.totalFramesDecoded = ++frames.decoded
		};
		if (frames.gfx->FrameAcknowledge(frames.gfx, &ack) != CHANNEL_RC_OK)
		{
			ok = FALSE;
			break;
		}
		frames.sent++;
	}
	pthread_mutex_unlock(&frameLock);
	return ok;
}

static UINT create_surface(WINPR_ATTR_UNUSED RdpgfxClientContext* gfx,
                           const RDPGFX_CREATE_SURFACE_PDU* p)
{
	if (!valid_size(p->width, p->height) || surface.width)
		return ERROR_INVALID_DATA;
	surface.id = p->surfaceId;
	surface.width = p->width;
	surface.height = p->height;
	BYTE msg[5] = { WEB_SIZE };
	put16(msg + 1, p->width);
	put16(msg + 3, p->height);
	return emit(msg, sizeof(msg), NULL, 0) ? CHANNEL_RC_OK : ERROR_WRITE_FAULT;
}

static UINT delete_surface(WINPR_ATTR_UNUSED RdpgfxClientContext* gfx,
                           const RDPGFX_DELETE_SURFACE_PDU* p)
{
	/* The channel probes DeleteSurface before every CreateSurface, even
	 * for an ID that has never been used. */
	if (surface.width && p->surfaceId == surface.id)
		clear_surface();
	return CHANNEL_RC_OK;
}

static BOOL inside(const RECTANGLE_16* rect)
{
	return rect->left < rect->right && rect->top < rect->bottom && rect->right <= surface.width &&
	       rect->bottom <= surface.height;
}

static void set_rect(BYTE* msg, UINT16 x, UINT16 y, UINT16 w, UINT16 h)
{
	put16(msg + 1, x);
	put16(msg + 3, y);
	put16(msg + 5, w);
	put16(msg + 7, h);
}

static UINT copy_rect(WINPR_ATTR_UNUSED RdpgfxClientContext* gfx,
                      const RDPGFX_SURFACE_TO_SURFACE_PDU* p)
{
	const RECTANGLE_16* r = &p->rectSrc;
	if (p->surfaceIdSrc != surface.id || p->surfaceIdDest != surface.id || !inside(r))
		return ERROR_INVALID_DATA;
	const UINT16 w = r->right - r->left;
	const UINT16 h = r->bottom - r->top;
	BYTE msg[13] = { WEB_COPY };
	set_rect(msg, r->left, r->top, w, h);
	for (UINT16 i = 0; i < p->destPtsCount; i++)
	{
		const RDPGFX_POINT16* dest = &p->destPts[i];
		if (dest->x + w > surface.width || dest->y + h > surface.height)
			return ERROR_INVALID_DATA;
		put16(msg + 9, dest->x);
		put16(msg + 11, dest->y);
		if (!emit(msg, sizeof(msg), NULL, 0))
			return ERROR_WRITE_FAULT;
	}
	return CHANNEL_RC_OK;
}

static UINT fill(WINPR_ATTR_UNUSED RdpgfxClientContext* gfx, const RDPGFX_SOLID_FILL_PDU* p)
{
	if (p->surfaceId != surface.id)
		return ERROR_INVALID_DATA;
	BYTE msg[13] = { WEB_FILL };
	msg[9] = p->fillPixel.R;
	msg[10] = p->fillPixel.G;
	msg[11] = p->fillPixel.B;
	msg[12] = 255;
	for (UINT16 i = 0; i < p->fillRectCount; i++)
	{
		const RECTANGLE_16* r = &p->fillRects[i];
		if (!inside(r))
			return ERROR_INVALID_DATA;
		set_rect(msg, r->left, r->top, r->right - r->left, r->bottom - r->top);
		if (!emit(msg, sizeof(msg), NULL, 0))
			return ERROR_WRITE_FAULT;
	}
	return CHANNEL_RC_OK;
}

static UINT video(const RDPGFX_SURFACE_COMMAND* cmd, BYTE op, const RDPGFX_H264_METABLOCK* meta,
                  const BYTE* data, UINT32 size)
{
	if (!size || !data || meta->numRegionRects > UINT16_MAX)
		return ERROR_INVALID_DATA;
	const size_t length = 11u + 8u * meta->numRegionRects;
	BYTE* header = malloc(length);
	if (!header)
		return CHANNEL_RC_NO_MEMORY;
	header[0] = op;
	set_rect(header, cmd->left, cmd->top, cmd->width, cmd->height);
	put16(header + 9, meta->numRegionRects);
	for (UINT32 i = 0; i < meta->numRegionRects; i++)
	{
		const RECTANGLE_16* r = &meta->regionRects[i];
		if (!inside(r))
		{
			free(header);
			return ERROR_INVALID_DATA;
		}
		BYTE* rect = header + 11 + 8 * i;
		put16(rect, r->left);
		put16(rect + 2, r->top);
		put16(rect + 4, r->right);
		put16(rect + 6, r->bottom);
	}
	/* The channel owns the original Annex B buffer until this callback returns. */
	const BOOL ok = emit(header, length, data, size);
	free(header);
	return ok ? CHANNEL_RC_OK : ERROR_WRITE_FAULT;
}

static UINT pixels(const RECTANGLE_16* rect)
{
	if (!inside(rect))
		return ERROR_INVALID_DATA;
	const UINT16 width = rect->right - rect->left;
	const UINT32 row = width * 4u;
	/* Bound each compressed strip and scratch buffer to about one MiB. */
	const UINT16 rows = MIN(rect->bottom - rect->top, 1048576u / row);
	const uLong bound = compressBound(row * rows);
	BYTE* packed = malloc(row * rows);
	BYTE* compressed = malloc(bound);
	UINT result = CHANNEL_RC_NO_MEMORY;
	if (!packed || !compressed)
		goto out;
	for (UINT16 y = rect->top; y < rect->bottom; y += rows)
	{
		const UINT16 h = MIN(rect->bottom - y, rows);
		for (UINT16 i = 0; i < h; i++)
			memcpy(packed + row * i, surface.pixels + 4u * ((y + i) * surface.width + rect->left),
			       row);
		/* Shadow's XRGB surface has no alpha. Progressive writes zero in the
		 * unused byte, which a browser would render as fully transparent. */
		for (size_t i = 3; i < row * h; i += 4)
			packed[i] = 255;
		uLongf length = bound;
		if (compress2(compressed, &length, packed, row * h, Z_BEST_SPEED) != Z_OK)
		{
			result = ERROR_INTERNAL_ERROR;
			goto out;
		}
		BYTE msg[9] = { WEB_PIXELS };
		set_rect(msg, rect->left, y, width, h);
		if (!emit(msg, sizeof(msg), compressed, length))
		{
			result = ERROR_WRITE_FAULT;
			goto out;
		}
	}
	result = CHANNEL_RC_OK;
out:
	free(packed);
	free(compressed);
	return result;
}

static UINT progressive(const RDPGFX_SURFACE_COMMAND* cmd)
{
	if (!surface.progressive)
	{
		surface.progressive = progressive_context_new(FALSE);
		if (!surface.progressive ||
		    progressive_create_surface_context(surface.progressive, surface.id, surface.width,
		                                       surface.height) < 0)
			return CHANNEL_RC_NO_MEMORY;
	}
	REGION16 dirty;
	region16_init(&dirty);
	const INT32 rc = progressive_decompress(surface.progressive, cmd->data, cmd->length,
	                                        surface.pixels, PIXEL_FORMAT_RGBA32, surface.width * 4u,
	                                        0, 0, &dirty, surface.id, frames.id);
	UINT result = rc < 0 ? ERROR_INVALID_DATA : CHANNEL_RC_OK;
	UINT32 count = 0;
	const RECTANGLE_16* rects = region16_rects(&dirty, &count);
	for (UINT32 i = 0; result == CHANNEL_RC_OK && i < count; i++)
		result = pixels(&rects[i]);
	region16_uninit(&dirty);
	return result;
}

static UINT surface_command(WINPR_ATTR_UNUSED RdpgfxClientContext* gfx,
                            const RDPGFX_SURFACE_COMMAND* cmd)
{
	if (!surface.width || cmd->surfaceId != surface.id || cmd->right > surface.width ||
	    cmd->bottom > surface.height)
		return ERROR_INVALID_DATA;
	if (cmd->codecId == RDPGFX_CODECID_AVC420)
	{
		const RDPGFX_AVC420_BITMAP_STREAM* stream = cmd->extra;
		if (!stream || !(frames.flags & WEB_AVC_FLAG))
			return ERROR_INVALID_DATA;
		return video(cmd, WEB_AVC, &stream->meta, stream->data, stream->length);
	}
#if defined(WITH_GFX_AZURE)
	if (cmd->codecId == RDPGFX_CODECID_HEVC420)
	{
		const RDPGFX_HEVC_BITMAP_STREAM* stream = cmd->extra;
		if (!stream || !(frames.flags & WEB_HEVC_FLAG))
			return ERROR_INVALID_DATA;
		return video(cmd, WEB_HEVC, &stream->meta, stream->data, stream->length);
	}
#endif

	if (cmd->codecId == RDPGFX_CODECID_CAPROGRESSIVE && (frames.flags & WEB_TILES_FLAG))
	{
		/* Progressive state spans updates on a surface. WEB_SIZE on every
		 * creation tells the browser to discard the prior decoder context. */
		BYTE header[11] = { WEB_PROGRESSIVE };
		put16(header + 1, surface.id);
		put16(header + 3, surface.width);
		put16(header + 5, surface.height);
		put32(header + 7, frames.id);
		return emit(header, sizeof(header), cmd->data, cmd->length) ? CHANNEL_RC_OK
		                                                            : ERROR_WRITE_FAULT;
	}
	if (!surface.pixels)
		surface.pixels = calloc((size_t)surface.width * surface.height, 4);
	if (!surface.pixels)
		return CHANNEL_RC_NO_MEMORY;
	if (cmd->codecId == RDPGFX_CODECID_CAPROGRESSIVE)
		return progressive(cmd);
	const RECTANGLE_16 r = { cmd->left, cmd->top, cmd->right, cmd->bottom };
	if (!inside(&r))
		return ERROR_INVALID_DATA;
	if (cmd->codecId == RDPGFX_CODECID_PLANAR)
	{
		if (!surface.planar)
			surface.planar = freerdp_bitmap_planar_context_new(0, 64, 64);
		if (!surface.planar || !freerdp_bitmap_decompress_planar(
		                           surface.planar, cmd->data, cmd->length, cmd->width, cmd->height,
		                           surface.pixels, PIXEL_FORMAT_RGBA32, surface.width * 4u,
		                           cmd->left, cmd->top, surface.width, surface.height, FALSE))
			return ERROR_INVALID_DATA;
	}
	else if (cmd->codecId == RDPGFX_CODECID_UNCOMPRESSED)
	{
		if (cmd->length < cmd->width * cmd->height * 4u ||
		    !freerdp_image_copy(surface.pixels, PIXEL_FORMAT_RGBA32, surface.width * 4u, cmd->left,
		                        cmd->top, cmd->width, cmd->height, cmd->data, cmd->format,
		                        cmd->width * 4u, 0, 0, NULL, FREERDP_FLIP_NONE))
			return ERROR_INVALID_DATA;
	}
	else
		return ERROR_NOT_SUPPORTED;
	return pixels(&r);
}

BOOL graphics_open(RdpgfxClientContext* gfx, BYTE flags)
{
	if (!gfx || !gfx->CapsAdvertise || !gfx->FrameAcknowledge)
		return FALSE;
	pthread_mutex_lock(&frameLock);
	frames.gfx = gfx;
	frames.flags = flags;
	frames.advertise = gfx->CapsAdvertise;
	gfx->OnOpen = open_channel;
	gfx->CapsAdvertise = advertise;
	gfx->StartFrame = start_frame;
	gfx->EndFrame = end_frame;
	gfx->CreateSurface = create_surface;
	gfx->DeleteSurface = delete_surface;
	gfx->SurfaceCommand = surface_command;
	gfx->SurfaceToSurface = copy_rect;
	gfx->SolidFill = fill;
	pthread_mutex_unlock(&frameLock);
	return TRUE;
}

void graphics_close(void)
{
	pthread_mutex_lock(&frameLock);
	if (frames.gfx)
		frames.gfx->CapsAdvertise = frames.advertise;
	memset(&frames, 0, sizeof(frames));
	clear_surface();
	pthread_mutex_unlock(&frameLock);
}
