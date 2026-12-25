/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_SCHEDULER_H
#define FREERDP_SHADOW_SCHEDULER_H

#include <freerdp/server/shadow.h>
#include <winpr/interlocked.h>

enum
{
	SS_PEER,
	SS_AUDIO,
	SS_CAPTURE,
	SS_ROLES
};
enum
{
	SS_HEALTHY,
	SS_BUSY,
	SS_CONTENDED,
	SS_SATURATED,
	SS_LEVELS
};
enum
{
	SS_RUNQUEUE,
	SS_QUOTA,
	SS_STALL,
	SS_RECOVER,
	SS_ACTIONS
};

/* Only the peer updates the totals. Times are microseconds. */
typedef struct
{
	UINT64 runUs[SS_ROLES], waitUs[SS_ROLES], dispatches[SS_ROLES];
	UINT64 lockUs[2], drainUs[2], queueUs, jobs, loopUs, loops, overheadUs;
	UINT64 stateUs[SS_LEVELS], actions[SS_ACTIONS], throttledUs, throttles;
} ShadowScheduleTotals;

typedef struct
{
	UINT64 run, wait, count;
	LONG tid;
} ShadowSchedStat;

typedef struct
{
	ShadowScheduleTotals totals;
	BOOL enabled, recovering, hasPsi, hasThrottle;
	UINT32 eligible, physical, quotaMilli, limit, pressure, psiPpm, weight, roles;
	UINT32 avgWaitUs[SS_ROLES];
	/* Internal state below this line is never exported. */
	ShadowSchedStat prev[SS_ROLES];
	UINT64 next, nextConfig, previous, healthy, psi, throttle, periods;
	UINT64 captureUs, captureJobs;
	UINT64 longest, detailTick;
	UINT32 bad, fast, slow, online;
	UINT64 lastJobs, lastQueue, lastLate, lastGap;
	DECLSPEC_ALIGN(8) volatile LONG64 audioLock, audioDrain, audioLate;
	volatile LONG audioTid, observe, constrained;
	char cgroup[1024];
} ShadowScheduler;

typedef struct
{
	DECLSPEC_ALIGN(8) volatile LONG64 queueUs, jobs;
	volatile LONG tid, workers;
} ShadowCaptureSchedule;

FREERDP_API void shadow_capture_thread(rdpShadowServer* server, BOOL running);
FREERDP_API UINT32 shadow_capture_workers(rdpShadowServer* server);
FREERDP_API void shadow_capture_worker_observed(rdpShadowServer* server, UINT64 queueNs);
void shadow_scheduler_worker(void* user, UINT64 queueNs);
void shadow_scheduler_audio(ShadowScheduler* s, BOOL running);
void shadow_scheduler_tick(rdpShadowEncoder* e, UINT64 now);
void shadow_scheduler_reset(rdpShadowEncoder* e);
UINT32 shadow_scheduler_limit(UINT32 eligible, UINT32 physical, UINT32 quotaMilli, UINT32 pressure,
                              UINT32 online);
void shadow_scheduler_policy(ShadowScheduler* s, UINT64 now, UINT32 delay, BOOL throttled,
                             BOOL stalled, BOOL audio);
UINT64 shadow_scheduler_clock(void);
void shadow_scheduler_channel(ShadowScheduler* s, BOOL peer, UINT64 start, UINT64 acquired,
                              UINT64 drained);
void shadow_scheduler_observe(ShadowScheduler* s, UINT64 start);
#endif
