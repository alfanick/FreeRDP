/* SPDX-License-Identifier: Apache-2.0 */
/* Drive the production speaker selector and per-channel pressure policies
 * with a deterministic clock, without accessing real redirected devices. */
#undef NDEBUG
#include <assert.h>
#include <freerdp/config.h>
#include <winpr/sysinfo.h>
static UINT64 now = 10000;
#undef GetTickCount64
#define GetTickCount64() now
#include "../shadow_rdpsnd.c"

static void test_bulk(void)
{
	ShadowDeviceMetrics devices = { 0 };
	const UINT32 sizes[] = { 131072, 16384, 8192 };
	const UINT64 intervals[] = { 0, 100, 200 };
	for (size_t p = 0; p < ARRAYSIZE(sizes); p++)
	{
		shadow_device_set(&devices, SD_PRESSURE, p);
		assert(shadow_drive_chunk(&devices, 1, 131072) == 1);
		assert(shadow_drive_chunk(&devices, 65536, 4096) == 4096);
		assert(!shadow_device_gauge(&devices, SD_DRIVE_LIMITED));
		size_t remaining = 1048587;
		while (remaining)
		{
			const UINT32 request = shadow_drive_chunk(&devices, remaining, 131072);
			assert(request && request == MIN(remaining, sizes[p]));
			remaining -= request;
		}
		assert(shadow_device_gauge(&devices, SD_DRIVE_LIMITED) == (p != 0));
		assert(!shadow_camera_deadline(&devices, now - 250, now));
		assert(!shadow_device_gauge(&devices, SD_CAMERA_LIMITED));
		assert(shadow_camera_deadline(&devices, now - 40, now) ==
		       (p ? now - 40 + intervals[p] : 0));
		assert(shadow_device_gauge(&devices, SD_CAMERA_LIMITED) == (p != 0));
		now += 2000;
		assert(!shadow_device_gauge(&devices, SD_CAMERA_LIMITED));
		assert(!shadow_device_gauge(&devices, SD_DRIVE_LIMITED));
	}
	shadow_device_set(&devices, SD_PRESSURE, 0);
	assert(shadow_drive_chunk(&devices, 200000, 131072) == 131072);
	assert(!shadow_camera_deadline(&devices, now, now));
}

static void test_mic(void)
{
	ShadowMicRate rate = { .normal = 5, .reduced = 2 };
	assert(shadow_mic_confirm(&rate, 5));
	assert(!shadow_mic_confirm(&rate, 2));
	assert(shadow_mic_request(&rate, 2, 1000) == UINT32_MAX);
	assert(shadow_mic_request(&rate, 1, 3999) == UINT32_MAX);
	assert(shadow_mic_request(&rate, 2, 4000) == UINT32_MAX);
	assert(shadow_mic_request(&rate, 2, 6999) == UINT32_MAX);
	assert(shadow_mic_request(&rate, 2, 7000) == 2);
	assert(!rate.limited && rate.pending);
	assert(shadow_mic_request(&rate, 2, 17000) == UINT32_MAX);
	assert(!shadow_mic_confirm(&rate, 7));
	assert(shadow_mic_confirm(&rate, 2) && rate.limited);
	assert(shadow_mic_request(&rate, 0, 18000) == UINT32_MAX);
	assert(shadow_mic_request(&rate, 0, 25999) == UINT32_MAX);
	assert(shadow_mic_request(&rate, 0, 26000) == 5);
	assert(shadow_mic_confirm(&rate, 5) && !rate.limited);
	rate.reduced = UINT32_MAX;
	assert(shadow_mic_request(&rate, 2, 32000) == UINT32_MAX);
	assert(shadow_mic_request(&rate, 2, 39000) == UINT32_MAX);
}

static BOOL reject;
static UINT select_format(RdpsndServerContext* context, UINT16 index)
{
	context->selected_client_format = UINT16_MAX;
	if (reject && index == 0)
		return ERROR_NOT_SUPPORTED;
	context->selected_client_format = index;
	return CHANNEL_RC_OK;
}

static void test_playback(void)
{
	rdpShadowEncoder encoder = { 0 };
	rdpShadowClient client = { .encoder = &encoder, .SoundQueue = MessageQueue_New(NULL) };
	assert(client.SoundQueue);
	ShadowDeviceMetrics* metrics = &encoder.perf.devices;
	ShadowPlayback playback = { .client = &client, .normal = 1 };
	AUDIO_FORMAT formats[] = { { WAVE_FORMAT_OPUS, 2, 48000, 6000, 1, 16, 0, NULL },
		                       { WAVE_FORMAT_OPUS, 2, 48000, 12000, 1, 16, 0, NULL } };
	RdpsndServerContext context = { .clientVersion = 8,
		                            .qualityMode = DYNAMIC_QUALITY,
		                            .client_formats = formats,
		                            .num_client_formats = 2,
		                            .server_formats = formats,
		                            .num_server_formats = 2,
		                            .selected_client_format = 1,
		                            .SelectFormat = select_format,
		                            .data = &playback };
	assert(rdpsnd_reduced_format(&context) == 0);
	context.qualityMode = HIGH_QUALITY;
	assert(rdpsnd_reduced_format(&context) == UINT16_MAX);
	context.qualityMode = DYNAMIC_QUALITY;
	formats[0].nChannels = 1;
	assert(rdpsnd_reduced_format(&context) == UINT16_MAX);
	formats[0].nChannels = 2;
	formats[0].cbSize = 1;
	assert(rdpsnd_reduced_format(&context) == UINT16_MAX);
	formats[0].cbSize = 0;
	playback.reduced = rdpsnd_reduced_format(&context);
	shadow_device_set(metrics, SD_PRESSURE, 2);
	assert(rdpsnd_adapt(&context));
	now += 3100;
	shadow_device_set(metrics, SD_SPEAKER_ACTIVE, now);
	assert(rdpsnd_adapt(&context) && context.selected_client_format == 1);
	now += 2000;
	assert(rdpsnd_adapt(&context) && context.selected_client_format == 0);
	assert(shadow_device_gauge(metrics, SD_SPEAKER_LIMITED));
	shadow_device_set(metrics, SD_PRESSURE, 0);
	assert(rdpsnd_adapt(&context) && context.selected_client_format == 0);
	now += 8000;
	assert(rdpsnd_adapt(&context) && context.selected_client_format == 1);
	assert(!shadow_device_gauge(metrics, SD_SPEAKER_LIMITED));
	shadow_device_set(metrics, SD_PRESSURE, 2);
	assert(rdpsnd_adapt(&context));
	now += 3100;
	reject = TRUE;
	assert(rdpsnd_adapt(&context) && context.selected_client_format == 1);
	assert(playback.reduced == UINT16_MAX);
	MessageQueue_Free(client.SoundQueue);
}

int main(void)
{
	test_bulk();
	test_mic();
	test_playback();
	return 0;
}
