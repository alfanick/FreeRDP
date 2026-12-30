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

void shadow_detail_cancel(ShadowPerformance* p)
{
	free(p->handoff.tiles);
	memset(&p->handoff, 0, sizeof(p->handoff));
}

/* On a network recovery the predictor releases its activity grid. A busy
 * animation could otherwise reset the normal quiet deadline forever. Keep
 * just the pending membership, never a second copy of the screen. */
void shadow_detail_transition(ShadowPerformance* p, UINT64 now)
{
	if (p->predictive.active)
	{
		const BOOL interrupted = p->handoff.tiles != nullptr;
		if (interrupted)
			shadow_detail_cancel(p);
		/* CPU pressure can outlast the poor link. Keep this armed until
		 * the activity grid is actually released. */
		if ((!p->predictive.cpuOnly || interrupted) && !p->quality &&
		    p->predictive.mode == SHADOW_PREDICT_AUTO)
			p->handoff.network = TRUE;
		return;
	}
	if (p->handoff.tiles && now >= p->handoff.expires)
		shadow_detail_cancel(p);
	if (!p->handoff.network)
		return;
	p->handoff.network = FALSE;
	if (!p->pending || !p->dirty || p->quality || p->predictive.mode != SHADOW_PREDICT_AUTO)
		return;
	p->handoff.tiles = malloc(p->dirtyCount);
	if (!p->handoff.tiles)
		return;
	memcpy(p->handoff.tiles, p->dirty, p->dirtyCount);
	p->handoff.left = p->pending;
	p->handoff.due = now + 260;
	p->handoff.expires = now + 12000;
	p->handoff.keys = shadow_device_counter(&p->devices, SD_INPUT_KEYBOARD);
}

static void retire(ShadowPerformance* p, size_t i)
{
	if (p->handoff.tiles && i < p->dirtyCount && p->handoff.tiles[i])
	{
		p->handoff.tiles[i] = 0;
		if (--p->handoff.left == 0)
			shadow_detail_cancel(p);
	}
}

static BOOL grid(ShadowPerformance* p, UINT32 w, UINT32 h)
{
	const size_t n = ((w + 63) / 64) * ((h + 63) / 64);
	if (p->dirtyCount == n && p->dirty)
		return TRUE;
	if (p->handoff.tiles)
		shadow_detail_cancel(p);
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
	retire(p, index);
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
	/* At a narrow right screen edge RLE can expand beyond the Planar
	 * scratch space. Raw planes are bounded even for a one-pixel column. */
	BITMAP_PLANAR_CONTEXT* raw = nullptr;
	if (t->width < 16)
	{
		const DWORD flags =
		    freerdp_settings_get_bool(e->client->context.settings, FreeRDP_DrawAllowSkipAlpha)
		        ? PLANAR_FORMAT_HEADER_NA
		        : 0;
		raw = freerdp_bitmap_planar_context_new(flags, t->width, t->height);
		if (!raw)
			return FALSE;
		freerdp_planar_topdown_image(raw, TRUE);
	}
	plane.data =
	    freerdp_bitmap_compress_planar(raw ? raw : e->planar, src, PIXEL_FORMAT_BGRX32, t->width,
	                                   t->height, stride, nullptr, &plane.length);
	if (raw)
		freerdp_bitmap_planar_context_free(raw);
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

/* A copy can propagate quantization error to its destination. Mark just
 * those cells for a native repair and discard stale upgrade references. */
void shadow_detail_copy(rdpShadowEncoder* e, const RDPGFX_SURFACE_TO_SURFACE_PDU* move)
{
	ShadowPerformance* p = &e->perf;
	ShadowActivity* a = &p->activity;
	const UINT32 w = move->rectSrc.right - move->rectSrc.left,
	             h = move->rectSrc.bottom - move->rectSrc.top;
	const UINT32 left = move->destPts[0].x, top = move->destPts[0].y;
	const BOOL adaptive = p->predictive.active && a->regions && a->count == p->dirtyCount;
	if (p->predictive.active)
		a->copiedPixels += (UINT64)w * h;
	if (!adaptive && a->regions)
	{
		/* Regions can also outlive a pen burst on a healthy connection.
		 * A copy invalidates their lossless patch references. */
		for (size_t i = 0; i < a->count; i++)
		{
			a->regions[i].exact = 0;
			a->regions[i].lastPen = 0;
		}
	}
	if (!adaptive && (!p->pending || p->quality || p->predictive.mode != SHADOW_PREDICT_AUTO))
		return;
	const size_t columns = (e->gfxSnapshotWidth + 63u) / 64u;
	const UINT64 now = GetTickCount64();
	/* Invalidation discards all upgrade references, but only the
	 * destination needs fresh pixels. Repainting the entire display at
	 * level zero can blur lossless text in an unrelated window. */
	for (size_t i = 0; i < p->dirtyCount; i++)
		if (p->dirty[i] == 2)
			p->dirty[i] = 1;
	for (UINT32 y = top / 64; y < (top + h + 63) / 64; y++)
		for (UINT32 x = left / 64; x < (left + w + 63) / 64; x++)
		{
			const size_t i = y * columns + x;
			if (adaptive && i < a->count)
				a->regions[i] = (ShadowRegion){ .changed = now };
			mark(p, i, 1);
		}
}

/* Only crop a correction over a lossless, already committed tile. */
static BOOL patch(rdpShadowEncoder* e, RDPGFX_SURFACE_COMMAND* cmd, const RFX_RECT* t,
                  const BYTE* src, UINT32 stride)
{
	const BYTE* prev = e->gfxSnapshot + (size_t)t->y * stride + t->x * 4;
	UINT32 l = t->width, r = 0, top = t->height, b = 0;
	for (UINT32 y = 0; y < t->height; y++)
	{
		const BYTE* old = prev + y * stride;
		const BYTE* row = src + y * stride;
		if (!memcmp(old, row, 4 * t->width))
			continue;
		UINT32 x = 0;
		while (x < l && !memcmp(row + 4 * x, old + 4 * x, 4))
			x++;
		l = x;
		x = t->width;
		while (x > r && !memcmp(row + 4 * (x - 1), old + 4 * (x - 1), 4))
			x--;
		r = x;
		top = MIN(top, y);
		b = y + 1;
	}
	if (r <= l || b <= top)
		return TRUE;
	/* Small unaligned scanlines can exhaust the Planar RLE plane.
	 * Pad corrections outwards to a full 32-pixel run. */
	l &= ~31u;
	r = MIN((r + 31u) & ~31u, t->width);
	top &= ~7u;
	b = MIN((b + 7u) & ~7u, t->height);
	if (r - l < 32)
		return planar(e, cmd, t, src, stride);
	const RFX_RECT part = { t->x + l, t->y + top, r - l, b - top };
	return planar(e, cmd, &part, src + top * stride + l * 4, stride);
}

BOOL shadow_detail_filter(rdpShadowEncoder* e, RDPGFX_SURFACE_COMMAND* cmd, const BYTE* data,
                          UINT32 stride, RFX_RECT* tiles, UINT16* count, UINT32 level,
                          BOOL progressive, BOOL moved)
{
	ShadowPerformance* p = &e->perf;
	RdpgfxServerContext* gfx = e->client->rdpgfx;
	if (!grid(p, cmd->width, cmd->height))
		return FALSE;
	ShadowActivity* a = &p->activity;
	const BOOL tracked = a->regions && a->count == p->dirtyCount;
	const BOOL adaptive = p->predictive.active && tracked;
	const BOOL drawing = p->pen.frameTiles != 0;
	const UINT64 now = tracked ? GetTickCount64() : 0;
	const BOOL lossless = freerdp_settings_get_bool(e->client->context.settings, FreeRDP_GfxPlanar);
	if (e->progressive && p->scrollUntil && e->gfxSnapshotValid && p->pending)
	{
		/* A copied video tile no longer has a valid upgrade reference. */
		for (size_t i = 0; i < p->dirtyCount; i++)
			if (p->dirty[i] == 3 && !(tracked && a->regions[i].lastPen))
				p->dirty[i] = 1;
	}
	if (moved)
	{
		p->copies++;
		if (e->progressive)
			progressive_invalidate(e->progressive, nullptr);
		if (p->pending && !adaptive && (p->quality || p->predictive.mode != SHADOW_PREDICT_AUTO))
		{
			/* The source and destination may overlap. Rebuild full quality from the
			 * committed snapshot when motion settles, never upgrade stale residuals. */
			memset(p->dirty, 1, p->dirtyCount);
			p->pending = (UINT32)p->dirtyCount;
		}
	}
	const BOOL small = !(adaptive && a->remaining) && *count <= (p->quality == 2 ? 16 : 6) &&
	                   freerdp_settings_get_bool(e->client->context.settings, FreeRDP_GfxPlanar);
	RECTANGLE_16 fills[256];
	UINT16 nfill = 0, kept = 0, cleanups = 0;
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
		const BOOL exact = tracked && a->regions[idx].exact;
		/* Brush and embedded cursor erasures can arrive separately after
		 * the next stroke starts. Don't promote the rest of their frames. */
		const BOOL cleanup = !drawing && exact && cleanups < SHADOW_PEN_BATCH &&
		                     a->regions[idx].lastPen && now - a->regions[idx].lastPen < 500 &&
		                     ui_tile(src, stride, t.width, t.height);
		if (cleanup)
			cleanups++;
		/* Crop on known exact pixels. Use native tile compression for a
		 * new photographic background instead of a large raw RGB patch. */
		const BOOL priority =
		    lossless && (drawing ? exact || ui_tile(src, stride, t.width, t.height)
		                         : cleanup || (adaptive && (a->urgent || i < a->pointerTiles)));
		const BOOL canCrop = priority && exact;
		if (tracked)
		{
			a->regions[idx].exact = 0;
			if (i < p->pen.frameTiles)
				a->regions[idx].lastPen = now;
			else if (!cleanup)
				a->regions[idx].lastPen = 0;
		}
		if (adaptive && nfill == ARRAYSIZE(fills))
		{
			const RDPGFX_SOLID_FILL_PDU fill = { cmd->surfaceId, color, nfill, fills };
			if (gfx->SolidFill(gfx, &fill) != CHANNEL_RC_OK)
			{
				ok = FALSE;
				break;
			}
			p->fills += nfill;
			nfill = 0;
		}
		if (gfx->SolidFill && nfill < ARRAYSIZE(fills) && (!nfill || !memcmp(src, &color, 3)) &&
		    shadow_solid_tile(src, stride, t.width, t.height))
		{
			memcpy(&color, src, 3);
			color.XA = 0xff;
			fills[nfill++] = r;
		}
		else if (priority || (small && ui_tile(src, stride, t.width, t.height)))
		{
			const BOOL crop = canCrop && !p->dirty[idx] && e->gfxTileEncoded[idx];
			if (!(crop ? patch(e, cmd, &t, src, stride) : draw_cached(e, cmd, &t, src, stride)))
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
			if (i < p->pen.frameTiles)
				mark(p, idx, lossless ? 3 : 0);
			else if (adaptive && lossless && a->regions[idx].ui == 1)
				mark(p, idx, 3);
			else if (adaptive && a->scale > 1 && a->regions[idx].ui == 2)
				mark(p, idx, 1);
			else
				mark(p, idx, level ? (progressive ? 2 : 1) : (sharpen ? 3 : 0));
			tiles[kept++] = t;
			continue;
		}
		if (!region16_union_rect(&other, &other, &r))
		{
			ok = FALSE;
			break;
		}
		if (tracked)
			a->regions[idx].exact = 1;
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
	/* Keep AVC's own reference chain intact. Time its existing text
	 * overlays independently when Planar updates are supported. */
	const BOOL track =
	    p->predictive.active && shadow_activity_grid(&p->activity, p->width, p->height);
	const UINT64 stamp = track ? GetTickCount64() : 0;
	for (UINT32 y = damage->top / 64; y < (damage->bottom + 63u) / 64; y++)
		for (UINT32 x = damage->left / 64; x < (damage->right + 63u) / 64; x++)
		{
			const size_t i = y * ((p->width + 63) / 64) + x;
			mark(p, i, 3);
			if (track && i < p->activity.count)
				p->activity.regions[i] = (ShadowRegion){ .changed = stamp };
		}
}

/* No XDamage is required for the last pass. Only read the encoder's own
 * snapshot, never the live desktop being captured by the subsystem thread. */
BOOL shadow_detail_idle(rdpShadowEncoder* e)
{
	ShadowPerformance* p = &e->perf;
	const UINT64 now = GetTickCount64();
	ShadowActivity* a = &p->activity;
	const BOOL tracked = a->regions && a->count == p->dirtyCount;
	const BOOL adaptive = p->predictive.active && tracked;
	const BOOL resume = p->handoff.tiles != nullptr;
	if (!p->pending || shadow_pen_active(e, now) ||
	    now < (adaptive ? a->nextDetail
	           : resume ? p->handoff.due
	                    : p->deadline) ||
	    p->forceRefresh || !p->codec)
		return TRUE;
	if (resume)
	{
		const UINT64 keys = shadow_device_counter(&p->devices, SD_INPUT_KEYBOARD);
		if (keys != p->handoff.keys)
		{
			p->handoff.keys = keys;
			p->handoff.due = now + 200;
			p->handoff.expires = p->handoff.due + 12000;
			return TRUE;
		}
		p->handoff.due = now + 60;
		if (p->late || p->queued > MAX(4096u, e->targetBitrate / 400) ||
		    shadow_device_gauge(&p->devices, SD_SPEAKER_QUEUE_FRAMES) >= 960)
			return TRUE;
	}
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
	UINT32 budget = MAX(4096u, e->targetBitrate / (8 * p->fps));
	if (resume)
		budget = MIN(budget, 32768u);
	/* Keep repairing stable text even while the machine is busy. */
	if (p->scheduler.pressure)
	{
		p->scheduler.detailTick = now;
		budget = MIN(budget, p->scheduler.pressure >= SS_CONTENDED ? 8192u : 32768u);
	}
	UINT64 charge = 0;
	if (adaptive)
	{
		a->nextDetail = now + 60;
		if (p->playback.riskSince || (p->playback.recovering && now - a->lastKey < 700))
			return TRUE;
		/* Animated UI islands within a movie can look stationary between
		 * frames. Don't spend the last available video slots sharpening them. */
		if ((now < a->videoUntil && (p->actualFps <= 15 || p->predictive.pressure)) || a->key ||
		    (p->predictive.pressure > 1 && p->queued && now - p->lastMotion < 250))
			return TRUE;
		charge = shadow_predictive_begin(&p->predictive, now);
		if (!charge)
			return TRUE;
		budget = MIN(budget, MAX(16384u, p->predictive.safeKbps * 4));
		if (p->playback.graphics)
			budget = (UINT32)MIN(budget, MAX(2200ULL, (UINT64)p->playback.graphics * 2));
		a->pendingText = a->pendingImage = 0;
		for (size_t i = 0; i < p->dirtyCount; i++)
		{
			if (!p->dirty[i])
				continue;
			ShadowRegion* cell = &a->regions[i];
			if (!cell->ui && now - cell->changed >= 260 &&
			    freerdp_settings_get_bool(e->client->context.settings, FreeRDP_GfxPlanar) &&
			    !shadow_predictive_expired(&p->predictive, charge))
			{
				const UINT32 left = (i % cols) * 64, top = (i / cols) * 64;
				const BYTE* px = src + top * (size_t)stride + left * 4;
				cell->ui =
				    ui_tile(px, stride, MIN(64u, width - left), MIN(64u, height - top)) ? 1 : 2;
				if (cell->ui == 1)
					mark(p, i, 3);
				else if (avc)
				{
					mark(p, i, 0);
					continue;
				}
			}
			if (avc && !cell->ui)
				continue;
			if (cell->ui == 1 || p->dirty[i] == 3)
			{
				if (now - cell->changed >= 260)
					a->pendingText++;
			}
			else
				a->pendingImage++;
		}
	}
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
	/* Visit inherited tiles once for text, then use the existing codec
	 * for the rest. Bound the scan even when every tile is a photo. */
	const BOOL scan = resume && p->handoff.cursor < p->dirtyCount &&
	                  freerdp_settings_get_bool(e->client->context.settings, FreeRDP_GfxPlanar);
	const size_t first = scan ? p->handoff.cursor : 0;
	const size_t stop = scan ? MIN(first + 64, p->dirtyCount) : p->dirtyCount;
	for (size_t j = first; j < stop && n < ARRAYSIZE(tiles); j++)
	{
		if (resume && !p->handoff.tiles)
			break;
		if (scan)
			p->handoff.cursor = j + 1;
		const size_t i = adaptive ? (a->cursor + j) % p->dirtyCount : j;
		if (!p->dirty[i] || (resume && !p->handoff.tiles[i]) ||
		    (!scan && kind && p->dirty[i] != kind))
			continue;
		if (adaptive)
		{
			const ShadowRegion* cell = &a->regions[i];
			if (avc && !cell->ui)
				continue;
			const BOOL text = cell->ui == 1 || p->dirty[i] == 3;
			if (now - cell->changed < (now < a->videoUntil ? 1200
			                           : text              ? 260
			                                               : 850) ||
			    (!text && (a->pendingText || now - a->lastKey < 700 || now < a->nextImage ||
			               p->playback.recovering)))
				continue;
		}
		kind = scan ? 3 : p->dirty[i];
		const UINT32 x = (UINT32)(i % cols) * 64, y = (UINT32)(i / cols) * 64;
		tiles[n] = (RFX_RECT){ (UINT16)x, (UINT16)y, (UINT16)MIN(width - x, 64u),
			                   (UINT16)MIN(height - y, 64u) };
		if (kind == 3)
		{
			const BYTE* pixel = src + y * (size_t)stride + x * 4;
			/* Repair native photographic pen tiles as well as flat UI once
			 * the brush has stopped. Only use the committed snapshot. */
			if (!(tracked && a->regions[i].lastPen) && (!adaptive || a->regions[i].ui != 1) &&
			    (!ui_tile(pixel, stride, tiles[n].width, tiles[n].height) ||
			     shadow_solid_tile(pixel, stride, tiles[n].width, tiles[n].height)))
			{
				if (!scan || avc || p->dirty[i] == 3)
					mark(p, i, 0);
				continue;
			}
		}
		const RECTANGLE_16 r = rect(&tiles[n++]);
		if (!region16_union_rect(&region, &region, &r))
			goto out;
		if ((adaptive && shadow_predictive_expired(&p->predictive, charge)) ||
		    n >= MAX(1u, budget / (kind == 3 ? ((adaptive || resume) ? 2200u : 8000u) : 1800u)))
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
		if (shadow_encoder_prepare(e, FREERDP_CODEC_PROGRESSIVE) < 0)
			goto out;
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
		if (!stream || !e->rfx || shadow_encoder_prepare(e, FREERDP_CODEC_REMOTEFX) < 0 ||
		    !rfx_context_set_compression(e->rfx, 0) ||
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
	if (tracked)
	{
		for (UINT16 i = 0; i < n; i++)
		{
			const size_t idx = index_of(width, &tiles[i]);
			ShadowRegion* cell = &a->regions[idx];
			cell->exact = kind == 3;
			if (!adaptive)
				continue;
			if (cell->changed)
				shadow_latency_observe(&a->detailLatency, now - cell->changed);
			a->cursor = idx + 1;
		}
	}
	if (adaptive)
	{
		/* Bound background bandwidth by bytes, including lossless overlays. */
		const UINT32 safe = p->playback.graphics ? p->playback.graphics : p->predictive.safeKbps;
		const UINT64 wait = (p->frameBytes + cmd.length) * 8 / MAX(1u, safe / (kind == 3 ? 3 : 6));
		a->nextDetail = now + MAX(now - p->lastMotion < 300 ? 100u : 12u, wait);
		if (kind != 3)
			a->nextImage = now + MAX(40u, wait);
	}
	if (resume)
	{
		/* Spend at most a quarter of the adaptive target on background
		 * repair on average. Motion and input keep their usual budget. */
		const UINT64 bytes = p->frameBytes + cmd.length;
		p->handoff.due = now + MAX(60ULL, bytes * 32000 / MAX(1u, e->targetBitrate));
		/* Allow slow transfers to finish while progress continues. */
		p->handoff.expires = p->handoff.due + 12000;
	}
	p->refinements += n;
	p->frameBytes += cmd.length;
	p->refining = TRUE;
	shadow_performance_sent(e, now);
	p->refining = FALSE;
	for (UINT16 i = 0; i < n; i++)
		mark(p, index_of(width, &tiles[i]),
		     kind != 3 && p->quality == 2 &&
		             freerdp_settings_get_bool(e->client->context.settings, FreeRDP_GfxPlanar)
		         ? 3
		         : 0);
	if (!p->pending)
		a->pendingText = a->pendingImage = 0;
	ok = TRUE;
out:
	if (charge)
		shadow_predictive_charge(&p->predictive, charge, SHADOW_COST_REFINE);
	Stream_Free(stream, TRUE);
	region16_uninit(&region);
	return ok;
}
