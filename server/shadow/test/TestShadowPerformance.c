/* SPDX-License-Identifier: Apache-2.0 */
#include <winpr/sysinfo.h>
#include "../shadow.h"
#include "../shadow_bandwidth.h"
#include "../shadow_encoder.h"

int TestShadowPerformance(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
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
