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
		CHECK(b.pace == 7824);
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
	/* An ACK returning after a stall changes graphics only. On a long,
	 * stable route the margin is smaller. Silence clears stale age. */
	shadow_device_set(&d, SD_SPEAKER_SILENCE, 0);
	shadow_device_set(&d, SD_SPEAKER_CONFIRM_AT, now + 3000);
	shadow_device_set(&d, SD_SPEAKER_CONFIRM_MS, 380);
	shadow_playback_update(&b, &d, now + 3010, 0, 8000, 0, 0, TRUE, TRUE);
	shadow_playback_feedback(&b, &d, now + 3010, 90);
	CHECK(b.graphics == 3912 && b.pace == 3912 && !b.riskSince && !b.fps);
	CHECK(shadow_device_gauge(&d, SD_SPEAKER_CONFIRM_AGE) == 10);
	shadow_playback_update(&b, &d, now + 4010, 0, 8000, 0, 0, TRUE, TRUE);
	shadow_playback_feedback(&b, &d, now + 4010, 90);
	CHECK(b.graphics == 5868 && shadow_device_gauge(&d, SD_SPEAKER_CONFIRM_AGE) == 1010);
	shadow_playback_update(&b, &d, now + 5010, 0, 8000, 0, 0, TRUE, TRUE);
	shadow_playback_feedback(&b, &d, now + 5010, 300);
	CHECK(b.graphics == 4694 && !shadow_device_gauge(&d, SD_SPEAKER_PRESSURE));
	shadow_device_set(&d, SD_SPEAKER_SILENCE, 1);
	shadow_playback_update(&b, &d, now + 5020, 0, 8000, 0, 0, TRUE, TRUE);
	CHECK(!shadow_device_gauge(&d, SD_SPEAKER_CONFIRM_AGE));
	/* The large-screen preview probes at most once per baseline RTT.
	 * No probe can spend the speaker reservation or continue on stale feedback. */
	shadow_device_set(&d, SD_SPEAKER_SILENCE, 0);
	now += 6000;
	shadow_device_set(&d, SD_SPEAKER_CONFIRM_AT, now);
	shadow_device_set(&d, SD_SPEAKER_CONFIRM_MS, 310);
	shadow_playback_update(&b, &d, now, 0, 800, 0, 0, TRUE, TRUE);
	shadow_playback_feedback(&b, &d, now, 300);
	b.preview = shadow_playback_preview(&b, &d, now, 300, 2000, 0);
	CHECK(b.preview == 624 + 65536 / 300);
	CHECK(shadow_playback_preview(&b, &d, now + 10, 300, 2000, 0) == b.preview);
	CHECK(shadow_playback_preview(&b, &d, now + 121, 300, 2000, 0) == b.pace);
	shadow_device_set(&d, SD_SPEAKER_CONFIRM_AT, now + 500);
	CHECK(shadow_playback_preview(&b, &d, now + 500, 300, 1000, 0) == 824);
	CHECK(shadow_playback_preview(&b, &d, now + 501, 300, 2000, 4096) == b.pace);
	shadow_device_set(&d, SD_SPEAKER_CONFIRM_MS, 410);
	CHECK(shadow_playback_preview(&b, &d, now + 502, 300, 2000, 0) == b.pace);
	return 0;
}
