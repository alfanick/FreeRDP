/* SPDX-License-Identifier: Apache-2.0 */
#include <freerdp/config.h>
#include <winpr/sysinfo.h>
#include "shadow.h"
#include "shadow_rfx_dirty.h"
#include "shadow_detail.h"

/* Cache only full, lossless 64x64 tiles. An index collision costs an eviction,
 * never a false hit. The cache is local to one graphics surface. */
#define SLOT_COUNT 256
typedef struct
{
	UINT64 key;
	BYTE pixels[64 * 64 * 4];
} ShadowTile;

static UINT64 tile_key(const BYTE* src, UINT32 stride)
{
	UINT64 hash = 14695981039346656037ULL;
	for (size_t y = 0; y < 64; y += 4)
		for (size_t x = 0; x < 256; x += 16)
		{
			UINT32 value;
			memcpy(&value, src + y * stride + x, 4);
			hash = (hash ^ value) * 1099511628211ULL;
		}
	return (hash ^ (hash >> 32)) | (1ULL << 63);
}

static BOOL tile_equal(const ShadowTile* tile, const BYTE* src, UINT32 stride)
{
	for (size_t y = 0; y < 64; y++)
		if (memcmp(tile->pixels + y * 256, src + y * stride, 256))
			return FALSE;
	return TRUE;
}

static BOOL solid(const BYTE* src, UINT32 stride, UINT32 w, UINT32 h)
{
	if (w > 1 && memcmp(src, src + 4, 4 * (w - 1)))
		return FALSE;
	for (size_t y = 1; y < h; y++)
		if (memcmp(src, src + y * stride, w * 4))
			return FALSE;
	return TRUE;
}

static BOOL ui_tile(const BYTE* src, UINT32 stride, UINT32 w, UINT32 h)
{
	/* Flat spans and sharp boundaries are common in text and menus. Avoid
	 * paying lossless RGB costs for photographs on the AVC path. */
	unsigned flat = 0, total = 0;
	for (size_t y = 0; y < h; y += 4)
		for (size_t x = 1; x < w; x += 4)
		{
			total++;
			if (!memcmp(src + y * stride + x * 4, src + y * stride + (x - 1) * 4, 3))
				flat++;
		}
	return flat * 3 > total * 2;
}

static BOOL grid(ShadowPerformance* p, UINT32 w, UINT32 h)
{
	const size_t n = ((w + 63) / 64) * ((h + 63) / 64);
	if (p->dirtyCount == n && p->dirty)
		return TRUE;
	free(p->dirty);
	p->dirtyCount = n;
	p->pending = 0;
	p->dirty = calloc(n, 1);
	return p->dirty != nullptr;
}

static size_t index_of(UINT32 width, const RFX_RECT* tile)
{
	return (tile->y / 64) * ((width + 63) / 64) + tile->x / 64;
}

static void mark(ShadowPerformance* p, size_t index, BYTE state)
{
	if (!p->dirty || index >= p->dirtyCount)
		return;
	if (!p->dirty[index] && state)
		p->pending++;
	else if (p->dirty[index] && !state)
		p->pending--;
	p->dirty[index] = state;
}

static RECTANGLE_16 rect(const RFX_RECT* t)
{
	return (RECTANGLE_16){ t->x, t->y, (UINT16)(t->x + t->width), (UINT16)(t->y + t->height) };
}

static BOOL planar(rdpShadowEncoder* e, RDPGFX_SURFACE_COMMAND* cmd, const RFX_RECT* t,
                   const BYTE* src, UINT32 stride)
{
	RdpgfxServerContext* gfx = e->client->rdpgfx;
	if (shadow_encoder_prepare(e, FREERDP_CODEC_PLANAR) < 0 ||
	    !freerdp_bitmap_planar_context_reset(e->planar, t->width, t->height))
		return FALSE;
	freerdp_planar_topdown_image(e->planar, TRUE);
	RDPGFX_SURFACE_COMMAND plane = *cmd;
	plane.codecId = RDPGFX_CODECID_PLANAR;
	plane.left = t->x;
	plane.top = t->y;
	plane.width = t->width;
	plane.height = t->height;
	plane.right = plane.left + plane.width;
	plane.bottom = plane.top + plane.height;
	plane.length = 0;
	plane.data = freerdp_bitmap_compress_planar(e->planar, src, PIXEL_FORMAT_BGRX32, t->width,
	                                            t->height, stride, nullptr, &plane.length);
	if (!plane.data)
		return FALSE;
	const UINT rc = gfx->SurfaceCommand(gfx, &plane);
	free(plane.data);
	if (rc == CHANNEL_RC_OK)
		e->perf.sentCodecId = plane.codecId;
	e->perf.planar++;
	e->perf.frameBytes += plane.length;
	return rc == CHANNEL_RC_OK;
}

static BOOL draw_cached(rdpShadowEncoder* e, RDPGFX_SURFACE_COMMAND* cmd, const RFX_RECT* t,
                        const BYTE* src, UINT32 stride)
{
	ShadowPerformance* p = &e->perf;
	RdpgfxServerContext* gfx = e->client->rdpgfx;
	if (t->width != 64 || t->height != 64 || !gfx->SurfaceToCache || !gfx->CacheToSurface ||
	    !gfx->EvictCacheEntry)
		return planar(e, cmd, t, src, stride);
	if (!p->cache)
		p->cache = calloc(SLOT_COUNT, sizeof(ShadowTile));
	if (!p->cache)
		return planar(e, cmd, t, src, stride);
	const UINT64 key = tile_key(src, stride);
	const UINT16 slot = (UINT16)(key % SLOT_COUNT);
	ShadowTile* tile = &((ShadowTile*)p->cache)[slot];
	if (tile->key == key && tile_equal(tile, src, stride))
	{
		RDPGFX_POINT16 dest = { t->x, t->y };
		RDPGFX_CACHE_TO_SURFACE_PDU hit = { slot + 1, cmd->surfaceId, 1, &dest };
		p->hits++;
		return gfx->CacheToSurface(gfx, &hit) == CHANNEL_RC_OK;
	}
	if (!planar(e, cmd, t, src, stride))
		return FALSE;
	const RDPGFX_EVICT_CACHE_ENTRY_PDU evict = { slot + 1 };
	const RDPGFX_SURFACE_TO_CACHE_PDU store = { cmd->surfaceId, key, slot + 1, rect(t) };
	if ((tile->key && gfx->EvictCacheEntry(gfx, &evict) != CHANNEL_RC_OK) ||
	    gfx->SurfaceToCache(gfx, &store) != CHANNEL_RC_OK)
		return FALSE;
	tile->key = key;
	for (size_t y = 0; y < 64; y++)
		memcpy(tile->pixels + y * 256, src + y * stride, 256);
	return TRUE;
}

BOOL shadow_detail_filter(rdpShadowEncoder* e, RDPGFX_SURFACE_COMMAND* cmd, const BYTE* data,
                          UINT32 stride, RFX_RECT* tiles, UINT16* count, UINT32 level,
                          BOOL progressive, BOOL moved)
{
	ShadowPerformance* p = &e->perf;
	RdpgfxServerContext* gfx = e->client->rdpgfx;
	if (!grid(p, cmd->width, cmd->height))
		return FALSE;
	if (e->progressive && p->scrollUntil && e->gfxSnapshotValid && p->pending)
	{
		/* A copied video tile no longer has a valid upgrade reference. */
		for (size_t i = 0; i < p->dirtyCount; i++)
			if (p->dirty[i] == 3)
				p->dirty[i] = 1;
	}
	if (moved)
	{
		p->copies++;
		if (e->progressive)
			progressive_invalidate(e->progressive, nullptr);
		if (p->pending)
		{
			/* The source and destination may overlap. Rebuild full quality from the
			 * committed snapshot when motion settles, never upgrade stale residuals. */
			memset(p->dirty, 1, p->dirtyCount);
			p->pending = (UINT32)p->dirtyCount;
		}
	}
	const BOOL small = *count <= (p->quality == 2 ? 16 : 6) &&
	                   freerdp_settings_get_bool(e->client->context.settings, FreeRDP_GfxPlanar);
	RECTANGLE_16 fills[256];
	UINT16 nfill = 0, kept = 0;
	RDPGFX_COLOR32 color = { 0 };
	REGION16 other;
	region16_init(&other);
	BOOL ok = TRUE;
	for (UINT16 i = 0; i < *count; i++)
	{
		const RFX_RECT t = tiles[i];
		const BYTE* src = data + t.y * (size_t)stride + t.x * 4;
		const size_t idx = index_of(cmd->width, &t);
		const RECTANGLE_16 r = rect(&t);
		if (gfx->SolidFill && nfill < ARRAYSIZE(fills) && (!nfill || !memcmp(src, &color, 3)) &&
		    solid(src, stride, t.width, t.height))
		{
			memcpy(&color, src, 3);
			color.XA = 0xff;
			fills[nfill++] = r;
		}
		else if (small && ui_tile(src, stride, t.width, t.height))
		{
			if (!draw_cached(e, cmd, &t, src, stride))
			{
				ok = FALSE;
				break;
			}
		}
		else
		{
			const BOOL sharpen =
			    p->quality == 2 &&
			    freerdp_settings_get_bool(e->client->context.settings, FreeRDP_GfxPlanar);
			mark(p, idx, level ? (progressive ? 2 : 1) : (sharpen ? 3 : 0));
			tiles[kept++] = t;
			continue;
		}
		if (!region16_union_rect(&other, &other, &r))
		{
			ok = FALSE;
			break;
		}
		mark(p, idx, 0);
	}
	if (ok && nfill)
	{
		const RDPGFX_SOLID_FILL_PDU fill = { cmd->surfaceId, color, nfill, fills };
		ok = gfx->SolidFill(gfx, &fill) == CHANNEL_RC_OK;
		p->fills += nfill;
	}
	if (e->progressive && !region16_is_empty(&other))
		progressive_invalidate(e->progressive, &other);
	region16_uninit(&other);
	*count = kept;
	return ok;
}

/* H.264 video stays full resolution. Keep exact source pixels for text-like
 * areas so they can be overlaid without mutating the video reference chain. */
void shadow_detail_avc(rdpShadowEncoder* e, const BYTE* src, UINT32 stride,
                       const RDPGFX_SURFACE_COMMAND* cmd, const RECTANGLE_16* damage)
{
	if (!e->adaptive ||
	    !freerdp_settings_get_bool(e->client->context.settings, FreeRDP_GfxPlanar) ||
	    e->server->shareSubRect || !grid(&e->perf, cmd->width, cmd->height))
		return;
	ShadowPerformance* p = &e->perf;
	if (p->video != src || p->stride != stride)
		return;
	for (UINT32 y = damage->top / 64; y < (damage->bottom + 63u) / 64; y++)
		for (UINT32 x = damage->left / 64; x < (damage->right + 63u) / 64; x++)
			mark(p, y * ((p->width + 63) / 64) + x, 3);
}

/* No XDamage is required for the last pass. Only read the encoder's own
 * snapshot, never the live desktop being captured by the subsystem thread. */
BOOL shadow_detail_idle(rdpShadowEncoder* e)
{
	ShadowPerformance* p = &e->perf;
	const UINT64 now = GetTickCount64();
	if (!p->pending || now < p->deadline || p->forceRefresh || !p->codec)
		return TRUE;
	const BOOL avc =
	    !strncmp(p->codec, "AVC", 3) || !strcmp(p->codec, "AV1") || !strcmp(p->codec, "HEVC420");
	if (!avc && !e->gfxSnapshotValid)
		return TRUE;
	const UINT32 width = avc ? p->width : e->gfxSnapshotWidth;
	const UINT32 height = avc ? p->height : e->gfxSnapshotHeight;
	const UINT32 stride = avc ? p->stride : e->gfxSnapshotStep;
	const BYTE* src = avc ? p->video : e->gfxSnapshot;
	if (!width || !height || !stride || height > UINT32_MAX / stride)
		return FALSE;
	const UINT32 cols = (width + 63) / 64;
	if (p->dirtyCount != cols * ((height + 63) / 64))
		return FALSE;
	RdpgfxServerContext* gfx = e->client->rdpgfx;
	BYTE kind = 0;
	RFX_RECT tiles[64];
	UINT16 n = 0;
	const UINT32 budget = MAX(4096u, e->targetBitrate / (8 * p->fps));
	REGION16 region;
	region16_init(&region);
	BOOL ok = FALSE;
	wStream* stream = nullptr;
	RDPGFX_SURFACE_COMMAND cmd = { .surfaceId = e->client->surfaceId,
		                           .format = PIXEL_FORMAT_BGRX32,
		                           .width = width,
		                           .height = height,
		                           .right = width,
		                           .bottom = height };
	for (size_t i = 0; i < p->dirtyCount && n < ARRAYSIZE(tiles); i++)
	{
		if (!p->dirty[i] || (kind && p->dirty[i] != kind))
			continue;
		kind = p->dirty[i];
		const UINT32 x = (UINT32)(i % cols) * 64, y = (UINT32)(i / cols) * 64;
		tiles[n] = (RFX_RECT){ (UINT16)x, (UINT16)y, (UINT16)MIN(width - x, 64u),
			                   (UINT16)MIN(height - y, 64u) };
		if (kind == 3)
		{
			const BYTE* pixel = src + y * (size_t)stride + x * 4;
			if (!ui_tile(pixel, stride, tiles[n].width, tiles[n].height) ||
			    solid(pixel, stride, tiles[n].width, tiles[n].height))
			{
				mark(p, i, 0);
				continue;
			}
		}
		const RECTANGLE_16 r = rect(&tiles[n++]);
		if (!region16_union_rect(&region, &region, &r))
			goto out;
		if (n >= MAX(1u, budget / (kind == 3 ? 8000u : 1800u)))
			break;
	}
	if (!n)
	{
		/* A scan of photographic tiles may have skipped a different
		 * kind of pending work. It will run on the next tick. */
		ok = TRUE;
		goto out;
	}
	if (kind != 3 && e->progressive && !strcmp(p->codec, "Progressive"))
	{
		int rc = 0;
		if (kind == 2)
			rc = progressive_compress_upgrade(e->progressive, src, stride * height,
			                                  PIXEL_FORMAT_BGRX32, width, height, stride, &region,
			                                  &cmd.data, &cmd.length);
		if (rc > 0)
			p->upgrades++;
		else
		{
			if (!progressive_context_set_compression(e->progressive, 0) ||
			    progressive_compress(e->progressive, src, stride * height, PIXEL_FORMAT_BGRX32,
			                         width, height, stride, &region, &cmd.data, &cmd.length) <= 0)
				goto out;
		}
		cmd.codecId = RDPGFX_CODECID_CAPROGRESSIVE;
	}
	else if (kind != 3)
	{
		stream = Stream_New(nullptr, 4096);
		if (!stream || !e->rfx || !rfx_context_set_compression(e->rfx, 0) ||
		    !rfx_compose_message(e->rfx, stream, tiles, n, src, width, height, stride) ||
		    Stream_GetPosition(stream) > UINT32_MAX)
			goto out;
		cmd.codecId = RDPGFX_CODECID_CAVIDEO;
		cmd.data = Stream_Buffer(stream);
		cmd.length = (UINT32)Stream_GetPosition(stream);
	}
	SYSTEMTIME time;
	GetSystemTime(&time);
	const RDPGFX_START_FRAME_PDU start = { .frameId = shadow_encoder_create_frame_id(e),
		                                   .timestamp =
		                                       (UINT32)(time.wHour << 22U | time.wMinute << 16U |
		                                                time.wSecond << 10U | time.wMilliseconds) };
	const RDPGFX_END_FRAME_PDU end = { .frameId = start.frameId };
	if (kind == 3)
	{
		if (gfx->StartFrame(gfx, &start) != CHANNEL_RC_OK)
			goto out;
		for (UINT16 i = 0; i < n; i++)
		{
			const RFX_RECT* t = &tiles[i];
			if (!draw_cached(e, &cmd, t, src + t->y * (size_t)stride + t->x * 4, stride))
				goto out;
		}
		if (gfx->EndFrame(gfx, &end) != CHANNEL_RC_OK)
			goto out;
		if (e->progressive)
			progressive_invalidate(e->progressive, &region);
	}
	else
	{
		if (gfx->SurfaceFrameCommand(gfx, &cmd, &start, &end) != CHANNEL_RC_OK)
			goto out;
		p->sentCodecId = cmd.codecId;
	}
	for (UINT16 i = 0; i < n; i++)
		mark(p, index_of(width, &tiles[i]),
		     kind != 3 && p->quality == 2 &&
		             freerdp_settings_get_bool(e->client->context.settings, FreeRDP_GfxPlanar)
		         ? 3
		         : 0);
	p->refinements += n;
	p->frameBytes += cmd.length;
	p->refining = TRUE;
	shadow_performance_sent(e, now);
	p->refining = FALSE;
	ok = TRUE;
out:
	Stream_Free(stream, TRUE);
	region16_uninit(&region);
	return ok;
}
