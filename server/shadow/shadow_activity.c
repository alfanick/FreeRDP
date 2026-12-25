/* SPDX-License-Identifier: Apache-2.0 */
/* One encoder owns this state. A region describes visual activity, never text. */
#include <freerdp/config.h>
#include <winpr/sysinfo.h>
#include "shadow.h"
#include "shadow_activity.h"

const char* shadow_activity_name(const ShadowActivity* a, UINT64 now)
{
	if (a->lastKey && now - a->lastKey < 350)
		return "typing";
	if (now < a->scrollUntil)
		return "scroll";
	if (now < a->videoUntil)
		return "video";
	if (now < a->streamUntil)
		return "stream";
	return "idle";
}

void shadow_activity_clear(ShadowActivity* a)
{
	free(a->regions);
	free(a->filtered);
	/* Keep the session counters and latency histograms across surface resets. */
	memset(a, 0, offsetof(ShadowActivity, interactiveBytes));
}

static BOOL overlaps(const RFX_RECT* t, const RECTANGLE_16* box, int margin)
{
	return box->right && t->x < box->right + margin && t->y < box->bottom + margin &&
	       t->x + t->width > box->left - margin && t->y + t->height > box->top - margin;
}

static size_t index_at(const ShadowActivity* a, const RFX_RECT* t)
{
	return (t->y / 64u) * a->columns + t->x / 64u;
}

/* Sparse horizontal samples: dense terminal lines still have long runs of
 * background. Reject photographs without looking for individual glyphs. */
static BOOL flat_runs(const BYTE* src, UINT32 stride, const RFX_RECT* t, UINT32 effort)
{
	unsigned flat = 0, n = 0;
	const UINT32 step = effort == 1 ? 11 : effort == 2 ? 7 : 5;
	for (UINT32 j = 0; j < t->height; j += step)
	{
		const BYTE* row = src + (t->y + j) * (size_t)stride + t->x * 4;
		for (UINT32 i = 1; i < t->width; i += step)
		{
			flat += !memcmp(row + i * 4, row + i * 4 - 4, 3);
			n++;
		}
	}
	return flat * 2u >= n;
}

BOOL shadow_activity_grid(ShadowActivity* a, UINT32 width, UINT32 height)
{
	const UINT32 cols = (width + 63u) / 64u;
	const size_t n = cols * ((height + 63u) / 64u);
	if (!n || n > 65535)
	{
		shadow_activity_clear(a);
		return FALSE;
	}
	if (a->count != n || a->columns != cols)
	{
		free(a->regions);
		a->regions = calloc(n, sizeof(ShadowRegion));
		a->count = a->regions ? n : 0;
		a->columns = cols;
	}
	return a->regions != nullptr;
}

void shadow_activity_observe(rdpShadowEncoder* e, const BYTE* src, UINT32 step,
                             const RFX_RECT* tiles, UINT16 count, BOOL moved)
{
	ShadowPerformance* p = &e->perf;
	ShadowActivity* a = &p->activity;
	const UINT64 now = GetTickCount64();
	a->urgent = FALSE;
	a->movingVideo = FALSE;
	a->pointerOnly = FALSE;
	a->pointerTiles = 0;
	if (!p->predictive.active)
		return;
	if (!e->gfxSnapshotValid)
	{
		/* A full first frame establishes the delivered cursor position. */
		const RECTANGLE_16 pointer = a->pointer;
		const UINT64 generation = a->pointerGeneration;
		shadow_activity_clear(a);
		a->pointer = pointer;
		a->pointerGeneration = generation;
		return;
	}
	if (!shadow_activity_grid(a, e->gfxSnapshotWidth, e->gfxSnapshotHeight))
		return;
	if (moved)
	{
		if (!p->playback.graphics)
			a->scrollUntil = now + 220;
		a->heavy = 0;
		a->videoUntil = 0;
	}
	const UINT64 start = shadow_predictive_begin(&p->predictive, now);
	if (!start)
	{
		for (UINT16 i = 0; i < count; i++)
		{
			ShadowRegion* r = &a->regions[index_at(a, &tiles[i])];
			r->changed = now;
			r->ui = 0;
			r->fill = 0;
		}
		return;
	}
	unsigned moving = 0;
	const BOOL group = p->playback.graphics && !moved && e->client && e->client->rdpgfx &&
	                   e->client->rdpgfx->SolidFill;
	const BYTE* color = nullptr;
	for (UINT16 i = 0; i < count; i++)
	{
		const RFX_RECT* t = &tiles[i];
		ShadowRegion* r = &a->regions[index_at(a, t)];
		const UINT64 stamp = a->captured ? a->captured : now;
		if (stamp > r->changed)
		{
			r->motion = r->changed && stamp - r->changed < 800 ? MIN(r->motion + 1, 15) : 0;
			r->changed = stamp;
		}
		r->ui = flat_runs(src, step, t, p->predictive.effective) ? 1 : 2;
		r->fill = 0;
		if (group && r->ui == 1)
		{
			const BYTE* pixel = src + (size_t)t->y * step + t->x * 4;
			if ((!color || !memcmp(color, pixel, 3)) &&
			    shadow_solid_tile(pixel, step, t->width, t->height))
			{
				color = pixel;
				r->fill = 1;
			}
		}
		if (r->ui == 2 && r->motion >= 2)
			moving++;
		a->analyzed++;
		if ((i & 63) == 63 && shadow_predictive_expired(&p->predictive, start))
		{
			for (++i; i < count; i++)
			{
				r = &a->regions[index_at(a, &tiles[i])];
				r->changed = stamp;
				r->ui = 0;
				r->fill = 0;
			}
			break;
		}
	}
	a->movingVideo = !moved && moving >= MIN((a->count + 4) / 5, 120u);
	if (a->movingVideo && now >= a->scrollUntil)
	{
		if (now - a->lastHeavy > 800)
			a->heavy = 0;
		a->lastHeavy = now;
		if (++a->heavy >= 2)
		{
			if (now >= a->videoUntil)
			{
				a->scale = p->predictive.safeKbps < 3500 ? 8 : 1;
				a->videoFps = MIN(15u, p->fps);
				a->lastStep = now;
				a->stable = 0;
			}
			a->videoUntil = now + 800;
		}
	}
	shadow_predictive_end(&p->predictive, start);
	shadow_latency_observe(&a->analysisLatency, GetTickCount64() - now);
}

/* A newly drawn line usually changes one or two rows of cells. A broad
 * rectangle changing in unison is more likely scrolling or animation. It
 * must never become a self-renewing input anchor. */
static BOOL dense_change(const ShadowActivity* a, const RFX_RECT* t)
{
	const UINT64 stamp = a->regions[index_at(a, t)].changed;
	const int col = t->x / 64, row = t->y / 64;
	unsigned rows = 0, cells = 0;
	for (int y = MAX(0, row - 2); y <= row + 2 && y < (int)(a->count / a->columns); y++)
	{
		const unsigned before = cells;
		for (int x = MAX(0, col - 2); x <= col + 2 && x < (int)a->columns; x++)
		{
			const ShadowRegion* r = &a->regions[y * a->columns + x];
			cells += r->changed == stamp && !r->fill;
		}
		rows += cells != before;
	}
	return rows >= 3 && cells >= 8;
}

/* Selection precedes StartFrame. Return a prefix of the changed tiles. The
 * caller re-damages the remainder and commits only the prefix, so the next
 * pass always compares the newest source against the last transmitted one. */
static UINT16 select_changes(rdpShadowEncoder* e, RFX_RECT* tiles, UINT16 count, UINT64 now)
{
	ShadowPerformance* p = &e->perf;
	ShadowActivity* a = &p->activity;
	const BOOL key = a->key && now - a->key < 250 && a->captured >= a->key;
	const BOOL stream = a->anchor.right && now < a->streamUntil;
	if (!key && !stream)
		return count;
	UINT16 best = count, kept = 0;
	BOOL sweeping = FALSE;
	int score = -1;
	for (UINT16 i = 0; i < count; i++)
	{
		const RFX_RECT* t = &tiles[i];
		const ShadowRegion* r = &a->regions[index_at(a, t)];
		if (r->ui != 1 || (a->focus.right && !overlaps(t, &a->focus, 0)))
			continue;
		const BOOL near = stream && overlaps(t, &a->anchor, 96);
		if (count >= 8 && dense_change(a, t))
		{
			sweeping |= near;
			continue;
		}
		if (!near && (!key || (stream && now - a->lastKey < 65)))
			continue;
		/* A cold patch is a better initial candidate than a busy meter
		 * in the same window. Keep following the responding line. */
		const int value = 36 + (near ? 48 : 0) - r->motion * 2;
		if (value > score)
		{
			best = i;
			score = value;
		}
	}
	if (best == count && sweeping && !key && now - a->lastKey >= 250)
	{
		a->streamUntil = 0;
		return count;
	}
	if (best == count && key && now - a->lastKey < 65)
	{
		a->nextBulk = MAX(a->nextBulk, now + 32);
		return 0;
	}
	if (best == count || (!key && a->remaining && now >= a->nextBulk && count > 12))
	{
		/* Bound how much unrelated motion can be queued ahead of the
		 * next echo. Rotate the first background tile to avoid starvation. */
		if (now < a->nextBulk)
			return 0;
		a->nextBulk = now + (p->predictive.pressure || p->predictive.safeKbps < 4000 ? 180 : 95);
		const UINT16 limit = p->playback.graphics
		                         ? (UINT16)MIN(6u, MAX(2u, p->playback.graphics / 1000u))
		                         : (UINT16)MIN(48u, MAX(4u, p->predictive.safeKbps / 420u));
		if (count > limit)
		{
			const UINT32 offset = a->bulkIndex % count;
			for (UINT32 i = 0; i < limit; i++)
			{
				const UINT32 j = (offset + i) % count;
				const RFX_RECT swap = tiles[j];
				tiles[j] = tiles[i];
				tiles[i] = swap;
			}
			a->bulkIndex = (offset + limit) % count;
			return limit;
		}
		return count;
	}
	const RFX_RECT first = tiles[best];
	tiles[best] = tiles[0];
	tiles[0] = first;
	kept = 1;
	const RECTANGLE_16 area = { first.x, first.y, first.x + first.width, first.y + first.height };
	for (UINT16 i = 1; i < count && kept < 12; i++)
	{
		const RFX_RECT t = tiles[i];
		if (a->regions[index_at(a, &t)].ui != 1 || (count >= 8 && dense_change(a, &t)) ||
		    !overlaps(&t, &area, 320) || abs((int)t.y - first.y) > 64 ||
		    (a->focus.right && !overlaps(&t, &a->focus, 0)))
			continue;
		tiles[i] = tiles[kept];
		tiles[kept++] = t;
	}
	a->anchor = area;
	a->streamUntil = now + 1000;
	a->urgent = TRUE;
	if (!stream)
		a->nextBulk = now + 140;
	return kept;
}

UINT16 shadow_activity_select(rdpShadowEncoder* e, RFX_RECT* tiles, UINT16 count, BOOL moved)
{
	ShadowPerformance* p = &e->perf;
	ShadowActivity* a = &p->activity;
	const UINT64 now = GetTickCount64();
	const BOOL pointer = a->pointerGeneration && a->sentGeneration &&
	                     a->pointerGeneration != a->sentGeneration;
	const BOOL typing = a->key || now < a->streamUntil;
	const ShadowPlaybackBudget* music = &p->playback;
	if (!p->predictive.active || !a->regions || !count || moved ||
	    (!typing && !pointer && !music->graphics))
		return count;
	const UINT64 start = shadow_predictive_begin(&p->predictive, now);
	if (!start)
		return count;

	/* A captured cursor is part of the desktop. Erase the last delivered
	 * shape and paint the new one in the same frame. Never split this set
	 * with text selection or mistake it for a keyboard response. */
	UINT16 prefix = 0;
	if (pointer)
	{
		for (UINT16 i = 0; i < count; i++)
		{
			const RFX_RECT t = tiles[i];
			if (overlaps(&t, &a->sentPointer, 0) || overlaps(&t, &a->pointer, 0))
			{
				tiles[i] = tiles[prefix];
				tiles[prefix++] = t;
			}
		}
	}
	a->pointerTiles = prefix;
	/* A movie closing can leave hundreds of blank tiles. They fit in one
	 * SolidFill (8 bytes per rectangle). Drain them before the tile budget
	 * so stale damage cannot hide the first line of a new typing burst. */
	if (music->graphics && !prefix)
	{
		for (UINT16 i = 0; i < count && prefix < 256; i++)
		{
			const RFX_RECT t = tiles[i];
			if (a->regions[index_at(a, &t)].fill)
			{
				tiles[i] = tiles[prefix];
				tiles[prefix++] = t;
			}
		}
	}
	UINT16 selected = count;
	if (typing && count > prefix)
		selected = prefix + select_changes(e, tiles + prefix, count - prefix, now);
	else if (a->pointerTiles && count > prefix)
	{
		/* Bound the work queued ahead of the next movement, but give
		 * continuous background animation a regular turn. */
		const UINT64 gap = p->predictive.pressure || p->predictive.safeKbps < 4000 ? 160 : 85;
		if (now - a->lastScene < gap)
		{
			selected = prefix;
			a->nextBulk = MIN(now + 55, a->lastScene + gap);
		}
	}
	if (music->graphics && !a->urgent && now >= a->scrollUntil &&
	    (!a->movingVideo || now >= a->videoUntil) && selected > prefix)
	{
		/* Cap the prefix before committing any differential references. The
		 * unselected damage is re-read from the newest source next pass. */
		const UINT64 bytes = music->graphics * (UINT64)music->burstMs / 8;
		const UINT32 cost = MAX(1000u, music->tileBytes);
		const UINT16 limit = (UINT16)MIN(selected - prefix, MAX(1ULL, bytes / cost));
		if (selected - prefix > limit)
		{
			const UINT32 len = selected - prefix;
			const UINT32 offset = a->bulkIndex % len;
			for (UINT32 i = 0; i < limit; i++)
			{
				const UINT32 j = prefix + (offset + i) % len;
				const RFX_RECT tmp = tiles[j];
				tiles[j] = tiles[prefix + i];
				tiles[prefix + i] = tmp;
			}
			a->bulkIndex = (offset + limit) % len;
			selected = prefix + limit;
		}
	}
	a->pointerOnly = a->pointerTiles && a->pointerTiles == selected;
	shadow_predictive_charge(&p->predictive, start, SHADOW_COST_MOTION);
	return selected;
}

/* Filter only moving photographic tiles. Keep the true source in gfxSnapshot
 * for comparisons and subsequent repairs. Never change the RDP surface size.
 * Box averaging is independent at aligned tile edges, including clipped tiles. */
const BYTE* shadow_activity_filter(rdpShadowEncoder* e, const BYTE* src, UINT32 step,
                                   const RFX_RECT* tiles, UINT16 count)
{
	ShadowPerformance* p = &e->perf;
	ShadowActivity* a = &p->activity;
	const UINT64 now = GetTickCount64();
	if (!p->predictive.active || !e->gfxSnapshotValid || a->urgent || !a->regions ||
	    now >= a->videoUntil || now < a->scrollUntil || a->scale < 2 || !count)
		return src;
	const UINT64 start = shadow_predictive_begin(&p->predictive, now);
	if (!start)
		return src;
	const size_t size = (size_t)step * e->gfxSnapshotHeight;
	if (a->capacity != size)
	{
		free(a->filtered);
		a->filtered = malloc(size);
		a->capacity = a->filtered ? size : 0;
	}
	if (!a->filtered)
	{
		shadow_predictive_charge(&p->predictive, start, SHADOW_COST_RESAMPLE);
		return src;
	}
	const UINT32 side = a->scale;
	BOOL expired = FALSE;
	for (UINT16 i = 0; i < count; i++)
	{
		const RFX_RECT* t = &tiles[i];
		ShadowRegion* r = &a->regions[index_at(a, t)];
		if (!(i % 16))
			expired = shadow_predictive_expired(&p->predictive, start);
		const size_t offset = t->y * (size_t)step + t->x * 4;
		if (expired || !r->ui || r->motion < 2 || overlaps(t, &a->pointer, 0) ||
		    (r->ui != 2 && (side < 8 || r->motion < 4 || overlaps(t, &a->anchor, 64))))
		{
			for (UINT32 j = 0; j < t->height; j++)
				memcpy(a->filtered + offset + j * step, src + offset + j * step, t->width * 4);
			continue;
		}
		for (UINT32 y = 0; y < t->height; y += side)
			for (UINT32 x = 0; x < t->width; x += side)
			{
				const UINT32 w = MIN(side, t->width - x), h = MIN(side, t->height - y);
				const size_t pos = offset + y * step + x * 4;
				UINT32 pixel = 0, rb = 0, g = 0;
				/* Four spatial samples per block, with no unaligned word loads. */
				for (UINT32 k = 0; k < 4; k++)
				{
					const BYTE* s =
					    src + pos + ((k & 1) ? w - 1 : 0) * 4 + ((k & 2) ? h - 1 : 0) * step;
					memcpy(&pixel, s, 4);
					rb += pixel & 0x00ff00ff;
					g += pixel & 0x0000ff00;
				}
				pixel = ((rb >> 2) & 0x00ff00ff) | ((g >> 2) & 0x0000ff00) | 0xff000000u;
				for (UINT32 j = 0; j < h; j++)
					for (UINT32 k = 0; k < w; k++)
						memcpy(a->filtered + pos + j * step + 4 * k, &pixel, 4);
			}
	}
	shadow_predictive_charge(&p->predictive, start, SHADOW_COST_RESAMPLE);
	return a->filtered;
}

void shadow_activity_feedback(rdpShadowEncoder* e, UINT64 bytes, UINT64 now)
{
	ShadowPerformance* p = &e->perf;
	ShadowActivity* a = &p->activity;
	ShadowPredictive* model = &p->predictive;
	if (!model->active || now >= a->videoUntil || !a->videoFps || a->urgent || a->pointerOnly)
		return;
	a->mediaFrames++;
	const UINT32 safe = p->playback.graphics ? p->playback.graphics : model->safeKbps;
	const UINT64 budget = (UINT64)safe * 1000 / (8 * a->videoFps);
	if (now - a->lastStep < 250)
		return;
	/* A lightly loaded path initially reports only an application-limited
	 * rate. Probe at the target cadence until real queue pressure appears. */
	const BOOL building = model->pressure || p->queued || p->ackMs > p->rtt + 80;
	if (model->pressure >= 2 ||
	    ((building || p->playback.graphics) && budget && bytes > budget * 11 / 10))
	{
		a->stable = 0;
		if (p->playback.graphics && a->scale < 4)
			a->scale *= 2;
		else if (a->videoFps > 15)
			a->videoFps = MAX(15u, a->videoFps - 5);
		else
			a->scale = MIN(16u, 2 * a->scale);
	}
	else if ((!building || bytes < budget * 8 / 10) &&
	         ++a->stable >= (a->scale == 1 && !building && bytes < budget * 7 / 10 ? 2u : 4u))
	{
		a->stable = 0;
		if (a->videoFps < MIN(p->fps, 15u))
			a->videoFps = MIN(MIN(p->fps, 15u), a->videoFps + 5);
		else if (a->scale > 1 && (!p->playback.graphics || bytes * 2 < budget))
			a->scale /= 2;
		else if (a->scale == 1)
			a->videoFps = MIN(a->videoFps + 5, p->fps);
	}
	if (p->playback.fps)
		a->videoFps = MIN(a->videoFps, p->playback.fps);
	a->lastStep = now;
}
