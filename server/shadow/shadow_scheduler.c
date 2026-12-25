/* SPDX-License-Identifier: Apache-2.0 */
/* Linux CPU scheduling for Console RDP. All policy lives on the peer. No device
 * thread dereferences peer-owned state after teardown or takes a sampling lock. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <freerdp/config.h>
#include <winpr/sysinfo.h>
#include "shadow.h"
#include "shadow_scheduler.h"
#include <stdio.h>
#include <inttypes.h>
#include <string.h>
#include <time.h>
#ifdef __linux__
#include <sched.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

static void publish_long(volatile LONG* target, LONG value)
{
	const LONG old = InterlockedExchange(target, value);
	WINPR_UNUSED(old);
}

static LONG thread_id(void)
{
#ifdef __linux__
	return (LONG)syscall(SYS_gettid);
#else
	return 0;
#endif
}

UINT64 shadow_scheduler_clock(void)
{
#ifdef __linux__
	struct timespec ts = { 0 };
	if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
		return (UINT64)ts.tv_sec * 1000000 + (UINT64)ts.tv_nsec / 1000;
#endif
	return 0;
}

static void add(volatile LONG64* field, UINT64 amount)
{
	LONG64 old;
	do
	{
		old = InterlockedCompareExchange64(field, 0, 0);
	} while (InterlockedCompareExchange64(field, old + (LONG64)amount, old) != old);
}

void shadow_capture_thread(rdpShadowServer* server, BOOL running)
{
	if (server && server->capture)
		publish_long(&server->capture->schedule.tid, running ? thread_id() : 0);
}

UINT32 shadow_capture_workers(rdpShadowServer* server)
{
	if (!server || !server->capture)
		return 0;
	return (UINT32)InterlockedCompareExchange(&server->capture->schedule.workers, 0, 0);
}

void shadow_capture_worker_observed(rdpShadowServer* server, UINT64 queueNs)
{
	if (!server || !server->capture)
		return;
	ShadowCaptureSchedule* c = &server->capture->schedule;
	add(&c->queueUs, queueNs / 1000);
	add(&c->jobs, 1);
}

void shadow_scheduler_audio(ShadowScheduler* s, BOOL running)
{
#ifdef __linux__
	if (running)
		(void)prctl(PR_SET_NAME, "rdp-speaker", 0, 0, 0);
#endif
	publish_long(&s->audioTid, running ? thread_id() : 0);
}

void shadow_scheduler_channel(ShadowScheduler* s, BOOL peer, UINT64 start, UINT64 acquired,
                              UINT64 drained)
{
	if (!start || acquired < start)
		return;
	const UINT64 lock = acquired - start;
	const UINT64 drain = drained >= acquired ? drained - acquired : 0;
	if (peer)
	{
		s->totals.lockUs[SS_PEER] += lock;
		s->totals.drainUs[SS_PEER] += drain;
	}
	else
	{
		add(&s->audioLock, lock);
		if (drain)
			add(&s->audioDrain, drain);
		if (lock >= 5000)
			add(&s->audioLate, 1);
	}
}

void shadow_scheduler_worker(void* user, UINT64 queueNs)
{
	ShadowScheduler* s = user;
	s->totals.jobs++;
	s->totals.queueUs += queueNs / 1000;
}

void shadow_scheduler_observe(ShadowScheduler* s, UINT64 start)
{
	if (!start)
		return;
	const UINT64 end = shadow_scheduler_clock();
	if (end < start)
		return;
	s->totals.loops++;
	s->totals.loopUs += end - start;
	s->longest = MAX(s->longest, end - start);
}

/* A capacity is a ceiling, not a reservation. A fractional quota can use
 * several CPUs briefly, but burning the whole period at once stalls sound. */
UINT32 shadow_scheduler_limit(UINT32 eligible, UINT32 physical, UINT32 quotaMilli, UINT32 pressure,
                              UINT32 online)
{
	if (!eligible)
		return 0;
	UINT32 capacity = eligible;
	if (quotaMilli)
		capacity = MIN(capacity, MAX(1u, (quotaMilli + 999u) / 1000u));
	if (!pressure && capacity >= online && !quotaMilli)
		return 0;
	/* Even on one pinned CPU, two short jobs let the scheduler preempt
	 * between runs and avoid putting the entire frame on the peer.
	 * Respect an explicit one-CPU (or smaller) bandwidth quota. */
	const UINT32 floor = quotaMilli && quotaMilli <= 1000 ? 1u : 2u;
	if (pressure >= SS_BUSY && physical)
		capacity = MIN(capacity, physical);
	if (pressure >= SS_CONTENDED && capacity > 1)
		capacity--;
	if (pressure >= SS_SATURATED)
		capacity = MAX(1u, capacity / 2);
	return MIN(MAX(capacity, floor), 16u);
}

/* Pressure measurements below are parts per thousand of the last interval
 * spent runnable on the most delayed critical path. PSI is supporting
 * evidence only. A full core doing useful work is not itself a fault. */
void shadow_scheduler_policy(ShadowScheduler* s, UINT64 now, UINT32 delay, BOOL throttled,
                             BOOL stalled, BOOL audio)
{
	s->fast = (s->fast + delay * 3) / 4;
	s->slow = (7 * s->slow + delay) / 8;
	const UINT32 load = MAX(s->fast, s->slow);
	const BOOL corroborated = stalled || (s->hasPsi && s->psiPpm >= 100000);
	const UINT32 wanted = (load >= 300 || (throttled && stalled)) ? SS_SATURATED
	                      : (throttled || load >= 100 || (load >= 30 && corroborated))
	                          ? SS_CONTENDED
	                      : (load >= 30 || (load >= 10 && corroborated)) ? SS_BUSY
	                                                                     : SS_HEALTHY;
	const UINT32 target = audio ? MAX(SS_CONTENDED, wanted) : wanted;
	if (target > s->pressure)
	{
		s->healthy = 0;
		s->recovering = FALSE;
		if (++s->bad >= 2 || audio)
		{
			s->pressure = target;
			s->totals.actions[throttled ? SS_QUOTA : audio ? SS_STALL : SS_RUNQUEUE]++;
			s->bad = 0;
		}
	}
	else
	{
		s->bad = 0;
		if (target >= s->pressure)
		{
			s->healthy = 0;
			s->recovering = FALSE;
		}
		else if (!s->healthy)
			s->healthy = now;
		else if (now - s->healthy >= 3000)
		{
			s->pressure--;
			s->totals.actions[SS_RECOVER]++;
			s->recovering = s->pressure > target;
			s->healthy = now;
		}
	}
}

#ifdef __linux__
static UINT64 thread_time(void)
{
	struct timespec ts = { 0 };
	if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0)
		return 0;
	return (UINT64)ts.tv_sec * 1000000 + (UINT64)ts.tv_nsec / 1000;
}

static BOOL line(const char* path, char* buf, size_t capacity)
{
	FILE* fp = fopen(path, "re");
	if (!fp)
		return FALSE;
	const BOOL ok = fgets(buf, (int)capacity, fp) != nullptr;
	fclose(fp);
	return ok;
}

static UINT64 sample_thread(ShadowScheduler* s, unsigned role, LONG tid)
{
	char path[96], buf[160];
	ShadowSchedStat* old = &s->prev[role];
	ShadowSchedStat v = { .tid = tid };
	s->avgWaitUs[role] = 0;
	const int n = snprintf(path, sizeof(path), "/proc/self/task/%ld/schedstat", (long)tid);
	if (tid <= 0 || n < 0 || (size_t)n >= sizeof(path) || !line(path, buf, sizeof(buf)) ||
	    sscanf(buf, "%" SCNu64 " %" SCNu64 " %" SCNu64, &v.run, &v.wait, &v.count) != 3 || !v.count)
	{
		old->tid = 0;
		return 0;
	}
	s->roles |= 1u << role;
	UINT64 wait = 0;
	if (old->tid == tid && old->run <= v.run && old->wait <= v.wait && old->count <= v.count)
	{
		wait = (v.wait - old->wait) / 1000;
		const UINT64 dispatches = v.count - old->count;
		s->totals.waitUs[role] += wait;
		s->totals.runUs[role] += (v.run - old->run) / 1000;
		s->totals.dispatches[role] += dispatches;
		s->avgWaitUs[role] = dispatches ? (UINT32)MIN(UINT32_MAX, wait / dispatches) : 0;
	}
	*old = v;
	return wait;
}

static void topology(ShadowScheduler* s)
{
	cpu_set_t mask, seen;
	CPU_ZERO(&mask);
	CPU_ZERO(&seen);
	const long online = sysconf(_SC_NPROCESSORS_ONLN);
	s->online = online > 0 ? (UINT32)online : 0;
	s->eligible = s->physical = 0;
	if (sched_getaffinity(0, sizeof(mask), &mask))
		return;
	s->eligible = (UINT32)CPU_COUNT(&mask);
	for (size_t cpu = 0; cpu < CPU_SETSIZE; cpu++)
	{
		if (!CPU_ISSET(cpu, &mask))
			continue;
		char path[128], buf[256];
		unsigned first = 0;
		snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%zu/topology/thread_siblings_list",
		         cpu);
		if (!line(path, buf, sizeof(buf)) || sscanf(buf, "%u", &first) != 1 || first >= CPU_SETSIZE)
			return;
		CPU_SET(first, &seen);
	}
	s->physical = (UINT32)CPU_COUNT(&seen);
}

static void discover(ShadowScheduler* s)
{
	topology(s);
	s->weight = s->quotaMilli = 0;
	char buf[1024], path[1100];
	const char* root = "/sys/fs/cgroup";
	if (!line("/proc/self/cgroup", buf, sizeof(buf)) || strncmp(buf, "0::/", 4) ||
	    !strchr(buf, '\n') || strstr(buf, "/../"))
	{
		s->cgroup[0] = 0;
		return;
	}
	buf[strcspn(buf, "\n")] = 0;
	const int n = snprintf(path, sizeof(path), "%s%s", root, buf + 3);
	if (n < 0 || (size_t)n >= sizeof(s->cgroup))
	{
		s->cgroup[0] = 0;
		return;
	}
	if (strcmp(path, s->cgroup))
	{
		memcpy(s->cgroup, path, (size_t)n + 1);
		s->hasPsi = s->hasThrottle = FALSE;
	}
	char file[1152];
	snprintf(file, sizeof(file), "%s/cpu.weight", path);
	if (line(file, buf, sizeof(buf)))
		(void)sscanf(buf, "%" SCNu32, &s->weight);
	/* The most restrictive visible ancestor sets the long-run upper bound. */
	while (strlen(path) > strlen(root))
	{
		UINT64 limit = 0, period = 0;
		snprintf(file, sizeof(file), "%s/cpu.max", path);
		if (line(file, buf, sizeof(buf)) &&
		    sscanf(buf, "%" SCNu64 " %" SCNu64, &limit, &period) == 2 && period &&
		    limit <= UINT64_MAX / 1000)
		{
			const UINT32 milli = (UINT32)MAX(1ULL, MIN(10000000ULL, 1000 * limit / period));
			if (!s->quotaMilli || milli < s->quotaMilli)
				s->quotaMilli = milli;
		}
		char* cut = strrchr(path, '/');
		if (!cut)
			break;
		*cut = 0;
	}
}

static BOOL group_sample(ShadowScheduler* s, UINT64 elapsed)
{
	BOOL throttled = FALSE, stat = FALSE, psi = FALSE;
	char file[1100], buf[256];
	if (s->cgroup[0])
	{
		snprintf(file, sizeof(file), "%s/cpu.stat", s->cgroup);
		FILE* fp = fopen(file, "re");
		if (fp)
		{
			UINT64 count = 0, duration = 0;
			BOOL gotCount = FALSE, gotTime = FALSE;
			while (fgets(buf, sizeof(buf), fp))
			{
				if (sscanf(buf, "nr_throttled %" SCNu64, &count) == 1)
					gotCount = TRUE;
				if (sscanf(buf, "throttled_usec %" SCNu64, &duration) == 1)
					gotTime = TRUE;
			}
			fclose(fp);
			stat = gotCount && gotTime;
			if (stat && s->hasThrottle && count >= s->periods && duration >= s->throttle)
			{
				s->totals.throttles += count - s->periods;
				s->totals.throttledUs += duration - s->throttle;
				throttled = count > s->periods;
			}
			s->periods = count;
			s->throttle = duration;
		}
		snprintf(file, sizeof(file), "%s/cpu.pressure", s->cgroup);
		if (line(file, buf, sizeof(buf)) && !strncmp(buf, "some ", 5))
		{
			const char* total = strstr(buf, "total=");
			UINT64 value = 0;
			if (total && sscanf(total, "total=%" SCNu64, &value) == 1)
			{
				s->psiPpm = (s->hasPsi && value >= s->psi && elapsed)
				                ? (UINT32)(MIN(value - s->psi, elapsed) * 1000000 / elapsed)
				                : 0;
				s->psi = value;
				psi = TRUE;
			}
		}
	}
	s->hasPsi = psi;
	s->hasThrottle = stat;
	return throttled;
}
#endif

/* The shared capture outlives the peer. Publish only the worker ceiling,
 * never a pointer to memory owned by the connection. */
static ShadowCaptureSchedule* shared_capture(rdpShadowEncoder* e)
{
	return e->server && e->server->capture && e->server->maxClientsConnected == 1
	           ? &e->server->capture->schedule
	           : nullptr;
}

void shadow_scheduler_reset(rdpShadowEncoder* e)
{
	ShadowScheduler* s = &e->perf.scheduler;
	if (!s->enabled)
		return;
	ShadowCaptureSchedule* c = shared_capture(e);
	if (c)
		publish_long(&c->workers, 0);
	publish_long(&s->observe, 0);
	publish_long(&s->constrained, 0);
	shadow_device_set(&e->perf.devices, SD_COMPUTE_PRESSURE, 0);
	s->enabled = s->recovering = s->hasPsi = s->hasThrottle = FALSE;
	s->pressure = s->roles = s->limit = s->bad = s->fast = s->slow = 0;
	s->previous = s->next = s->nextConfig = s->healthy = s->longest = s->detailTick = 0;
	memset(s->prev, 0, sizeof(s->prev));
}

void shadow_scheduler_tick(rdpShadowEncoder* e, UINT64 now)
{
#ifdef __linux__
	ShadowPerformance* p = &e->perf;
	ShadowScheduler* s = &p->scheduler;
	if (p->predictive.mode == SHADOW_PREDICT_OFF ||
	    (p->predictive.mode == SHADOW_PREDICT_AUTO && p->quality != 0) || e->client->inLobby ||
	    !e->client->mayView)
	{
		shadow_scheduler_reset(e);
		return;
	}
	if (now < s->next)
		return;
	const UINT64 start = thread_time();
	const UINT64 elapsed = s->previous ? (now - s->previous) * 1000 : 0;
	ShadowCaptureSchedule* c = shared_capture(e);
	if (!s->enabled)
	{
		s->enabled = TRUE;
		publish_long(&s->observe, 1);
	}
	if (now >= s->nextConfig)
	{
		discover(s);
		s->nextConfig = now + 5000;
	}
	s->roles = 0;
	const UINT64 peer = sample_thread(s, SS_PEER, thread_id());
	const UINT64 audio = sample_thread(s, SS_AUDIO, InterlockedCompareExchange(&s->audioTid, 0, 0));
	const UINT64 capture =
	    sample_thread(s, SS_CAPTURE, c ? InterlockedCompareExchange(&c->tid, 0, 0) : 0);
	const UINT64 wait = MAX(peer, MAX(audio, capture));
	const BOOL throttled = group_sample(s, elapsed);
	s->totals.lockUs[SS_AUDIO] = (UINT64)InterlockedCompareExchange64(&s->audioLock, 0, 0);
	s->totals.drainUs[SS_AUDIO] = (UINT64)InterlockedCompareExchange64(&s->audioDrain, 0, 0);
	const UINT64 late = (UINT64)InterlockedCompareExchange64(&s->audioLate, 0, 0);
	const UINT64 gap = shadow_device_gauge(&p->devices, SD_SPEAKER_GAP_AT);
	if (c)
	{
		const UINT64 jobs = (UINT64)InterlockedCompareExchange64(&c->jobs, 0, 0);
		const UINT64 us = (UINT64)InterlockedCompareExchange64(&c->queueUs, 0, 0);
		if (elapsed)
		{
			s->totals.jobs += jobs - s->captureJobs;
			s->totals.queueUs += us - s->captureUs;
		}
		s->captureJobs = jobs;
		s->captureUs = us;
	}
	const UINT64 jobs = s->totals.jobs - s->lastJobs;
	const UINT64 queue = s->totals.queueUs - s->lastQueue;
	if (elapsed)
	{
		s->totals.stateUs[s->pressure] += elapsed;
		const BOOL workerStall = jobs && queue / jobs >= 1500;
		const BOOL stall = s->longest >= 24000 || workerStall;
		/* A long lock hold may be transport work. Yield sooner on that
		 * channel, but require a local scheduling signal to cut other work. */
		const BOOL missed = (gap && gap != s->lastGap && now - gap < 1000) || late != s->lastLate;
		const BOOL audioStall = missed && (wait >= 2000 || throttled || workerStall);
		const UINT32 delay = (UINT32)(MIN(elapsed, wait) * 1000 / elapsed);
		shadow_scheduler_policy(s, now, delay, throttled, stall, audioStall);
	}
	s->limit =
	    shadow_scheduler_limit(s->eligible, s->physical, s->quotaMilli, s->pressure, s->online);
	if (c)
		publish_long(&c->workers, s->limit ? (LONG)MIN(4u, MIN(s->eligible, s->limit)) : 4);
	publish_long(&s->constrained, s->pressure >= SS_CONTENDED || late != s->lastLate);
	s->lastLate = late;
	s->lastGap = gap;
	s->lastQueue = s->totals.queueUs;
	s->lastJobs = s->totals.jobs;
	s->longest = 0;
	s->previous = now;
	s->next = now + (s->pressure || now - p->lastFrame < 1000 ||
	                         shadow_device_gauge(&p->devices, SD_SPEAKER_ACTIVE)
	                     ? 250
	                     : 1000);
	const UINT64 end = thread_time();
	if (end >= start)
		s->totals.overheadUs += end - start;
#else
	(void)e;
	(void)now;
#endif
}
