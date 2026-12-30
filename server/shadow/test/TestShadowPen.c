/* SPDX-License-Identifier: Apache-2.0 */
#undef NDEBUG
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <winpr/sysinfo.h>
#include "../shadow.h"
#include "../shadow_rfx_dirty.h"

static UINT32 pixels[640][640];
static const BYTE* data = (const BYTE*)pixels;
static const RECTANGLE_16 full = { 0, 0, 640, 640 };

static void path_test(rdpShadowEncoder* e)
{
	rdpShadowClient* client = e->client;
	ShadowPerformance* p = &e->perf;
	ShadowActivity* a = &p->activity;
	RFX_RECT* cells = nullptr;
	BOOL remaining = FALSE;
	assert(shadow_rfx_seed(e, data, sizeof(pixels[0]), 640, 640));
	memset(pixels, 1, sizeof(pixels));
	ShadowPenPoint start = { .time = 100, .x = 5, .y = 5, .ink = TRUE };
	ShadowPenPoint end = { .time = 110, .x = 540, .y = 540, .ink = TRUE, .join = TRUE };
	shadow_pen_record(client, start, 20, 0);
	shadow_pen_record(client, end, 450, 0);

	/* No credit, keyboard pending, and the first capture predates the pen. */
	p->predictive.active = TRUE;
	p->predictive.creditUs = -1000;
	a->key = 90;
	a->captured = 99;
	assert(!shadow_pen_plan(e, data, &full, 115, &cells, &remaining));
	a->captured = 105;
	assert(shadow_pen_plan(e, data, &full, 115, &cells, &remaining) == 4);
	assert(remaining && p->pen.frameInput == 100 && a->key == 90);
	free(cells);
	a->captured = 112;
	assert(shadow_pen_plan(e, data, &full, 115, &cells, &remaining) == 12);
	assert(cells[0].x == 512 && cells[0].y == 512 && p->pen.frameInput == 110);
	BOOL seen[100] = { 0 };
	for (size_t i = 0; i < SHADOW_PEN_BATCH; i++)
	{
		const size_t x = cells[i].x / 64, y = cells[i].y / 64;
		assert(x < 10 && y < 10 && !seen[y * 10 + x]);
		seen[y * 10 + x] = TRUE;
		if (i < 9)
			assert(x >= 7 && y >= 7);
	}
	free(cells);
	/* Cross the centre but leave the opposite corners of the bounding box alone. */
	memset(pixels, 0, sizeof(pixels));
	pixels[512][0] = pixels[0][512] = pixels[319][319] = 1;
	p->predictive.active = FALSE;
	assert(shadow_pen_plan(e, data, &full, 115, &cells, &remaining) == 1);
	assert(remaining && cells[0].x == 256 && cells[0].y == 256);
	free(cells);
	a->sentPointer = (RECTANGLE_16){ 0, 512, 10, 522 };
	a->pointer = (RECTANGLE_16){ 512, 0, 522, 10 };
	a->sentGeneration = 1;
	a->pointerGeneration = 2;
	assert(shadow_pen_plan(e, data, &full, 115, &cells, &remaining) == 3);
	assert(p->pen.frameTiles == 1 && cells[0].x == 256);
	assert(shadow_activity_pointer(a, cells, 3, 1) == 3 && a->pointerTiles == 2);
	free(cells);
	/* Coincident footprints and a tightly clipped damage rectangle. */
	a->pointer = a->sentPointer = (RECTANGLE_16){ 310, 310, 320, 320 };
	const RECTANGLE_16 tiny = { 319, 319, 320, 320 };
	assert(shadow_pen_plan(e, data, &tiny, 115, &cells, &remaining) == 1);
	assert(!remaining && shadow_activity_pointer(a, cells, 1, 1) == 1 && a->pointerTiles == 1);
	shadow_rfx_commit_tiles(e, data, sizeof(pixels[0]), cells, 1, 0);
	free(cells);
	assert(!shadow_pen_plan(e, data, &tiny, 115, &cells, &remaining) && !cells);
	pixels[319][319] = 2;
	shadow_activity_pause(a);
	assert(a->sentGeneration == 1 && a->sentPointer.top == 310);
	assert(shadow_pen_active(e, 259) && !shadow_pen_active(e, 260));
	assert(!p->pen.path.count);

	/* Hover and a new stroke cannot join two dots. No stale priority after a layout change. */
	a->captured = 120;
	shadow_pen_record(client, start, UINT32_MAX, 0);
	shadow_pen_record(client, (ShadowPenPoint){ .time = 105, .x = 100, .y = 100 }, 0, 0);
	end.join = FALSE;
	shadow_pen_record(client, end, 100, 0);
	assert(!shadow_pen_plan(e, data, &full, 120, &cells, &remaining));
	client->layoutGeneration = 1;
	assert(!shadow_pen_plan(e, data, &full, 120, &cells, &remaining));
	shadow_pen_reset(client);
	assert(!shadow_pen_record(client, start, 100, 0));
	assert(!shadow_pen_active(e, 120));
	client->suppressOutput = TRUE;
	assert(!shadow_pen_record(client, end, 100, 1));
	client->suppressOutput = FALSE;
	assert(!shadow_pen_active(e, 120));
	for (UINT64 i = 0; i < 90; i++)
	{
		end.time = 200 + i;
		end.join = i > 0;
		shadow_pen_record(client, end, 100, 1);
	}
	assert(p->pen.path.count == ARRAYSIZE(p->pen.path.points));
	shadow_pen_reset(client);
	/* Clipped bottom right tile of an odd-sized display. */
	assert(shadow_rfx_seed(e, data, sizeof(pixels[0]), 577, 577));
	pixels[576][576] = 1;
	a->captured = 300;
	shadow_pen_record(client, (ShadowPenPoint){ .time = 300, .x = 576, .y = 576 }, 0, 1);
	assert(shadow_pen_plan(e, data, &full, 300, &cells, &remaining) == 1);
	assert(cells[0].width == 1 && cells[0].height == 1);
	free(cells);
	shadow_pen_reset(client);
}

static void delivery_test(rdpShadowEncoder* e)
{
	ShadowPerformance* p = &e->perf;
	const UINT64 now = GetTickCount64();
	p->fps = 30;
	p->maxFps = 60;
	p->debtTime = p->lastFrame = now;
	p->byteDebt = e->targetBitrate;
	p->activity.captured = now - 3;
	p->activity.key = now - 15;
	p->activity.urgent = TRUE;
	shadow_pen_record(e->client, (ShadowPenPoint){ .time = now - 7, .ink = TRUE }, 100, 1);
	assert(shadow_performance_bulk_wait(e) && !shadow_performance_wait(e));
	p->queued = e->targetBitrate;
	assert(shadow_performance_wait(e));
	p->queued = 0;
	p->predictive.active = TRUE;
	p->predictive.safeKbps = 1000;
	p->predictive.tcp.queued = 10000;
	assert(shadow_performance_wait(e));
	p->predictive.tcp.queued = 0;
	assert(!shadow_performance_wait(e));
	RFX_RECT* cells = nullptr;
	BOOL remaining = FALSE;
	pixels[0][0] = 1;
	assert(shadow_pen_plan(e, data, &full, now, &cells, &remaining) == 1);
	free(cells);
	assert(!shadow_performance_level(e, 50));
	p->frameBytes = 234;
	e->frameId = 1;
	shadow_performance_sent(e, now);
	assert(p->pen.frameLatency.count == 1 && p->pen.captureLatency.ms[0] == 4);
	assert(p->activity.key && !p->activity.interactiveFrames && !p->activity.inputLatency.sum);
	assert(shadow_device_counter(&p->devices, SD_PEN_BYTES) == 234);
	shadow_performance_ack(e, 2, 1);
	assert(!p->pen.ackLatency.count);
	shadow_performance_ack(e, 1, 1);
	shadow_performance_ack(e, 1, 1);
	assert(p->pen.ackLatency.count == 1 && p->pen.ackLatency.ms[0] >= p->pen.frameLatency.ms[0]);
	/* Another tile for the same input updates volume but must not bias latency. */
	assert(shadow_pen_plan(e, data, &full, now, &cells, &remaining) == 1);
	free(cells);
	e->frameId++;
	shadow_performance_sent(e, now);
	shadow_performance_ack(e, 2, SUSPEND_FRAME_ACKNOWLEDGEMENT);
	assert(p->pen.ackLatency.count == 1 && p->pen.frameLatency.count == 1);
	char json[1024];
	assert(shadow_pen_status(json, sizeof(json), e));
	assert(strstr(json, "\"pen_frames\":2,\"pen_tiles\":2,") &&
	       strstr(json, "\"pen_pressure_varies\":true,") &&
	       strstr(json, "\"pen_capture_p95_ms\":4,"));
	assert(!shadow_pen_status(json, 16, e));
	/* Sending background damage on a tile path must leave the pen clock alone. */
	p->pen.nextFrame = 0;
	e->frameId++;
	shadow_performance_sent(e, now);
	assert(!p->pen.nextFrame);
	/* A delayed ACK must not consume the timing slot of a newer frame with
	 * the same ring index, including at the wrap of the frame identifier. */
	p->activity.urgent = FALSE;
	p->pen.frameInput = now - 3;
	p->pen.frameTiles = 1;
	e->frameId = UINT32_MAX;
	shadow_performance_sent(e, now);
	p->pen.frameInput = now - 1;
	p->pen.frameTiles = 1;
	e->frameId += ARRAYSIZE(p->ackTimes);
	shadow_performance_sent(e, now);
	shadow_performance_ack(e, UINT32_MAX, 1);
	assert(p->pen.ackLatency.count == 1);
	shadow_performance_ack(e, e->frameId, 1);
	assert(p->pen.ackLatency.count == 2);
}

int TestShadowPen(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	rdpShadowClient client = { 0 };
	rdpShadowEncoder e = { .client = &client, .targetBitrate = 8000000, .adaptive = TRUE };
	client.encoder = &e;
	InitializeCriticalSection(&client.lock);
	path_test(&e);
	delivery_test(&e);
	shadow_rfx_invalidate_snapshot(&e);
	DeleteCriticalSection(&client.lock);
	return 0;
}
