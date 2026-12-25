/* SPDX-License-Identifier: Apache-2.0 */
#include <winpr/sysinfo.h>
#include "../shadow.h"
#include "../shadow_bandwidth.h"
#include "../shadow_encoder.h"
#include "../shadow_detail.h"

/* Simulate a recovery using the same peer state that a live resize clears.
 * No timer sleeps or live server are needed. */
static BOOL test_handoff(void)
{
	rdpShadowClient client = { 0 };
	rdpShadowEncoder enc = { .client = &client,
		                     .gfxSnapshotWidth = 1024,
		                     .targetBitrate = 8000000 };
	ShadowPerformance* p = &enc.perf;
	BOOL ok = FALSE;
	RDPGFX_POINT16 destination = { 64, 0 };
	const RDPGFX_SURFACE_TO_SURFACE_PDU move = { .rectSrc = { 0, 0, 64, 64 },
		                                         .destPtsCount = 1,
		                                         .destPts = &destination };
	client.context.settings = freerdp_settings_new(FREERDP_SETTINGS_SERVER_MODE);
	p->dirtyCount = 80;
	p->dirty = calloc(p->dirtyCount, 1);
	p->fps = 30;
	p->codec = "AVC420";
	p->width = 1024;
	p->height = 320;
	p->stride = p->width * 4;
	p->video = calloc(p->height, p->stride);
	if (!client.context.settings || !p->video || !p->dirty ||
	    !freerdp_settings_set_bool(client.context.settings, FreeRDP_GfxPlanar, TRUE))
		goto out;
	p->dirty[1] = 2;
	p->dirty[2] = 3;
	p->pending = 2;
	p->predictive.mode = SHADOW_PREDICT_AUTO;
	p->predictive.active = p->predictive.cpuOnly = TRUE;
	shadow_detail_transition(p, 10);
	p->predictive.active = FALSE;
	shadow_detail_transition(p, 20);
	if (p->handoff.tiles)
		goto out;
	p->predictive.active = TRUE;
	p->predictive.cpuOnly = FALSE;
	shadow_detail_transition(p, 30);
	p->predictive.cpuOnly = TRUE;
	shadow_detail_transition(p, 40);
	p->predictive.active = FALSE;
	shadow_detail_transition(p, 50);
	if (!p->handoff.tiles || p->handoff.left != 2 || p->handoff.due <= 50)
		goto out;
	shadow_detail_copy(&enc, &move);
	if (!p->handoff.tiles || p->handoff.left != 1 || p->handoff.tiles[1] || !p->handoff.tiles[2] ||
	    p->dirty[0] || p->dirty[1] != 1 || p->pending != 2)
		goto out;
	/* Renewed CPU pressure defers an outstanding network repair. */
	p->predictive.active = TRUE;
	shadow_detail_transition(p, 60);
	if (p->handoff.tiles)
		goto out;
	p->predictive.active = FALSE;
	shadow_detail_transition(p, 70);
	if (!p->handoff.tiles || p->handoff.left != 2)
		goto out;
	shadow_detail_transition(p, p->handoff.expires);
	if (p->handoff.tiles || p->pending != 2)
		goto out;

	/* A whole grid of non-text AVC tiles must not monopolize a peer pass. */
	memset(p->dirty, 3, p->dirtyCount);
	p->pending = (UINT32)p->dirtyCount;
	p->predictive.active = TRUE;
	p->predictive.cpuOnly = FALSE;
	shadow_detail_transition(p, 100);
	p->predictive.active = FALSE;
	shadow_detail_transition(p, 150);
	shadow_device_add(&p->devices, SD_INPUT_KEYBOARD, 1);
	p->handoff.due = 0;
	if (!shadow_detail_idle(&enc) || p->handoff.cursor || p->handoff.keys != 1)
		goto out;
	shadow_device_set(&p->devices, SD_SPEAKER_QUEUE_FRAMES, 960);
	p->handoff.due = 0;
	if (!shadow_detail_idle(&enc) || p->handoff.cursor)
		goto out;
	shadow_device_set(&p->devices, SD_SPEAKER_QUEUE_FRAMES, 0);
	p->handoff.due = 0;
	if (!shadow_detail_idle(&enc) || p->handoff.cursor != 64 || p->pending != 16)
		goto out;
	p->handoff.due = 0;
	if (!shadow_detail_idle(&enc) || p->handoff.tiles || p->pending)
		goto out;
	ok = TRUE;
out:
	shadow_performance_clear(&enc);
	free(p->video);
	freerdp_settings_free(client.context.settings);
	return ok;
}

int TestShadowPerformance(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	if (!test_handoff())
		return -1;
	if (shadow_bandwidth_kbps("500") != 500 || shadow_bandwidth_kbps("100001") != 100001 ||
	    shadow_bandwidth_kbps("250000") != 250000 ||
	    shadow_bandwidth_kbps("4294967") != SHADOW_MAX_KBPS || shadow_bandwidth_kbps("4294968") ||
	    shadow_bandwidth_kbps("499") || shadow_bandwidth_kbps("-4294966796") ||
	    shadow_bandwidth_kbps("250000k") || shadow_bandwidth_kbps("999999999999999999999") ||
	    shadow_bandwidth_kbps(""))
		return -1;

	ShadowLatency latency = { 0 };
	shadow_latency_observe(&latency, 0);
	shadow_latency_observe(&latency, 1);
	shadow_latency_observe(&latency, 2);
	shadow_latency_observe(&latency, 2500);
	shadow_latency_observe(&latency, 2501);
	if (latency.sum != 5004 || latency.bins[0] != 2 || latency.bins[1] != 1 ||
	    latency.bins[12] != 1 || latency.bins[13] != 1)
		return -1;

	rdpShadowServer server = { .h264BitRate = 26000000 };
	rdpShadowEncoder enc = { .server = &server, .adaptive = TRUE };
	shadow_performance_init(&enc);
	enc.frameId = 1;
	enc.lastAckframeId = UINT32_MAX - 1;
	if (shadow_encoder_inflight_frames(&enc) != 3)
		return -1;
	shadow_performance_ack(&enc, 0, 32);
	if (shadow_encoder_inflight_frames(&enc) != 1 || enc.queueDepth != 32)
		return -1;
	/* Duplicate, late and unsent IDs cannot advance the ledger or change its queue. */
	shadow_performance_ack(&enc, 0, 5);
	shadow_performance_ack(&enc, UINT32_MAX, 7);
	shadow_performance_ack(&enc, 2, 100);
	if (enc.queueDepth != 32 || enc.lastAckframeId != 0)
		return -1;
	shadow_performance_ack(&enc, 1, SUSPEND_FRAME_ACKNOWLEDGEMENT);
	if (shadow_encoder_inflight_frames(&enc) || enc.queueDepth != SUSPEND_FRAME_ACKNOWLEDGEMENT)
		return -1;
	enc.frameId++;
	enc.perf.frameBytes = 4000000;
	enc.perf.fps = 30;
	shadow_performance_sent(&enc, GetTickCount64());
	if (shadow_encoder_inflight_frames(&enc) ||
	    enc.perf.byteDebt > server.h264BitRate * 120ULL / 8000)
		return -1;
	shadow_performance_ack(&enc, 2, QUEUE_DEPTH_UNAVAILABLE);
	if (enc.queueDepth != QUEUE_DEPTH_UNAVAILABLE || enc.lastAckframeId != 2 ||
	    enc.perf.ackTimes[2] != 0)
		return -1;
	enc.tileLevel = 4;
	enc.perf.quality = 2;
	if (shadow_performance_level(&enc, 16) != 0 || shadow_performance_level(&enc, 100) != 2)
		return -1;
	enc.perf.sentCodecId = RDPGFX_CODECID_AVC420;
	shadow_performance_clear(&enc);
	if (enc.perf.sentCodecId != 0)
		return -1;
	shadow_performance_close(&enc);
	return 0;
}
