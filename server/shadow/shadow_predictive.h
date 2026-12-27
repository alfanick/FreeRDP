/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_PREDICTIVE_H
#define FREERDP_SHADOW_PREDICTIVE_H

#include <freerdp/multitransport.h>
#include "shadow_relay.h"

enum
{
	SHADOW_PREDICT_OFF,
	SHADOW_PREDICT_LOW,
	SHADOW_PREDICT_MEDIUM,
	SHADOW_PREDICT_HIGH,
	SHADOW_PREDICT_AUTO
};

enum
{
	SHADOW_COST_FILTER,
	SHADOW_COST_ANALYSIS,
	SHADOW_COST_MOTION,
	SHADOW_COST_RESAMPLE,
	SHADOW_COST_REFINE,
	SHADOW_COST_COUNT
};

/* All times here use milliseconds, except the CPU ledger (microseconds).
 * Rates are decimal kbit/s. Keep one model per transport, never pool ACKs. */
typedef struct
{
	UINT64 samples, rateSamples, rejected, resets;
	UINT64 updated, rateUpdated, lastMeasure, lastBytes, lastLoss, lastTick;
	UINT32 baseMs, queueMs, forecastMs, horizonMs, bandwidthKbps, safeKbps, queued;
	double delay, trend, jitter, confidence;
	double residual, gain, rateGain, rateResidual;
	double delayNoise, rateNoise, delayProcess, rateProcess;
	double p00, p01, p11, logRate, rateVariance;
	UINT32 shifts, spikes, pressure, lastFlight;
	BOOL sampled, relayed;
} ShadowPredictiveLink;

typedef struct
{
	UINT64 now, lastAck, measured, tcpBytes, frames, transportSample;
	UINT32 limit, rtt, queued, ack, depth, inflight, estimate, encode, fps;
	BOOL manualQuality, cpuBusy;
	const FreeRDP_MultitransportStats* udp;
	const ShadowRelaySample* relay;
} ShadowPredictiveInput;

/* Owned by the peer thread. Other workers get only the published policy. */
typedef struct
{
	ShadowPredictiveLink tcp, udp;
	UINT32 mode, effective, pressure, safeKbps, intervalMs, budgetUs;
	BOOL active, ewma, udpGfx, cpuOnly;
	UINT64 cpuUs, costs[SHADOW_COST_COUNT], exhaustions, backoffs, reductions;
	UINT64 nextTick, lastBusy, lastRefill, lastRaise, goodSince, badSince, lastFrames;
	UINT64 cpuHeldUntil, pressureUntil;
	INT64 creditUs;
	UINT32 misses, lastPressure;
} ShadowPredictive;

void shadow_predictive_init(ShadowPredictive* p, const char* mode, UINT64 nowMs);
BOOL shadow_predictive_mode(ShadowPredictive* p, const char* mode, UINT64 nowMs);
const char* shadow_predictive_name(UINT32 mode);
void shadow_predictive_tick(ShadowPredictive* p, int tcpFd, const ShadowPredictiveInput* in);

/* Wrap optional work a batch at a time. A zero start denies the batch.
 * Intervals must not overlap. The two-argument end charges analysis. */
UINT64 shadow_predictive_begin(ShadowPredictive* p, UINT64 nowMs);
void shadow_predictive_end(ShadowPredictive* p, UINT64 start);
void shadow_predictive_charge(ShadowPredictive* p, UINT64 start, UINT32 component);
BOOL shadow_predictive_expired(const ShadowPredictive* p, UINT64 start);

#endif /* FREERDP_SHADOW_PREDICTIVE_H */
