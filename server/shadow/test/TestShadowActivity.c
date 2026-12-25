/* SPDX-License-Identifier: Apache-2.0 */
/* Synthetic damage on a clipped tile grid. No desktop, sleeps or live traffic. */
#undef NDEBUG
#include <assert.h>
#include <time.h>
#include <freerdp/config.h>
#include <winpr/sysinfo.h>

static UINT64 tick = 10000;
int __wrap_clock_gettime(clockid_t id, struct timespec* t)
{
	assert(id == CLOCK_THREAD_CPUTIME_ID);
	static long ns;
	*t = (struct timespec){ .tv_sec = 1, .tv_nsec = (ns += 1000) };
	return 0;
}

#undef GetTickCount64
#define GetTickCount64() tick
#include "../shadow_activity.c"

enum
{
	WIDTH = 18 * 64 + 3,
	HEIGHT = 2 * 64 + 5,
	STEP = WIDTH * 4,
	COLS = (WIDTH + 63) / 64,
	COUNT = COLS * ((HEIGHT + 63) / 64)
};
static UINT32 pixels[HEIGHT][WIDTH];
static RFX_RECT all[COUNT];
static const BYTE* const src = (const BYTE*)pixels;

static void frame(rdpShadowEncoder* e, BOOL moved)
{
	tick += 50;
	e->perf.activity.captured = tick;
	shadow_activity_observe(e, src, STEP, all, COUNT, moved);
}

static void typing(rdpShadowEncoder* e)
{
	ShadowActivity* a = &e->perf.activity;
	frame(e, FALSE);
	/* A busy meter shares the window with a quiet input line. An equally
	 * quiet change outside the focused window must not take precedence. */
	const size_t echo = COLS + 12;
	RFX_RECT tiles[] = { all[0],
		                 all[2],
		                 all[3],
		                 all[4],
		                 all[COLS + 2],
		                 all[COLS + 3],
		                 all[COLS + 4],
		                 all[2 * COLS + 2],
		                 all[2 * COLS + 3],
		                 all[2 * COLS + 4],
		                 all[echo] };
	const UINT16 count = ARRAYSIZE(tiles);
	a->focus = (RECTANGLE_16){ 64, 0, WIDTH, HEIGHT };
	a->key = a->lastKey = tick + 1;
	tick += 2;
	assert(shadow_activity_select(e, tiles, count, FALSE) == count);
	assert(!a->urgent); /* this capture predates the key */
	a->captured = tick;
	shadow_activity_observe(e, src, STEP, tiles, count, FALSE);
	const UINT16 n = shadow_activity_select(e, tiles, count, FALSE);
	assert(n && n < count && a->urgent && a->anchor.left == all[echo].x);
	assert(tiles[0].x == all[echo].x && tiles[0].y == all[echo].y);
	assert(!strcmp(shadow_activity_name(a, tick), "typing"));
	a->key = 0;
	/* Streaming updates keep following the lower line, including when the
	 * competing pane now has a lower motion score. */
	RFX_RECT panes[] = { all[2], all[echo + 1] };
	a->regions[2].motion = 0;
	a->regions[echo + 1].motion = 10;
	tick += 50;
	a->captured = tick;
	shadow_activity_observe(e, src, STEP, panes, 2, FALSE);
	assert(shadow_activity_select(e, panes, 2, FALSE) == 1 && panes[0].x == all[echo + 1].x);
}

static void bulk(rdpShadowEncoder* e)
{
	ShadowActivity* a = &e->perf.activity;
	RFX_RECT tiles[COUNT];
	BOOL seen[COUNT] = { FALSE };
	a->remaining = TRUE;
	a->nextBulk = tick;
	/* A photographic background with a nearby active text line. */
	for (size_t i = 0; i < COUNT; i++)
		a->regions[i].ui = all[i].y == a->anchor.top ? 1 : 2;
	for (size_t i = COLS; i < 2 * COLS; i++)
		a->regions[i].changed = tick;
	e->perf.predictive.safeKbps = 1800;
	/* Continuously changing input-line neighbors cannot monopolize every
	 * opportunity. Each pass sees the damage in its original raster order. */
	for (unsigned i = 0; i < COUNT; i++)
	{
		tick = a->nextBulk;
		a->streamUntil = tick + 1000;
		memcpy(tiles, all, sizeof(tiles));
		const UINT16 n = shadow_activity_select(e, tiles, COUNT, FALSE);
		assert(n && n < COUNT && a->nextBulk > tick);
		for (size_t j = 0; j < n; j++)
			seen[index_at(a, &tiles[j])] = TRUE;
	}
	for (size_t j = 0; j < COUNT; j++)
		assert(seen[j]);
}

static void video(rdpShadowEncoder* e)
{
	ShadowActivity* a = &e->perf.activity;
	ShadowPredictive* p = &e->perf.predictive;
	/* The first tile stays flat. The last is a 3 by 5 clipped gradient. */
	for (unsigned y = 0; y < HEIGHT; y++)
		for (unsigned x = 0; x < WIDTH; x++)
			pixels[y][x] = x < 64 && y < 64 ? 0xff334455 : 0xff000000u | (y << 8) | (x & 255);
	for (unsigned i = 0; i < 12; i++)
		frame(e, FALSE);
	assert(!strcmp(shadow_activity_name(a, tick), "video") && a->videoFps);
	assert(a->regions[0].ui == 1 && a->regions[COUNT - 1].ui == 2);
	a->scale = 4;
	const UINT32* out = (const UINT32*)shadow_activity_filter(e, src, STEP, all, COUNT);
	assert(out && out != &pixels[0][0] && out[0] == pixels[0][0]);
	const size_t end = WIDTH * HEIGHT - 1;
	assert(out[end] == out[end - 2] && out[end] != pixels[HEIGHT - 1][WIDTH - 1]);
	assert(out[end] != out[end - WIDTH]); /* final one-row block */
	assert(pixels[HEIGHT - 1][WIDTH - 1] != pixels[HEIGHT - 1][WIDTH - 3]);
	/* Restore native detail before climbing above the initial frame rate. */
	const UINT32 initial = a->videoFps;
	p->safeKbps = 50000;
	for (unsigned i = 0; i < 100 && a->videoFps <= initial; i++)
	{
		tick += 500;
		a->videoUntil = tick + 1000;
		shadow_activity_feedback(e, 512, tick);
		if (a->scale > 1)
			assert(a->videoFps <= initial);
	}
	assert(a->scale == 1 && a->videoFps > initial && a->videoFps <= e->perf.fps);
	frame(e, TRUE);
	assert(!strcmp(shadow_activity_name(a, tick), "scroll") && a->videoUntil <= tick);
	assert(shadow_activity_select(e, all, COUNT, TRUE) == COUNT);
	assert(shadow_activity_filter(e, src, STEP, all, COUNT) == src);
}

static void pointer_priority(rdpShadowEncoder* e)
{
	ShadowActivity* a = &e->perf.activity;
	ShadowPredictive* p = &e->perf.predictive;
	shadow_activity_clear(a);
	e->gfxSnapshotValid = TRUE;
	shadow_predictive_init(p, "high", tick);
	memset(pixels, 0x44, sizeof(pixels));
	frame(e, FALSE);
	p->safeKbps = 2000;
	/* A clipped pointer jumps across the screen during unrelated animation.
	 * Both footprints must arrive before any of the intervening tiles. */
	a->sentPointer = (RECTANGLE_16){ 59, 52, 72, 61 };
	a->pointer = (RECTANGLE_16){ WIDTH - 2, HEIGHT - 2, WIDTH, HEIGHT };
	a->sentGeneration = 1;
	a->pointerGeneration = 4;
	a->lastScene = tick;
	RFX_RECT tiles[] = { all[3], all[1], all[COUNT - 1], all[0], all[8] };
	const UINT16 n = ARRAYSIZE(tiles);
	assert(shadow_activity_select(e, tiles, n, FALSE) == 3);
	assert(a->pointerOnly && a->pointerTiles == 3 && !a->urgent && !a->anchor.right);
	assert(index_at(a, &tiles[0]) == 1 && index_at(a, &tiles[1]) == COUNT - 1 &&
	       index_at(a, &tiles[2]) == 0);
	/* A simultaneous key must still anchor at the responding line. */
	a->captured = a->key = a->lastKey = ++tick;
	shadow_activity_observe(e, src, STEP, tiles, n, FALSE);
	assert(shadow_activity_select(e, tiles, n, FALSE) > 3);
	assert(!a->pointerOnly && a->urgent && a->anchor.left >= 3 * 64);
	/* A hidden sprite must get erased. A move operation stays atomic. */
	a->key = a->streamUntil = 0;
	a->pointer = (RECTANGLE_16){ 0 };
	shadow_activity_observe(e, src, STEP, tiles, n, FALSE);
	assert(shadow_activity_select(e, tiles, n, FALSE) == 2);
	assert(a->pointerOnly && !a->urgent);
	shadow_activity_observe(e, src, STEP, tiles, n, TRUE);
	assert(shadow_activity_select(e, tiles, n, TRUE) == n && !a->pointerTiles);
	/* Background must eventually get a turn even with a moving pointer. */
	tick += 200;
	shadow_activity_observe(e, src, STEP, tiles, n, FALSE);
	assert(shadow_activity_select(e, tiles, n, FALSE) == n && a->pointerTiles == 2);
	assert(!a->pointerOnly);
	shadow_activity_clear(a);
}

static UINT can_fill(RdpgfxServerContext* gfx, const RDPGFX_SOLID_FILL_PDU* fill)
{
	(void)gfx;
	(void)fill;
	return 0;
}

/* A video closes just as a key is echoed. The blank rectangles must
 * neither consume the whole motion budget nor hide this isolated echo. */
static void movie_to_editor(rdpShadowEncoder* e)
{
	RdpgfxServerContext gfx = { .SolidFill = can_fill };
	rdpShadowClient client = { .rdpgfx = &gfx };
	ShadowActivity* a = &e->perf.activity;
	RFX_RECT tiles[COUNT];
	memcpy(tiles, all, sizeof(tiles));
	e->client = &client;
	e->perf.playback.graphics = 1200;
	e->perf.playback.burstMs = 10;
	memset(pixels, 0, sizeof(pixels));
	pixels[68][140] = 0xffffff;
	a->key = a->lastKey = tick;
	a->remaining = TRUE;
	frame(e, FALSE);
	assert(shadow_activity_select(e, tiles, COUNT, FALSE) == COUNT);
	assert(a->urgent && a->anchor.left == 128 && a->anchor.top == 64);
	assert(!a->pointerOnly && !a->pointerTiles);
	assert(tiles[COUNT - 1].x == 128 && tiles[COUNT - 1].y == 64);

	/* Without the solid fill command, respect the single-tile budget. */
	gfx.SolidFill = NULL;
	a->key = a->streamUntil = 0;
	frame(e, FALSE);
	assert(shadow_activity_select(e, tiles, COUNT, FALSE) == 1);
	e->client = NULL;
	shadow_activity_clear(a);
}

static void denial_and_reset(rdpShadowEncoder* e)
{
	ShadowActivity* a = &e->perf.activity;
	ShadowPredictive* p = &e->perf.predictive;
	const UINT64 analyzed = a->analyzed, exhausted = p->exhaustions;
	p->creditUs = 0;
	p->lastRefill = tick;
	a->key = a->captured = tick;
	shadow_activity_observe(e, src, STEP, all, COUNT, FALSE);
	assert(a->analyzed == analyzed && !a->urgent && p->exhaustions > exhausted);
	assert(shadow_activity_select(e, all, COUNT, FALSE) == COUNT);
	const UINT64 frames = a->mediaFrames;
	assert(a->filtered && a->regions && frames && analyzed);
	e->gfxSnapshotValid = FALSE;
	frame(e, FALSE);
	assert(!a->filtered && !a->regions && !a->count && !a->anchor.right && !a->key);
	assert(a->analyzed == analyzed && a->mediaFrames == frames);
	assert(shadow_activity_filter(e, src, STEP, all, COUNT) == src);
	shadow_activity_clear(a);
}

int main(void)
{
	rdpShadowEncoder e = { .gfxSnapshotWidth = WIDTH,
		                   .gfxSnapshotHeight = HEIGHT,
		                   .gfxSnapshotStep = STEP,
		                   .gfxSnapshotValid = TRUE };
	e.perf.fps = 60;
	for (unsigned i = 0; i < COUNT; i++)
	{
		const UINT16 x = i % COLS * 64, y = i / COLS * 64;
		all[i] = (RFX_RECT){ x, y, MIN(64, WIDTH - x), MIN(64, HEIGHT - y) };
	}
	shadow_predictive_init(&e.perf.predictive, "off", tick);
	frame(&e, FALSE);
	assert(!e.perf.activity.regions && !e.perf.activity.analyzed);
	assert(shadow_activity_select(&e, all, COUNT, FALSE) == COUNT);
	assert(shadow_activity_filter(&e, src, STEP, all, COUNT) == src);
	assert(shadow_predictive_mode(&e.perf.predictive, "high", tick));
	typing(&e);
	bulk(&e);
	video(&e);
	denial_and_reset(&e);
	pointer_priority(&e);
	movie_to_editor(&e);
	puts("Shadow activity tests passed");
	return 0;
}
