/* SPDX-License-Identifier: Apache-2.0 */
#include <freerdp/config.h>
#include <stdio.h>
#include "../shadow_scheduler.h"
#include "../shadow_media.h"

#define CHECK(x)                                                                 \
	do                                                                           \
	{                                                                            \
		if (!(x))                                                                \
		{                                                                        \
			fprintf(stderr, "scheduler check failed at %d: %s\n", __LINE__, #x); \
			return 1;                                                            \
		}                                                                        \
	} while (0)

int TestShadowScheduler(int argc, char** argv)
{
	(void)argc;
	(void)argv;
	CHECK(shadow_scheduler_limit(16, 8, 0, 0, 16) == 0);
	CHECK(shadow_scheduler_limit(16, 8, 0, SS_BUSY, 16) == 8);
	CHECK(shadow_scheduler_limit(16, 8, 0, SS_CONTENDED, 16) == 7);
	CHECK(shadow_scheduler_limit(16, 8, 0, SS_SATURATED, 16) == 3);
	CHECK(shadow_scheduler_limit(16, 8, 1300, 0, 16) == 2);
	CHECK(shadow_scheduler_limit(0, 0, 0, 3, 16) == 0);
	CHECK(shadow_scheduler_limit(2, 2, 0, SS_SATURATED, 16) == 2);
	CHECK(shadow_scheduler_limit(1, 1, 500, 0, 16) == 1);
	CHECK(shadow_scheduler_limit(1, 1, 1000, 0, 1) == 1);
	CHECK(shadow_scheduler_limit(1, 1, 0, SS_SATURATED, 16) == 2);
	ShadowScheduler s = { 0 };
	/* PSI alone, a long encode, and an isolated scheduling delay are
	 * insufficient. No network measurement is an input to this policy. */
	s.hasPsi = TRUE;
	s.psiPpm = 900000;
	for (UINT64 i = 0; i < 5; i++)
		shadow_scheduler_policy(&s, 250 * i, 0, FALSE, TRUE, FALSE);
	CHECK(!s.pressure);
	shadow_scheduler_policy(&s, 1250, 35, FALSE, FALSE, FALSE);
	CHECK(!s.pressure);
	shadow_scheduler_policy(&s, 1500, 0, FALSE, FALSE, FALSE);
	CHECK(!s.pressure);
	shadow_scheduler_policy(&s, 1750, 150, FALSE, TRUE, FALSE);
	shadow_scheduler_policy(&s, 2000, 170, FALSE, TRUE, FALSE);
	CHECK(s.pressure == SS_CONTENDED && s.totals.actions[SS_RUNQUEUE] == 1);
	shadow_scheduler_policy(&s, 2250, 0, TRUE, TRUE, FALSE);
	shadow_scheduler_policy(&s, 2500, 0, TRUE, TRUE, FALSE);
	CHECK(s.pressure == SS_SATURATED && s.totals.actions[SS_QUOTA] == 1);
	for (UINT64 i = 2750; i < 5750; i += 250)
		shadow_scheduler_policy(&s, i, 0, FALSE, FALSE, FALSE);
	CHECK(s.pressure == SS_SATURATED);
	shadow_scheduler_policy(&s, 5750, 0, FALSE, FALSE, FALSE);
	CHECK(s.pressure == SS_CONTENDED && s.recovering);
	for (UINT64 i = 6000; i < 16000; i += 250)
		shadow_scheduler_policy(&s, i, 0, FALSE, FALSE, FALSE);
	CHECK(!s.pressure && s.totals.actions[SS_RECOVER] == 3);
	shadow_scheduler_policy(&s, 16000, 0, FALSE, FALSE, TRUE);
	CHECK(s.pressure == SS_CONTENDED && s.totals.actions[SS_STALL] == 1);
	shadow_scheduler_channel(&s, TRUE, 2000, 2007, 2031);
	CHECK(s.totals.lockUs[SS_PEER] == 7 && s.totals.drainUs[SS_PEER] == 24);
	shadow_scheduler_worker(&s, 32000);
	CHECK(s.totals.queueUs == 32 && s.totals.jobs == 1);
	ShadowDeviceMetrics d = { 0 };
	shadow_device_set(&d, SD_COMPUTE_PRESSURE, 2);
	CHECK(shadow_drive_chunk(&d, 65536, 65536) == 8192);
	CHECK(shadow_camera_deadline(&d, 100, 140) == 300);
	CHECK(!shadow_device_gauge(&d, SD_PRESSURE));
	return 0;
}
