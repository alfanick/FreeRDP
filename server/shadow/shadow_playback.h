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
	UINT32 kbps, graphics, tileBytes, fps, burstMs;
	BOOL protectedAudio, recovering, suspended;
} ShadowPlaybackBudget;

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
	b->graphics = b->burstMs = 0;
	if (!protect)
		return;

	/* Reserve the larger of recent and nominal payload plus channel, TLS
	 * and packet overhead. Smooth the post-typing burst over two seconds. */
	const UINT32 reserve = MAX(bps / 1000, b->kbps) + 48;
	b->graphics = safe - MIN(reserve, safe - MIN(96u, safe));
	if (quiet < 2350)
	{
		const UINT32 ramp = quiet <= 350 ? 0 : (UINT32)quiet - 350;
		b->graphics = (UINT32)MAX(96ULL, (UINT64)b->graphics * (1000 + ramp) / 3000);
	}
	b->burstMs = b->suspended ? 4 : b->riskSince ? 12 : pressure ? 22 : 40;
}

#endif
