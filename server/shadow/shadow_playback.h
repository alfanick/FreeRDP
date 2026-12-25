/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_PLAYBACK_H
#define FREERDP_SHADOW_PLAYBACK_H

#include <freerdp/types.h>
#include "shadow_device_metrics.h"

/* Owned by the peer. The capture and sound threads only publish measurements.
 * Delays are in ms, rates in decimal kbit/s unless explicitly marked. */
typedef struct
{
	UINT64 tick, sampled, bytes, lastKey, riskSince, riskUntil, rescueUntil, nextRaise;
	UINT64 slowUntil, probeAt;
	UINT32 kbps, graphics, pace, available, fps, preview;
	BOOL protectedAudio, recovering, suspended;
} ShadowPlaybackBudget;

/* During a large FIRST pass, a very low initial rate can otherwise persist
 * for several seconds. Probe by at most 8 KiB per RTT while blocks are
 * being confirmed promptly. Stop on missing feedback or a growing queue. */
static inline UINT32 shadow_playback_preview(ShadowPlaybackBudget* b, ShadowDeviceMetrics* d,
                                             UINT64 now, UINT32 base, UINT32 limit, UINT32 queued)
{
	const UINT64 at = shadow_device_gauge(d, SD_SPEAKER_CONFIRM_AT);
	if (!b->pace || !base || !at || now < at || now - at > 120 || queued ||
	    at < shadow_device_gauge(d, SD_SPEAKER_RESUME_AT) || b->riskSince ||
	    shadow_device_gauge(d, SD_SPEAKER_CONFIRM_MS) > base + 45ULL)
	{
		b->probeAt = now + base;
		return b->pace;
	}
	const UINT32 reserve = MAX(b->kbps, (UINT32)shadow_device_gauge(d, SD_SPEAKER_BPS) / 1000) + 48;
	const UINT32 cap = MIN(1600u, limit - MIN(limit, reserve));
	const UINT32 step = now >= b->probeAt ? 65536u / MAX(100u, base) : 0;
	if (step)
		b->probeAt = now + MAX(100u, base);
	return MAX(b->pace, MIN(cap, MAX(b->available, b->preview) + step));
}

/* Keep a margin for ACK compression on long paths, where a rate sample
 * can cover only the fast part of a delivery burst. A backlog at the
 * client can be invisible to the sender's queue. Use recent confirmations
 * to ease graphics off, never to change the sound format on their own. */
static inline void shadow_playback_feedback(ShadowPlaybackBudget* b, ShadowDeviceMetrics* d,
                                            UINT64 now, UINT32 baseMs)
{
	if (!b->graphics || !baseMs)
	{
		b->slowUntil = 0;
		return;
	}
	const UINT64 at = shadow_device_gauge(d, SD_SPEAKER_CONFIRM_AT);
	const UINT64 resume = shadow_device_gauge(d, SD_SPEAKER_RESUME_AT);
	if (at && at >= resume && now >= at && now - at < 500 &&
	    shadow_device_gauge(d, SD_SPEAKER_CONFIRM_MS) > baseMs + 90ULL)
		b->slowUntil = now + 1500;

	const UINT32 margin = (MIN(300u, MAX(180u, baseMs)) - 180) / 3;
	const UINT32 reduce = now >= b->slowUntil ? 0 : (UINT32)MIN(50ULL, (b->slowUntil - now) / 20);
	b->graphics = MAX(96u, b->graphics * (100 - MAX(margin, reduce)) / 100);
	b->pace = MAX(96u, b->pace * (100 - MAX(margin, reduce)) / 100);
}

static inline void shadow_playback_update(ShadowPlaybackBudget* b, ShadowDeviceMetrics* d,
                                          UINT64 now, UINT64 key, UINT32 safe, UINT32 pressure,
                                          UINT32 queued, BOOL active, BOOL video)
{
	const UINT64 elapsed = b->tick && now >= b->tick ? MIN(now - b->tick, 1000ULL) : 0;
	b->tick = now;
	if (b->protectedAudio)
		shadow_device_add(d, SD_SPEAKER_PROTECTED_MS, elapsed);
	if (b->fps && video)
		shadow_device_add(d, SD_SPEAKER_THROTTLE_MS, elapsed);

	const UINT64 bytes = shadow_device_counter(d, SD_SPEAKER_BYTES);
	const UINT64 frames = shadow_device_gauge(d, SD_SPEAKER_QUEUE_FRAMES);
	const BOOL flowing = frames || (shadow_device_gauge(d, SD_SPEAKER_ACTIVE) &&
	                                !shadow_device_gauge(d, SD_SPEAKER_SILENCE));
	if (!b->sampled || !flowing || now - b->sampled >= 500)
	{
		b->kbps = flowing && b->sampled && now > b->sampled
		              ? (UINT32)MIN(10000ULL, 8 * (bytes - b->bytes) / (now - b->sampled))
		              : 0;
		b->bytes = bytes;
		b->sampled = now;
	}

	const BOOL protect = active && flowing && safe;
	shadow_device_set(d, SD_SPEAKER_PREROLL, active);
	const UINT64 gapAt = shadow_device_gauge(d, SD_SPEAKER_GAP_AT);
	const BOOL gap = gapAt && now - gapAt < 500 && shadow_device_gauge(d, SD_SPEAKER_GAP_MS) >= 30;
	const UINT64 backlog = queued * 8ULL / MAX(1u, safe);
	const UINT64 resume = shadow_device_gauge(d, SD_SPEAKER_RESUME_AT);
	const UINT64 last = shadow_device_gauge(d, SD_SPEAKER_CONFIRM_AT);
	/* A stalled client contributes no new histogram observations. Expose
	 * age only while playing and after a reply in this active period. */
	shadow_device_set(d, SD_SPEAKER_CONFIRM_AGE,
	                  flowing && last && last >= resume && now >= last ? now - last : 0);
	const BOOL starving = (frames >= 48 * 60 && now - resume >= 150) || gap || backlog >= 100;
	/* A high RTT, a key press or a graphics ACK alone cannot justify a
	 * bitrate change. Only act on persistent local delivery pressure. */
	if (protect && (starving || (pressure >= 2 && backlog >= 35)))
	{
		if (!b->riskSince)
			b->riskSince = now;
		b->riskUntil = now + 600;
	}
	if (!protect || now >= b->riskUntil)
		b->riskSince = b->riskUntil = 0;
	const UINT64 risk = b->riskSince ? now - b->riskSince : 0;
	const UINT32 bps = (UINT32)shadow_device_gauge(d, SD_SPEAKER_BPS);
	if (protect && risk >= 8000 && starving)
		b->rescueUntil = now + 600;
	if (!protect || !b->riskSince)
		b->rescueUntil = 0;

	/* Video gives way, in stages, before emergency AAC. Keep cursor,
	 * interactive echoes and scroll copies eligible throughout. */
	const UINT32 fps = !b->riskSince ? 0
	                   : risk < 3000 ? 15
	                   : risk < 4500 ? 10
	                   : risk < 6000 ? 5
	                                 : 2;
	if (!protect)
		b->fps = 0;
	else if (fps && (!b->fps || fps <= b->fps))
	{
		b->fps = fps;
		b->nextRaise = now + 500;
	}
	else if (b->fps && !b->riskSince && now >= b->nextRaise &&
	         !shadow_device_gauge(d, SD_SPEAKER_LIMITED))
	{
		b->fps = b->fps == 2 ? 5 : b->fps == 5 ? 10 : b->fps == 10 ? 15 : 0;
		b->nextRaise = now + 500;
	}
	b->suspended = protect && risk >= 7000;
	const UINT32 tier = now < b->rescueUntil       ? 3
	                    : b->riskSince             ? 2
	                    : protect && backlog >= 20 ? 1
	                                               : 0;
	shadow_device_set(d, SD_SPEAKER_PRESSURE, tier);

	const UINT64 quiet = key && now >= key ? now - key : UINT64_MAX;
	b->recovering = protect && quiet >= 350 && quiet < 2350;
	if (b->recovering && key != b->lastKey)
	{
		b->lastKey = key;
		shadow_device_add(d, SD_SPEAKER_RECOVERIES, 1);
	}
	b->protectedAudio = protect;
	shadow_device_set(d, SD_SPEAKER_PROTECTED, protect);
	shadow_device_set(d, SD_SPEAKER_RECOVERY, b->recovering);
	b->graphics = b->pace = b->available = 0;
	if (!protect)
		return;

	/* Reserve the larger of recent and nominal payload plus channel, TLS
	 * and packet overhead. Smooth the post-typing burst over two seconds. */
	const UINT32 reserve = MAX(bps / 1000, b->kbps) + 48;
	b->graphics = safe - MIN(reserve, safe - MIN(96u, safe));
	/* Limit how much background work starts after a key, but let an
	 * admitted frame finish at the available wire rate. Applying the
	 * same ramp twice leaves the next echo behind a partially sent frame. */
	b->available = b->pace = b->graphics;
	if (quiet < 2350)
	{
		const UINT32 ramp = quiet <= 350 ? 0 : (UINT32)quiet - 350;
		b->graphics = (UINT32)MAX(96ULL, (UINT64)b->graphics * (1000 + ramp) / 3000);
	}
}

#endif
