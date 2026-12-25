/* SPDX-License-Identifier: Apache-2.0 */
#include <freerdp/config.h>
#include <winpr/crt.h>
#include "../shadow_playback.h"
#include "../shadow_media.h"

#define CHECK(x)                                                                     \
	do                                                                               \
	{                                                                                \
		if (!(x))                                                                    \
		{                                                                            \
			fprintf(stderr, "Playback check failed on line %d: %s\n", __LINE__, #x); \
			return 1;                                                                \
		}                                                                            \
	} while (0)

int TestShadowPlayback(int argc, char** argv)
{
	(void)argc;
	(void)argv;
	ShadowPlaybackBudget b = { 0 };
	ShadowDeviceMetrics d = { 0 };
	UINT64 now = GetTickCount64();
	shadow_device_set(&d, SD_SPEAKER_ACTIVE, now);
	shadow_device_set(&d, SD_SPEAKER_BPS, 128000);
	shadow_playback_update(&b, &d, now, 0, 8000, 0, 0, FALSE, TRUE);
	CHECK(!b.protectedAudio && !b.graphics && !b.fps);
	/* Keyboard activity and a high frame pressure score alone cannot reduce
	 * audio quality. The post-key ramp reserves bandwidth exactly once. */
	for (UINT32 i = 0; i <= 2500; i += 50)
	{
		const UINT32 prior = b.graphics;
		shadow_playback_update(&b, &d, now + i, now, 8000, 2, 0, TRUE, TRUE);
		CHECK(b.graphics >= prior && b.graphics <= 7824);
		CHECK(!shadow_device_gauge(&d, SD_SPEAKER_PRESSURE));
	}
	CHECK(b.graphics == 7824);
	CHECK(shadow_device_counter(&d, SD_SPEAKER_RECOVERIES) == 1);
	CHECK(!b.recovering);
	now += 3000;
	ShadowSpeakerRate rate = { .formats = { 0, 1, 2 } };
	/* Feed the real pressure output into the rate selector. Emergency
	 * eligibility follows the 2 fps limit and the background pause, and
	 * must still complete the full 3 s dwell before switching. */
	for (UINT32 i = 0; i <= 11500; i += 50)
	{
		shadow_playback_update(&b, &d, now + i, 0, 2000, 2, 30000, TRUE, TRUE);
		CHECK(b.fps == (i < 3000 ? 15 : i < 4500 ? 10 : i < 6000 ? 5 : 2));
		CHECK(b.suspended == (i >= 7000));
		const UINT64 pressure = shadow_device_gauge(&d, SD_SPEAKER_PRESSURE);
		CHECK(pressure == (i >= 8000 ? 3 : 2));
		const UINT16 next = shadow_speaker_target(&rate, pressure, now + i);
		CHECK(next == (i < 3000 ? 0 : i < 11000 ? 1 : 2));
		if (next != rate.current)
		{
			rate.current = next;
			rate.lastDown = TRUE;
			rate.since = rate.changed = now + i;
			shadow_device_set(&d, SD_SPEAKER_BPS, next == 1 ? 64000 : 24000);
			shadow_device_set(&d, SD_SPEAKER_LIMITED, 1);
		}
	}
	now += 12000;
	shadow_playback_update(&b, &d, now + 200, 0, 8000, 0, 0, TRUE, TRUE);
	CHECK(!b.suspended && b.fps == 2 && !shadow_device_gauge(&d, SD_SPEAKER_PRESSURE));
	CHECK(shadow_speaker_target(&rate, 0, now + 200) == 2);
	CHECK(shadow_speaker_target(&rate, 0, now + 10999) == 2);
	CHECK(shadow_speaker_target(&rate, 0, now + 11000) == 1);
	now += 11000;
	shadow_device_set(&d, SD_SPEAKER_BPS, 64000);
	shadow_playback_update(&b, &d, now, 0, 8000, 0, 0, TRUE, TRUE);
	CHECK(b.fps == 2);
	shadow_device_set(&d, SD_SPEAKER_BPS, 128000);
	shadow_device_set(&d, SD_SPEAKER_LIMITED, 0);
	for (UINT32 i = 1; i <= 4; i++)
		shadow_playback_update(&b, &d, now + i * 500, 0, 8000, 0, 0, TRUE, TRUE);
	CHECK(!b.fps && !b.suspended);
	shadow_device_set(&d, SD_SPEAKER_SILENCE, 1);
	shadow_playback_update(&b, &d, now + 2500, 0, 8000, 2, 800000, TRUE, TRUE);
	CHECK(!b.protectedAudio && !b.graphics && !b.riskSince);
	CHECK(shadow_device_counter(&d, SD_SPEAKER_THROTTLE_MS) > 0);
	return 0;
}
