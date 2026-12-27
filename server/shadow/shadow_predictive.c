/* SPDX-License-Identifier: Apache-2.0 */
/* Passive per-peer forecasts. Nothing here changes transport congestion control. */
#include "shadow_predictive.h"
#include "shadow_bandwidth.h"
#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __linux__
#include <linux/tcp.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

static const char* const modes[] = { "off", "low", "medium", "high", "auto" };
static const UINT32 budgets[] = { 0, 50000, 200000, 500000 };

const char* shadow_predictive_name(UINT32 mode)
{
	return mode <= SHADOW_PREDICT_AUTO ? modes[mode] : "off";
}

static double bound(double x, double lo, double hi)
{
	return x < lo ? lo : (x > hi ? hi : x);
}

static UINT64 thread_us(void)
{
#if defined(CLOCK_THREAD_CPUTIME_ID)
	struct timespec t = { 0 };
	if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) == 0)
		return (UINT64)t.tv_sec * 1000000 + (UINT64)t.tv_nsec / 1000 + 1;
#endif
	return 0;
}

static void effort(ShadowPredictive* p, UINT32 level, UINT64 now)
{
	if (p->effective == level)
		return;
	p->lastRaise = now;
	p->active = level != SHADOW_PREDICT_OFF;
	p->effective = level;
	p->budgetUs = budgets[level];
	p->creditUs = p->budgetUs / 10;
	p->lastRefill = now;
}

BOOL shadow_predictive_mode(ShadowPredictive* p, const char* mode, UINT64 now)
{
	for (UINT32 i = 0; mode && i <= SHADOW_PREDICT_AUTO; i++)
	{
		if (strcmp(mode, modes[i]))
			continue;
		p->mode = i;
		p->cpuOnly = FALSE;
		p->pressure = p->lastPressure = p->misses = 0;
		p->goodSince = p->badSince = p->cpuHeldUntil = p->pressureUntil = 0;
		p->intervalMs = 50;
		p->lastBusy = p->nextTick = now;
		effort(p, i == SHADOW_PREDICT_AUTO ? 0 : i, now);
		return TRUE;
	}
	return FALSE;
}

void shadow_predictive_init(ShadowPredictive* p, const char* mode, UINT64 now)
{
	memset(p, 0, sizeof(*p));
	const char* filter = getenv("FREERDP_SHADOW_PREDICTIVE_FILTER");
	p->ewma = filter && !strcmp(filter, "ewma");
	if (!shadow_predictive_mode(p, mode, now))
		(void)shadow_predictive_mode(p, "auto", now);
}

UINT64 shadow_predictive_begin(ShadowPredictive* p, UINT64 now)
{
	if (!p->active)
		return 0;
	/* Carry debt forward. No more than 100 ms of unused tokens can accumulate. */
	if (now > p->lastRefill)
	{
		const UINT64 elapsed = now - p->lastRefill;
		p->creditUs += (INT64)((elapsed > 1000 ? 1000 : elapsed) * p->budgetUs / 1000);
		if (p->creditUs > (INT64)p->budgetUs / 10)
			p->creditUs = (INT64)p->budgetUs / 10;
		p->lastRefill = now;
	}
	if (p->creditUs <= 0)
	{
		p->exhaustions++;
		return 0;
	}
	return thread_us();
}

BOOL shadow_predictive_expired(const ShadowPredictive* p, UINT64 start)
{
	if (!start || !p->active || p->creditUs <= 0)
		return TRUE;
	const UINT64 used = thread_us() - start;
	return used >= (UINT64)p->creditUs || used >= 1000U * p->effective;
}

void shadow_predictive_charge(ShadowPredictive* p, UINT64 start, UINT32 component)
{
	if (!start || component >= SHADOW_COST_COUNT)
		return;
	const UINT64 now = thread_us();
	if (now < start)
		return;
	const UINT64 elapsed = now - start;
	p->cpuUs += elapsed;
	p->costs[component] += elapsed;
	p->creditUs -= (INT64)elapsed;
}

void shadow_predictive_end(ShadowPredictive* p, UINT64 start)
{
	shadow_predictive_charge(p, start, SHADOW_COST_ANALYSIS);
}

typedef struct
{
	UINT32 rtt, queued, minRtt, deliveredKbps, flight, window;
	UINT64 bytes, loss;
	BOOL appLimited;
} Observation;

static Observation tcp_info_sample(int fd, const ShadowPredictiveInput* in)
{
	Observation s = { .bytes = in->tcpBytes };
	if (!in->udp || !in->udp->ready || !in->udp->gfx)
	{
		s.rtt = in->rtt;
		s.queued = in->queued;
	}
#ifdef __linux__
	struct tcp_info info = { 0 };
	socklen_t length = sizeof(info);
	if (fd >= 0 && !getsockopt(fd, IPPROTO_TCP, TCP_INFO, &info, &length))
	{
		s.loss = info.tcpi_total_retrans;
		s.rtt = (UINT32)((info.tcpi_rtt + 999ULL) / 1000);
		/* TCP_ULP appeared after delivery-rate support. Check the runtime
		 * kernel length as well, since libc and kernel versions may differ. */
#ifdef TCP_ULP
		if (length >= offsetof(struct tcp_info, tcpi_delivery_rate) + sizeof(UINT64))
		{
			s.queued = info.tcpi_notsent_bytes;
			s.bytes = info.tcpi_bytes_acked;
			s.minRtt = (UINT32)((info.tcpi_min_rtt + 999ULL) / 1000);
			s.appLimited = info.tcpi_delivery_rate_app_limited;
			s.deliveredKbps =
			    (UINT32)bound((double)info.tcpi_delivery_rate / 125, 0, SHADOW_MAX_KBPS);
		}
#endif
	}
#else
	(void)fd;
#endif
	return s;
}

/* A constant-velocity filter estimates round-trip delay (ms) and slope
 * (ms/s). Avoid feeding back the client's own decoding time as path delay. */
static void delay_sample(ShadowPredictiveLink* l, const Observation* s, UINT64 now, BOOL ewma)
{
	if (!s->rtt)
		return;
	const double dt = bound((double)(now - l->updated) / 1000, 0.01, 1);
	const BOOL gap = l->updated && now - l->updated > 3000;
	if (!l->updated || gap)
	{
		l->delay = s->rtt;
		l->baseMs = s->minRtt && s->minRtt < s->rtt ? s->minRtt : s->rtt;
		l->trend = l->p01 = 0;
		l->p00 = 64;
		l->p11 = 400;
		l->delayNoise = 16;
		if (gap)
		{
			l->rateVariance = 1;
			l->resets++;
		}
	}
	if (s->rtt < l->baseMs)
		l->baseMs = s->rtt;
	/* A sustained new minimum without a local queue can indicate rerouting.
	 * Do not keep interpreting a permanent propagation change as backlog. */
	if (!s->queued && s->rtt > l->baseMs + 60 && fabs(l->trend) < 15)
		l->shifts++;
	else
		l->shifts = 0;
	if (l->shifts >= 24)
	{
		l->baseMs = s->rtt;
		l->shifts = 0;
		l->rateVariance = 1;
		l->resets++;
	}
	l->updated = now;
	const double predicted = l->delay + dt * l->trend;
	l->residual = s->rtt - predicted;
	const double gate = 40 + 4 * sqrt(l->delayNoise + l->p00);
	if (fabs(l->residual) > gate && !s->queued)
	{
		if (++l->spikes == 1)
		{
			l->rejected++;
			return;
		}
		l->p00 += gate * gate;
	}
	l->spikes = 0;
	l->samples++;
	const double noise = bound(l->residual * l->residual, 1, 2500);
	l->delayNoise += 0.08 * (noise - l->delayNoise);
	l->jitter = sqrt(l->delayNoise);
	l->delayProcess = 100 * dt;
	const double a = l->p00 + dt * (2 * l->p01 + dt * l->p11) + l->delayProcess;
	const double b = l->p01 + dt * l->p11;
	const double c = l->p11 + 400 * dt;
	if (ewma)
	{
		l->gain = 0.25;
		l->trend = 0;
		l->delay += l->gain * l->residual;
		l->p00 = l->delayNoise;
		return;
	}
	l->gain = a / (a + l->delayNoise);
	const double slopeGain = b / (a + l->delayNoise);
	l->delay = bound(predicted + l->gain * l->residual, 1, 60000);
	l->trend = bound(l->trend + slopeGain * l->residual, -1000, 1000);
	l->p00 = (1 - l->gain) * a;
	l->p01 = (1 - l->gain) * b;
	l->p11 = c - slopeGain * b;
}

/* Filter ln(kbit/s), so a 2x change has the same weight on any link.
 * A sender-limited rate is a lower bound only, never evidence of a drop. */
static void rate_sample(ShadowPredictiveLink* l, double rate, BOOL limited, UINT64 now, BOOL ewma)
{
	if (rate <= 0 || (limited && rate <= l->bandwidthKbps))
		return;
	const double measurement = log(bound(rate, 1, SHADOW_MAX_KBPS));
	if (!l->rateSamples)
	{
		l->logRate = measurement;
		l->rateVariance = 0.25;
		l->rateNoise = 0.09;
	}
	l->rateResidual = measurement - l->logRate;
	l->rateProcess = 0.12 * bound((double)(now - l->rateUpdated) / 1000, 0.01, 2);
	l->rateUpdated = now;
	l->rateSamples++;
	const double error = l->rateResidual * l->rateResidual;
	l->rateNoise += 0.08 * (bound(error, 0.01, 1) - l->rateNoise);
	l->rateVariance += l->rateProcess;
	if (!limited && l->rateResidual < -0.6)
		l->rateVariance += 0.5;
	l->rateGain = ewma ? 0.25 : l->rateVariance / (l->rateVariance + l->rateNoise);
	l->logRate += l->rateGain * bound(l->rateResidual, -3, 0.7);
	l->rateVariance *= 1 - l->rateGain;
	l->bandwidthKbps = (UINT32)(exp(l->logRate) + 0.5);
}

/* RDP-UDP exposes bytes sent on the wire, not bytes acknowledged. Exclude
 * retransmissions and increases in outstanding packets using the server's
 * maximum datagram size, then cap the estimate at one send window per RTT.
 * Never add packets back on an ACK burst. This is deliberately conservative. */
static double udp_rate(const ShadowPredictiveLink* l, const Observation* obs, UINT64 bytes,
                       UINT64 elapsed)
{
	const double datagram = 1232.0;
	const UINT64 retries = obs->loss > l->lastLoss ? obs->loss - l->lastLoss : 0;
	const UINT32 outstanding = obs->flight > l->lastFlight ? obs->flight - l->lastFlight : 0;
	const double delivered = (double)bytes - datagram * ((double)retries + outstanding);
	if (delivered <= 0)
		return 0;
	const double rate = 8 * delivered / elapsed;
	if (obs->window && obs->rtt)
		return bound(rate, 0, 8 * datagram * obs->window / obs->rtt);
	return rate;
}

static void observe(ShadowPredictiveLink* l, const Observation* obs,
                    const ShadowPredictiveInput* in, BOOL tcp, BOOL ewma)
{
	/* UDP feedback is collected on the transport poll, which can be slower
	 * than the scheduler. Replaying a stale busy poll inflates observed rates. */
	const ShadowRelaySample* relay = shadow_relay_fresh(in->relay, in->now) ? in->relay : NULL;
	const UINT64 now = relay                         ? relay->updated
	                   : !tcp && in->transportSample ? in->transportSample
	                                                 : in->now;
	if ((!tcp || relay) && l->sampled && now <= l->lastTick)
		return;
	const UINT64 elapsed = now - l->lastTick;
	const UINT64 bytes = relay                                     ? relay->bytes
	                     : l->sampled && obs->bytes > l->lastBytes ? obs->bytes - l->lastBytes
	                                                               : 0;
	const BOOL loss = l->sampled && obs->loss > l->lastLoss;
	const BOOL busy = obs->queued > 0 || loss;
	l->queued = obs->queued;
	if (relay || !l->sampled || bytes || busy || !tcp)
	{
		/* Count a TCP_INFO delivery sample only when acknowledgements advance.
		 * A cached rate must not cause fresh observations on an idle session. */
		if (relay || !l->sampled || bytes)
			delay_sample(l, obs, now, ewma);
		if (relay)
		{
			/* Use the browser clock for delivery intervals. Sparse desktop
			 * updates are only a lower bound on available capacity. */
			if (bytes >= 4096 && (!relay->limited || bytes >= 32768 || l->rateSamples))
				rate_sample(l, shadow_relay_rate(relay), relay->limited, now, ewma);
		}
		else if (bytes && obs->deliveredKbps)
			rate_sample(l, obs->deliveredKbps, obs->appLimited, now, ewma);
		else if (elapsed && bytes >= 4096)
		{
			const double rate = tcp ? bytes * 8.0 / elapsed : udp_rate(l, obs, bytes, elapsed);
			rate_sample(l, rate, !busy, now, ewma);
		}
		l->lastLoss = obs->loss;
		l->lastFlight = obs->flight;
		l->lastTick = now;
		l->lastBytes = obs->bytes;
		l->sampled = TRUE;
	}
	if (!relay && tcp && in->measured > l->lastMeasure && now - in->measured < 5000)
	{
		rate_sample(l, in->estimate, TRUE, now, ewma);
		l->lastMeasure = in->measured;
	}
	const UINT32 limit = in->limit;
	const UINT32 rate = l->bandwidthKbps ? l->bandwidthKbps : limit;
	const double age = l->rateUpdated ? (double)(now - l->rateUpdated) / 1000 : 0;
	l->confidence = l->rateSamples ? 1.0 / (1 + sqrt(l->rateVariance) + age / 3) : 0;
	l->horizonMs = (UINT32)bound(l->delay, 100, 250);
	const double local = 8.0 * obs->queued / (rate ? rate : 1);
	const double queue = bound(l->delay - l->baseMs, 0, 60000);
	l->queueMs = (UINT32)bound(local + queue, 0, 60000);
	l->forecastMs = (UINT32)bound(local + queue + l->trend * l->horizonMs / 1000, 0, 60000);
	/* Queue bytes are always a hard signal. Require persistent excess delay
	 * in the absence of a queue to avoid reacting to ordinary cellular jitter. */
	l->pressure = local > 90 || (bytes && queue > 140)                  ? 2u
	              : loss || local > 25 || (bytes && l->forecastMs > 60) ? 1u
	                                                                    : 0u;
	const double headroom = l->pressure == 2 ? 0.6 : l->pressure ? 0.75 : 0.9;
	l->safeKbps = (UINT32)bound(rate * headroom * (0.85 + l->confidence * 0.15),
	                            limit < 500 ? limit : 500, limit);
	/* A passive delivery sample cannot reveal spare capacity if pacing
	 * always stays below it. Allow useful content to explore a little
	 * headroom on a draining link. Never put this allowance into the
	 * measured rate, and withdraw it on the first sign of pressure. */
	if (relay && relay->limited && l->rateSamples && !l->pressure && !obs->queued &&
	    !relay->decode && l->forecastMs < 35 && in->ack < relay->rtt + 80 &&
	    shadow_relay_rate(relay) * 2ULL >= rate)
		l->safeKbps = MAX(l->safeKbps, MIN(limit, rate + MAX(250u, rate / 4)));
}

static void policy(ShadowPredictive* p, const ShadowPredictiveInput* in)
{
	const UINT64 now = in->now;
	ShadowPredictiveLink* link = p->udpGfx ? &p->udp : &p->tcp;
	const UINT64 age = now - in->lastAck;
	const UINT32 rtt = (UINT32)link->delay;
	const BOOL late = in->inflight && in->lastAck && age > 3 * rtt + 200;
	const BOOL slow = in->inflight > 2 && in->ack > rtt + 120;
	UINT32 pressure = link->pressure;
	if (late || (in->inflight && in->depth && in->depth != UINT32_MAX &&
	             in->depth * 8ULL > link->safeKbps * 100ULL))
		pressure = 2;
	else if (slow && !pressure)
		pressure = 1;
	if (pressure > p->lastPressure)
		p->reductions++;
	if (pressure && pressure >= p->lastPressure)
		p->pressureUntil = now + 350;
	if (p->active && pressure < p->lastPressure && now < p->pressureUntil)
		pressure = p->lastPressure;
	p->lastPressure = pressure;
	const BOOL suspect = rtt >= 70 || pressure;
	if (suspect)
	{
		p->goodSince = 0;
		if (!p->badSince)
			p->badSince = now;
	}
	else
	{
		p->badSince = 0;
		if (!p->goodSince)
			p->goodSince = now;
	}

	UINT32 level = p->mode;
	if (p->mode == SHADOW_PREDICT_AUTO && in->manualQuality)
		level = SHADOW_PREDICT_OFF;
	else if (p->mode == SHADOW_PREDICT_AUTO)
	{
		/* Automatic intervention needs corroboration. Return to legacy
		 * scheduling after 3 s of sustained healthy feedback. */
		level = p->cpuOnly ? SHADOW_PREDICT_OFF : p->effective;
		/* A first repaint or a short Wi-Fi burst can briefly fill the
		 * send queue even though the path drains quickly. */
		const UINT64 confirm = rtt < 40 && in->rtt < 70 ? 500 : 100;
		if (!level && p->badSince && now - p->badSince >= confirm)
			level = SHADOW_PREDICT_LOW;
		if (level && p->goodSince && now - p->goodSince >= 3000)
			level = SHADOW_PREDICT_OFF;
		if (level)
		{
			const UINT32 target = pressure == 2                  ? SHADOW_PREDICT_HIGH
			                      : pressure || in->inflight > 1 ? SHADOW_PREDICT_MEDIUM
			                                                     : SHADOW_PREDICT_LOW;
			if (now - p->lastRaise >= 1000)
			{
				if (level < target)
					level++;
				else if (level > target)
					level--;
			}
		}
	}
	if (p->lastFrames != in->frames)
	{
		p->lastBusy = now;
		p->lastFrames = in->frames;
		if (in->encode * (UINT64)in->fps > 800)
			p->misses++;
		else
			p->misses = 0;
		if (p->misses >= 2)
		{
			p->misses = 0;
			if (p->effective > SHADOW_PREDICT_LOW && now >= p->cpuHeldUntil)
				p->backoffs++;
			p->cpuHeldUntil = now + 2000;
		}
	}
	/* A busy CPU on a fast LAN needs input priority, not a lower link
	 * estimate or a change to music buffering. Keep the two triggers separate. */
	p->cpuOnly = !level && in->cpuBusy && !in->manualQuality && p->mode == SHADOW_PREDICT_AUTO;
	if (p->cpuOnly || (level > SHADOW_PREDICT_LOW && now < p->cpuHeldUntil))
		level = SHADOW_PREDICT_LOW;
	effort(p, level, now);
	p->pressure = p->active ? pressure : 0;
	p->safeKbps = p->active && !p->cpuOnly ? link->safeKbps : in->limit;
	p->intervalMs = ((p->active || suspect) && (now - p->lastBusy < 1000 || in->inflight ||
	                                            link->queued || (!p->active && suspect)))
	                    ? 50
	                    : 250;
}

void shadow_predictive_tick(ShadowPredictive* p, int tcpFd, const ShadowPredictiveInput* in)
{
	if (p->mode == SHADOW_PREDICT_OFF ||
	    (in->now < p->nextTick &&
	     !(in->manualQuality && p->mode == SHADOW_PREDICT_AUTO && p->active)))
		return;
	const UINT64 start = thread_us();
	const FreeRDP_MultitransportStats* u = in->udp;
	const BOOL udpGfx = u && u->ready && u->gfx;
	if (p->udpGfx != udpGfx)
	{
		ShadowPredictiveLink* link = udpGfx ? &p->udp : &p->tcp;
		link->rateVariance = 1;
		link->resets++;
		p->udpGfx = udpGfx;
		p->badSince = p->goodSince = p->pressureUntil = 0;
	}
	/* A relay has one end-to-end delivery counter covering both channels.
	 * Attribute it only to the current graphics transport. Never combine
	 * host TCP_INFO observations and browser samples in the same model. */
	const BOOL relayed = shadow_relay_fresh(in->relay, in->now);
	ShadowPredictiveLink* active = udpGfx ? &p->udp : &p->tcp;
	if (active->relayed != relayed)
	{
		*active = (ShadowPredictiveLink){ .relayed = relayed, .resets = active->resets + 1 };
		p->badSince = p->goodSince = p->pressureUntil = 0;
	}
	if (relayed)
	{
		const ShadowRelaySample* r = in->relay;
		Observation path = { .rtt = r->rtt, .queued = r->queued };
		if (udpGfx)
		{
			path.loss = u->retransmits;
			path.flight = u->inFlight;
			path.queued = MAX(path.queued, u->queuedBytes);
		}
		observe(active, &path, in, !udpGfx, p->ewma);
	}
	else
	{
		const Observation tcp = tcp_info_sample(tcpFd, in);
		if (!p->tcp.relayed)
			observe(&p->tcp, &tcp, in, TRUE, p->ewma);
		if (u && u->ready && !p->udp.relayed)
		{
			const Observation udp = { .rtt = u->rttMs,
				                      .queued = u->queuedBytes,
				                      .bytes = u->sentBytes,
				                      .flight = u->inFlight,
				                      .window = u->cwnd,
				                      .loss = u->retransmits };
			observe(&p->udp, &udp, in, FALSE, p->ewma);
		}
	}
	policy(p, in);
	p->nextTick = in->now + p->intervalMs;
	shadow_predictive_charge(p, start, SHADOW_COST_FILTER);
}
