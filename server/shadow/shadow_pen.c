/* SPDX-License-Identifier: Apache-2.0 */
#include <freerdp/config.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "shadow.h"
#include "shadow_rfx_dirty.h"

void shadow_pen_reset(rdpShadowClient* client)
{
	ShadowPerformance* p = &client->encoder->perf;
	EnterCriticalSection(&client->lock);
	memset(&p->pen.path, 0, sizeof(p->pen.path));
	shadow_device_set(&p->devices, SD_PEN_LAST, 0);
	LeaveCriticalSection(&client->lock);
}

/* Publish only successfully injected samples. Take no surface or channel lock here. */
BOOL shadow_pen_record(rdpShadowClient* client, ShadowPenPoint point, UINT32 pressure,
                       LONG generation)
{
	ShadowPerformance* p = &client->encoder->perf;
	ShadowPenPath* path = &p->pen.path;
	if (point.ink)
	{
		shadow_device_add(&p->devices, SD_PEN_CONTACTS, 1);
		if (!point.join)
			shadow_device_add(&p->devices, SD_PEN_STROKES, 1);
		if (pressure <= 1024)
		{
			shadow_device_add(&p->devices, SD_PEN_PRESSURES, 1);
			if (p->pen.havePressure && p->pen.lastPressure != pressure)
				shadow_device_add(&p->devices, SD_PEN_CHANGES, 1);
			p->pen.havePressure = TRUE;
			p->pen.lastPressure = pressure;
		}
	}
	EnterCriticalSection(&client->lock);
	const BOOL publish = !client->suppressOutput &&
	                     !InterlockedCompareExchange(&client->resizing, 0, 0) &&
	                     generation == InterlockedCompareExchange(&client->layoutGeneration, 0, 0);
	if (publish)
	{
		if (generation != path->generation ||
		    (path->count && point.time - path->points[0].time >= SHADOW_PEN_TAIL_MS))
			path->count = 0;
		path->generation = generation;
		/* Hover can move the brush outline, but never connects two strokes. */
		if (path->count && !path->points[0].ink)
			path->points[0] = point;
		else
		{
			path->count = MIN(path->count + 1, ARRAYSIZE(path->points));
			memmove(path->points + 1, path->points, (path->count - 1) * sizeof(point));
			path->points[0] = point;
		}
		shadow_device_set(&p->devices, SD_PEN_LAST, point.time);
	}
	LeaveCriticalSection(&client->lock);
	return publish;
}

BOOL shadow_pen_active(rdpShadowEncoder* e, UINT64 now)
{
	ShadowPerformance* p = &e->perf;
	const UINT64 last = shadow_device_gauge(&p->devices, SD_PEN_LAST);
	if (!last)
		return FALSE;
	rdpShadowClient* client = e->client;
	if ((last > now || now - last < SHADOW_PEN_TAIL_MS) && !client->suppressOutput &&
	    !InterlockedCompareExchange(&client->resizing, 0, 0))
		return TRUE;

	/* Expire a quiet pen without racing the worker's next report. */
	EnterCriticalSection(&client->lock);
	if (last == shadow_device_gauge(&p->devices, SD_PEN_LAST))
	{
		memset(&p->pen.path, 0, sizeof(p->pen.path));
		shadow_device_set(&p->devices, SD_PEN_LAST, 0);
	}
	LeaveCriticalSection(&client->lock);
	return FALSE;
}

/* A small frame can cover a 3x3 brush footprint and the immediately preceding
 * segment. Older changes compete again against the last committed snapshot. */
typedef struct
{
	const rdpShadowEncoder* encoder;
	const BYTE* data;
	RFX_RECT* tiles;
	BYTE* visited;
	int left, top, right, bottom;
	UINT16 selected, limit, unseen;
} PenGrid;

static void visit(PenGrid* g, int x, int y)
{
	if (g->selected >= g->limit || x < g->left || y < g->top || x >= g->right || y >= g->bottom)
		return;
	const size_t at = (size_t)(y - g->top) * (g->right - g->left) + (x - g->left);
	if (g->visited[at])
		return;
	g->visited[at] = 1;
	g->unseen--;
	if (shadow_rfx_probe_tile(g->encoder, g->data, (UINT32)x, (UINT32)y, &g->tiles[g->selected]))
		g->selected++;
}

static void pointer(PenGrid* g, RECTANGLE_16 box)
{
	for (int y = box.top / 64; y < (box.bottom + 63) / 64; y++)
		for (int x = box.left / 64; x < (box.right + 63) / 64; x++)
			visit(g, x, y);
}

static void brush(PenGrid* g, int x, int y)
{
	visit(g, x, y);
	for (int row = y - 1; row <= y + 1; row++)
		for (int col = x - 1; col <= x + 1; col++)
			visit(g, col, row);
}

/* Walk grid crossings from the tip back along this segment. A long diagonal
 * should not promote its entire bounding rectangle. */
static void segment(PenGrid* g, ShadowPenPoint from, ShadowPenPoint to)
{
	int x = from.x / 64, y = from.y / 64;
	const int sx = to.x > from.x ? 1 : -1, sy = to.y > from.y ? 1 : -1;
	const UINT32 dx = (UINT32)abs((int)to.x - from.x), dy = (UINT32)abs((int)to.y - from.y);
	UINT32 nx = sx > 0 ? 64 - from.x % 64 : from.x % 64;
	UINT32 ny = sy > 0 ? 64 - from.y % 64 : from.y % 64;
	while ((x != to.x / 64 || y != to.y / 64) && g->selected < g->limit && g->unseen)
	{
		if (y == to.y / 64 || (x != to.x / 64 && (UINT64)nx * dy <= (UINT64)ny * dx))
		{
			x += sx;
			nx += 64;
		}
		else
		{
			y += sy;
			ny += 64;
		}
		brush(g, x, y);
	}
}

/* Probe the tip first. Scanning a full 4K rectangle for a distant animation
 * could otherwise cost more than encoding the brush itself. The caller keeps
 * the original damage until all unexamined cells have had a turn. */
UINT16 shadow_pen_plan(rdpShadowEncoder* e, const BYTE* data, const RECTANGLE_16* damage,
                       UINT64 now, RFX_RECT** tiles, BOOL* remaining)
{
	ShadowPen* pen = &e->perf.pen;
	ShadowActivity* a = &e->perf.activity;
	const UINT64 captured = a->captured;
	pen->frameInput = pen->frameTiles = 0;
	*tiles = nullptr;
	*remaining = FALSE;
	if (!e->gfxSnapshotValid || !captured || damage->left >= damage->right ||
	    damage->top >= damage->bottom || !shadow_pen_active(e, now))
		return 0;
	ShadowPenPath path;
	EnterCriticalSection(&e->client->lock);
	path = pen->path;
	LeaveCriticalSection(&e->client->lock);
	if (!path.count ||
	    path.generation != InterlockedCompareExchange(&e->client->layoutGeneration, 0, 0))
		return 0;

	PenGrid g = { .encoder = e,
		          .data = data,
		          .left = damage->left / 64,
		          .top = damage->top / 64,
		          .right = (int)(MIN(damage->right, e->gfxSnapshotWidth) + 63u) / 64,
		          .bottom = (int)(MIN(damage->bottom, e->gfxSnapshotHeight) + 63u) / 64 };
	if (g.left >= g.right || g.top >= g.bottom)
		return 0;
	const size_t cells = (size_t)(g.right - g.left) * (g.bottom - g.top);
	if (cells > UINT16_MAX)
		return 0;
	g.unseen = (UINT16)cells;
	g.limit = (UINT16)MIN(cells, SHADOW_PEN_BATCH);
	g.visited = calloc(cells, 1);
	g.tiles = malloc(cells * sizeof(RFX_RECT));
	if (!g.visited || !g.tiles)
	{
		free(g.visited);
		free(g.tiles);
		return 0;
	}

	for (size_t i = 0; i < path.count && g.selected < g.limit && g.unseen; i++)
	{
		const ShadowPenPoint pt = path.points[i];
		if (pt.time > captured || pt.time > now)
			continue;
		if (now - pt.time >= SHADOW_PEN_TAIL_MS)
			break;
		brush(&g, pt.x / 64, pt.y / 64);
		if (pt.join && i + 1 < path.count && path.points[i + 1].ink &&
		    now - path.points[i + 1].time < SHADOW_PEN_TAIL_MS)
			segment(&g, pt, path.points[i + 1]);
		if (g.selected && !pen->frameInput)
			pen->frameInput = pt.time;
	}
	pen->frameTiles = g.selected;
	if (g.selected)
	{
		/* A moving embedded pointer must be erased and redrawn atomically. */
		if (a->sentGeneration && a->pointerGeneration && a->sentGeneration != a->pointerGeneration)
		{
			g.limit = (UINT16)cells;
			pointer(&g, a->sentPointer);
			pointer(&g, a->pointer);
		}
		*remaining = g.unseen != 0;
		*tiles = g.tiles;
	}
	else
		free(g.tiles);
	free(g.visited);
	return g.selected;
}

static void observe(ShadowPenLatency* latency, UINT64 ms)
{
	latency->ms[latency->count++ % ARRAYSIZE(latency->ms)] = (UINT32)MIN(ms, UINT32_MAX);
}

void shadow_pen_sent(rdpShadowEncoder* e, UINT64 now)
{
	ShadowPen* pen = &e->perf.pen;
	ShadowDeviceMetrics* devices = &e->perf.devices;
	WINPR_STATIC_ASSERT(ARRAYSIZE(pen->ackStart) == ARRAYSIZE(e->perf.ackTimes));
	const size_t slot = e->frameId % ARRAYSIZE(pen->ackStart);
	pen->ackStart[slot] = 0;
	if (!pen->frameTiles)
		return;
	shadow_device_add(devices, SD_PEN_FRAMES, 1);
	shadow_device_add(devices, SD_PEN_TILES, pen->frameTiles);
	shadow_device_add(devices, SD_PEN_BYTES, e->perf.frameBytes);
	if (pen->frameInput > pen->measured && now >= pen->frameInput)
	{
		const UINT64 capture = e->perf.activity.captured;
		if (capture >= pen->frameInput && capture <= now)
		{
			observe(&pen->captureLatency, capture - pen->frameInput);
			shadow_device_observe(devices, SD_PEN_CAPTURE, capture - pen->frameInput);
		}
		observe(&pen->frameLatency, now - pen->frameInput);
		shadow_device_observe(devices, SD_PEN_FRAME, now - pen->frameInput);
		pen->ackStart[slot] = pen->measured = pen->frameInput;
	}
	pen->frameInput = pen->frameTiles = 0;
}

void shadow_pen_ack(rdpShadowEncoder* e, UINT32 id, UINT64 now)
{
	ShadowPen* pen = &e->perf.pen;
	const size_t slot = id % ARRAYSIZE(pen->ackStart);
	if (pen->ackStart[slot] && now >= pen->ackStart[slot])
	{
		observe(&pen->ackLatency, now - pen->ackStart[slot]);
		shadow_device_observe(&e->perf.devices, SD_PEN_ACK, now - pen->ackStart[slot]);
	}
	pen->ackStart[slot] = 0;
}

static int compare_ms(const void* a, const void* b)
{
	const UINT32 x = *(const UINT32*)a, y = *(const UINT32*)b;
	return (x > y) - (x < y);
}

/* Sort only on a local status request, never on the frame path. */
static UINT32 p95(ShadowPenLatency latency)
{
	const size_t n = (size_t)MIN(latency.count, ARRAYSIZE(latency.ms));
	if (!n)
		return 0;
	qsort(latency.ms, n, sizeof(UINT32), compare_ms);
	return latency.ms[(n * 95 - 1) / 100];
}

int shadow_pen_status(char* dst, size_t capacity, rdpShadowEncoder* e)
{
	const ShadowPen* pen = &e->perf.pen;
	ShadowDeviceMetrics* devices = &e->perf.devices;
	const int n = snprintf(
	    dst, capacity,
	    ",\"input_pen\":%" PRIu64 ",\"input_touch\":%" PRIu64 ",\"input_pointer\":%" PRIu64
	    ",\"pen_strokes\":%" PRIu64 ",\"pen_contacts\":%" PRIu64
	    ",\"pen_pressure_samples\":%" PRIu64 ",\"pen_pressure_varies\":%s,\"pen_frames\":%" PRIu64
	    ",\"pen_tiles\":%" PRIu64 ",\"pen_bytes\":%" PRIu64 ",\"pen_capture_p95_ms\":%u"
	    ",\"pen_frame_samples\":%" PRIu64 ",\"pen_frame_p95_ms\":%u"
	    ",\"pen_ack_samples\":%" PRIu64 ",\"pen_ack_p95_ms\":%u}",
	    shadow_device_counter(devices, SD_INPUT_PEN),
	    shadow_device_counter(devices, SD_INPUT_TOUCH),
	    shadow_device_counter(devices, SD_INPUT_POINTER),
	    shadow_device_counter(devices, SD_PEN_STROKES),
	    shadow_device_counter(devices, SD_PEN_CONTACTS),
	    shadow_device_counter(devices, SD_PEN_PRESSURES),
	    shadow_device_counter(devices, SD_PEN_CHANGES) ? "true" : "false",
	    shadow_device_counter(devices, SD_PEN_FRAMES), shadow_device_counter(devices, SD_PEN_TILES),
	    shadow_device_counter(devices, SD_PEN_BYTES), p95(pen->captureLatency),
	    pen->frameLatency.count, p95(pen->frameLatency), pen->ackLatency.count,
	    p95(pen->ackLatency));
	return n > 0 && (size_t)n < capacity ? n : 0;
}
