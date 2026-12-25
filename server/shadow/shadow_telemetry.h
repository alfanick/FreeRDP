/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_TELEMETRY_H
#define FREERDP_SHADOW_TELEMETRY_H

#include <freerdp/server/shadow.h>
#include "shadow_device_metrics.h"
#include "shadow_predictive.h"
#include "shadow_scheduler.h"

/* Internally each observation increments exactly one bin. Convert to cumulative
 * buckets at publication time, so frame processing never formats or allocates. */
typedef struct
{
	UINT64 bins[14];
	UINT64 sum;
} ShadowLatency;

typedef struct
{
	UINT64 samples, rateSamples, rejected, resets;
} ShadowFilterTotals;

typedef struct
{
	UINT64 frames, fills, moves, cacheHits, refined, upgrades, planar;
	UINT64 sent, received, udpSent, udpReceived, retransmits;
	UINT64 udpGfx, udpCamera, udpSpeaker, udpMic;
	UINT64 udpOffers, udpReady, udpFallbacks;
	UINT64 devices[SHADOW_DEVICE_COUNTER_COUNT];
	ShadowFilterTotals tcp, udp;
	ShadowScheduleTotals scheduler;
	UINT32 schedulerRoles;
	BOOL schedulerThrottle;
	UINT64 costs[SHADOW_COST_COUNT], cpuUs, exhaustions, backoffs, reductions;
	UINT64 interactiveBytes, interactiveFrames, analyzed, copiedPixels, mediaFrames, pointerFrames;
	ShadowLatency ack, encode, input, response, detail, analysis;
} ShadowTotals;

typedef struct
{
	UINT64 started, nextIdle, sessions;
	BOOL active;
	ShadowTotals completed;
} ShadowTelemetry;

void shadow_latency_observe(ShadowLatency* h, UINT64 elapsed);
void shadow_telemetry_start(rdpShadowServer* server);
DWORD shadow_telemetry_idle(rdpShadowServer* server);
void shadow_telemetry_connected(rdpShadowEncoder* encoder);
void shadow_telemetry_disconnected(rdpShadowEncoder* encoder);
DWORD shadow_telemetry_tick(rdpShadowEncoder* encoder);
#ifdef __linux__
int shadow_scheduler_status(char* dst, size_t capacity, const ShadowScheduler* scheduler);
#endif

#endif
