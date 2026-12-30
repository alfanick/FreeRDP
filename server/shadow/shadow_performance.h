/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_PERFORMANCE_H
#define FREERDP_SHADOW_PERFORMANCE_H

#include <freerdp/server/shadow.h>
#include <freerdp/multitransport.h>
#include <winpr/interlocked.h>
#include "shadow_device_metrics.h"
#include "shadow_telemetry.h"
#include "shadow_predictive.h"
#include "shadow_scheduler.h"
#include "shadow_activity.h"
#include "shadow_pen.h"
#include "shadow_playback.h"

typedef struct
{
	int fd, tcpFd;
	ShadowPredictive predictive;
	ShadowRelaySample relay;
	BOOL allowRelay;
	ShadowScheduler scheduler;
	ShadowActivity activity;
	ShadowPen pen;
	ShadowPlaybackBudget playback;
	char path[108];
	UINT32 quality, fps, ceiling, targetFps, maxFps;
	UINT64 byteDebt, debtTime, frameBytes, motionFrames, lastMotion, scrollUntil, lastReduction,
	    lastMeasurement;
	UINT32 rtt, queued, ackMs, throughput, actualFps, estimated, late;
	UINT64 lastSample, lastProbe, nextFrame, lastFrame, deadline, lastBytes;
	UINT64 lastFps, frames, counted, totalBytes, tcpBytes, previousLoss;
	UINT64 ackTimes[64];
	ShadowLatency ackLatency, encodeLatency;
	UINT64 sessionStarted, nextPublish;
	BOOL udpRequested;
	UINT64 fills, copies, hits, upgrades, refinements, planar;

	UINT32 encodeMs;
	UINT16 sequence;
	BOOL measuring, initialized, resetSurface, forceRefresh, refining, software, udpEnabled;
	BOOL videoFailed, deferred;
	const char* codec;
	const char* requested;
	const char* negotiated;
	const char* fallback;
	char offers[512]; /* bounded list of hexadecimal version/flag pairs */
	UINT32 preferredCaps;
	UINT32 sentCodecId;
	FreeRDP_MultitransportStats udp;
	ShadowDeviceMetrics devices;
	BYTE* video;
	UINT32 width, height, stride;
	size_t videoSize;
	/* One pass over damage inherited from a constrained connection. */
	struct
	{
		BYTE* tiles;
		UINT32 left;
		size_t cursor;
		BOOL network;
		UINT64 due, expires, keys;
	} handoff;
	BYTE* dirty;
	size_t dirtyCount;
	UINT32 pending;
	void* cache;
} ShadowPerformance;

typedef struct
{
	UINT32 captureWidth, captureHeight, logicalWidth, logicalHeight;
} ShadowDimensions;

void shadow_performance_init(rdpShadowEncoder* enc);
void shadow_performance_clear(rdpShadowEncoder* enc);
void shadow_performance_close(rdpShadowEncoder* enc);
BOOL shadow_performance_transport(rdpShadowClient* client);
void shadow_performance_tick(rdpShadowEncoder* enc);
const char* shadow_performance_backend(const rdpShadowEncoder* enc, BOOL* hardware);
const char* shadow_performance_quality(const rdpShadowEncoder* enc);
ShadowDimensions shadow_performance_dimensions(const rdpShadowEncoder* enc);
void shadow_performance_sent(rdpShadowEncoder* enc, UINT64 start);
void shadow_performance_ack(rdpShadowEncoder* enc, UINT32 id, UINT32 depth);
BOOL shadow_performance_wait(rdpShadowEncoder* enc);
BOOL shadow_performance_bulk_wait(rdpShadowEncoder* enc);
UINT32 shadow_performance_level(rdpShadowEncoder* enc, UINT32 count);
#endif
