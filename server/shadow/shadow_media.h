/* SPDX-License-Identifier: Apache-2.0 */
/* Decisions shared by the desktop backends. A peer publishes only an atomic
 * pressure value. Each channel owns the state of its in-flight requests. */
#ifndef FREERDP_SHADOW_MEDIA_H
#define FREERDP_SHADOW_MEDIA_H

#include "shadow_device_metrics.h"
#include <freerdp/codec/audio.h>

/* Exactly one drive request is outstanding. Shorten a bulk request before
 * issuing it, without touching its timeout, completion or error handling. */
static inline UINT32 shadow_drive_chunk(ShadowDeviceMetrics* devices, size_t bytes, UINT32 maximum)
{
	const UINT64 network = shadow_device_gauge(devices, SD_PRESSURE);
	const UINT64 cpu = shadow_device_gauge(devices, SD_COMPUTE_PRESSURE);
	const UINT64 pressure = MAX(network, cpu);
	const UINT32 limit = pressure >= 2 ? 8192u : pressure ? 16384u : maximum;
	const UINT32 full = (UINT32)MIN(bytes, maximum);
	if (full > limit)
		shadow_device_set(devices, SD_DRIVE_LIMITED, GetTickCount64());
	return MIN(full, limit);
}

/* Count transit and decode towards the frame period. A slow camera must
 * never incur an extra full interval after the response arrives. */
static inline UINT64 shadow_camera_deadline(ShadowDeviceMetrics* devices, UINT64 sent, UINT64 now)
{
	const UINT64 network = shadow_device_gauge(devices, SD_PRESSURE);
	const UINT64 cpu = shadow_device_gauge(devices, SD_COMPUTE_PRESSURE);
	const UINT64 pressure = MAX(network, cpu);
	const UINT64 interval = pressure >= 2 ? 200 : pressure ? 100 : 0;
	if (!interval || now - sent >= interval)
		return 0;
	shadow_device_set(devices, SD_CAMERA_LIMITED, now);
	return sent + interval;
}

typedef struct
{
	UINT64 since;
	BOOL congested;
} ShadowAudioPressure;

/* Never swap formats on every keystroke. Exhaust cheaper options first.
 * Wait for sustained heavy pressure to downshift and a longer recovery. */
static inline BOOL shadow_audio_reduce(ShadowAudioPressure* state, UINT64 pressure, BOOL reduced,
                                       UINT64 now)
{
	if (state->congested != (pressure >= 2))
	{
		state->congested = pressure >= 2;
		state->since = now;
	}
	if (state->congested == reduced || now - state->since < (reduced ? 8000U : 3000U))
		return reduced;
	return state->congested;
}

/* A change of codec, rate or channel count could restart local audio. Only
 * accept an exact bitrate variant in the negotiated client list. */
static inline BOOL shadow_audio_match(const AUDIO_FORMAT* format, const AUDIO_FORMAT* candidate,
                                      UINT32 bytes)
{
	return candidate->wFormatTag == format->wFormatTag &&
	       candidate->nSamplesPerSec == format->nSamplesPerSec &&
	       candidate->nChannels == format->nChannels &&
	       candidate->nBlockAlign == format->nBlockAlign &&
	       candidate->wBitsPerSample == format->wBitsPerSample && !candidate->cbSize &&
	       !format->cbSize && candidate->nAvgBytesPerSec == bytes;
}

static inline UINT32 shadow_audio_find(const AUDIO_FORMAT* format, const AUDIO_FORMAT* formats,
                                       UINT32 count, UINT32 bytes)
{
	for (UINT32 i = 0; i < count; i++)
		if (shadow_audio_match(format, &formats[i], bytes))
			return i;
	return UINT32_MAX;
}

/* Playback and AUDIN have separate policies. Tier 0 is the original
 * format, tier 1 the normal downshift, tier 2 emergency AAC. */
typedef struct
{
	UINT16 formats[3];
	UINT16 current;
	UINT16 candidate;
	UINT64 since;
	UINT64 changed;
	BOOL lastDown;
	BOOL pauseOnly;
} ShadowSpeakerRate;

static inline UINT16 shadow_speaker_target(ShadowSpeakerRate* rate, UINT64 pressure, UINT64 now)
{
	UINT16 target = rate->current;
	if (pressure >= 2)
	{
		if (pressure >= 3 && rate->formats[2] != UINT16_MAX)
			target = 2;
		else if (!rate->current && rate->formats[1] != UINT16_MAX)
			target = 1;
	}
	else if (!pressure && rate->current)
		target = (rate->current == 2 && rate->formats[1] != UINT16_MAX) ? 1 : 0;

	/* A hold interrupts both timers. Require a full dwell after each
	 * change and extra settling time before reversing direction. */
	if (target != rate->candidate)
	{
		rate->candidate = target;
		rate->since = now;
	}
	const BOOL down = target > rate->current;
	if (now - rate->since < (down ? 3000u : 8000u) ||
	    (rate->changed && rate->lastDown != down && now - rate->changed < 12000u))
		return rate->current;
	return target;
}

/* AUDIN format replies are asynchronous. Keep decoding the same stream,
 * never send a second request while one is pending, and never assume a
 * lower rate until the client explicitly acknowledges it. */
typedef struct
{
	ShadowAudioPressure pressure;
	UINT32 normal;
	UINT32 reduced;
	BOOL pending;
	BOOL limited;
	BOOL disabled;
} ShadowMicRate;

static inline UINT32 shadow_mic_request(ShadowMicRate* rate, UINT64 pressure, UINT64 now)
{
	if (rate->pending || rate->disabled || rate->reduced == UINT32_MAX)
		return UINT32_MAX;
	const BOOL desired = shadow_audio_reduce(&rate->pressure, pressure, rate->limited, now);
	if (desired == rate->limited)
		return UINT32_MAX;
	rate->pending = TRUE;
	return desired ? rate->reduced : rate->normal;
}

static inline BOOL shadow_mic_confirm(ShadowMicRate* rate, UINT32 format)
{
	if (format == (rate->limited ? rate->reduced : rate->normal))
		return TRUE;
	if (!rate->pending || format != (rate->limited ? rate->normal : rate->reduced))
		return FALSE;
	rate->pending = FALSE;
	rate->limited = !rate->limited;
	return TRUE;
}
#endif
