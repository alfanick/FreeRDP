/* SPDX-License-Identifier: Apache-2.0 */
/* Drive the production speaker selector and per-channel pressure policies
 * with a deterministic clock, without accessing real redirected devices. */
#undef NDEBUG
#include <assert.h>
#include <freerdp/config.h>
#include <winpr/sysinfo.h>
static UINT64 mockNow = 10000;
#undef GetTickCount64
#define GetTickCount64() mockNow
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
		assert(!shadow_camera_deadline(&devices, mockNow - 250, mockNow));
		assert(!shadow_device_gauge(&devices, SD_CAMERA_LIMITED));
		assert(shadow_camera_deadline(&devices, mockNow - 40, mockNow) ==
		       (p ? mockNow - 40 + intervals[p] : 0));
		assert(shadow_device_gauge(&devices, SD_CAMERA_LIMITED) == (p != 0));
		mockNow += 2000;
		assert(!shadow_device_gauge(&devices, SD_CAMERA_LIMITED));
		assert(!shadow_device_gauge(&devices, SD_DRIVE_LIMITED));
	}
	shadow_device_set(&devices, SD_PRESSURE, 0);
	assert(shadow_drive_chunk(&devices, 200000, 131072) == 131072);
	assert(!shadow_camera_deadline(&devices, mockNow, mockNow));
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
static BOOL canRetune;
static UINT changes;
static UINT16 current;

BOOL rdpsnd_server_set_bitrate(WINPR_ATTR_UNUSED RdpsndServerContext* context, UINT16 index)
{
	if (!canRetune)
		return FALSE;
	current = index;
	changes++;
	return TRUE;
}

static UINT select_format(RdpsndServerContext* context, UINT16 index)
{
	context->selected_client_format = UINT16_MAX;
	if (reject && index == 0)
		return ERROR_NOT_SUPPORTED;
	context->selected_client_format = index;
	return CHANNEL_RC_OK;
}

static void pressure(RdpsndServerContext* context, UINT64 level, UINT64 duration)
{
	ShadowPlayback* playback = context->data;
	ShadowDeviceMetrics* devices = &playback->client->encoder->perf.devices;
	shadow_device_set(devices, SD_SPEAKER_PRESSURE, level);
	assert(rdpsnd_adapt(context));
	mockNow += duration;
	assert(rdpsnd_adapt(context));
}

static void test_playback(void)
{
	rdpShadowEncoder encoder = { 0 };
	rdpShadowClient client = { .encoder = &encoder, .SoundQueue = MessageQueue_New(NULL) };
	assert(client.SoundQueue);
	ShadowDeviceMetrics* metrics = &encoder.perf.devices;
	ShadowPlayback playback = { .client = &client };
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
	assert(rdpsnd_rates(&context).formats[1] == 0);
	context.qualityMode = HIGH_QUALITY;
	assert(rdpsnd_rates(&context).formats[1] == UINT16_MAX);
	context.qualityMode = DYNAMIC_QUALITY;
	formats[0].nChannels = 1;
	assert(rdpsnd_rates(&context).formats[1] == UINT16_MAX);
	formats[0].nChannels = 2;
	formats[0].cbSize = 1;
	assert(rdpsnd_rates(&context).formats[1] == UINT16_MAX);
	formats[0].cbSize = 0;
	playback.rate = rdpsnd_rates(&context);
	pressure(&context, 2, 2999);
	assert(context.selected_client_format == 1);
	shadow_device_set(metrics, SD_SPEAKER_ACTIVE, mockNow);
	pressure(&context, 2, 1);
	assert(context.selected_client_format == 1);
	pressure(&context, 2, 2000);
	assert(context.selected_client_format == 0 && playback.rate.pauseOnly);
	assert(shadow_device_gauge(metrics, SD_SPEAKER_LIMITED));
	pressure(&context, 0, 11999);
	assert(context.selected_client_format == 0);
	pressure(&context, 0, 1);
	assert(context.selected_client_format == 1);
	assert(!shadow_device_gauge(metrics, SD_SPEAKER_LIMITED));
	reject = TRUE;
	pressure(&context, 2, 12000);
	assert(context.selected_client_format == 1 && playback.rate.formats[1] == UINT16_MAX);
	MessageQueue_Free(client.SoundQueue);
}

static void test_aac(UINT32 hz)
{
	rdpShadowEncoder encoder = { 0 };
	rdpShadowClient client = { .encoder = &encoder };
	ShadowDeviceMetrics* metrics = &encoder.perf.devices;
	ShadowPlayback playback = { .client = &client };
	AUDIO_FORMAT formats[] = { { WAVE_FORMAT_AAC_MS, 2, hz, 3000, 4, 16, 0, NULL },
		                       { WAVE_FORMAT_AAC_MS, 2, hz, 16000, 4, 16, 0, NULL },
		                       { WAVE_FORMAT_AAC_MS, 2, hz, 8000, 4, 16, 0, NULL } };
	AUDIO_FORMAT offered[] = { formats[1], formats[2], formats[0] };
	RdpsndServerContext context = { .clientVersion = 8,
		                            .qualityMode = DYNAMIC_QUALITY,
		                            .client_formats = formats,
		                            .num_client_formats = 3,
		                            .server_formats = offered,
		                            .num_server_formats = 3,
		                            .selected_client_format = 1,
		                            .data = &playback };
	context.num_server_formats = 2;
	assert(rdpsnd_rates(&context).formats[2] == UINT16_MAX);
	context.num_server_formats = 3;
	formats[0].nSamplesPerSec++;
	assert(rdpsnd_rates(&context).formats[2] == UINT16_MAX);
	formats[0].nSamplesPerSec--;
	context.clientVersion = 5;
	assert(rdpsnd_rates(&context).formats[2] == UINT16_MAX);
	context.clientVersion = 8;
	playback.rate = rdpsnd_rates(&context);
	canRetune = TRUE;
	changes = 0;
	shadow_device_set(metrics, SD_PRESSURE, 2);
	pressure(&context, 0, 4000);
	pressure(&context, 2, 2900);
	pressure(&context, 1, 9000);
	pressure(&context, 2, 2999);
	assert(!changes);
	shadow_device_set(metrics, SD_SPEAKER_ACTIVE, mockNow);
	pressure(&context, 2, 1);
	assert(changes == 1 && current == 2 && shadow_device_gauge(metrics, SD_SPEAKER_BPS) == 64000);
	pressure(&context, 3, 3000);
	assert(changes == 2 && !current && shadow_device_gauge(metrics, SD_SPEAKER_BPS) == 24000);
	pressure(&context, 2, 30000);
	pressure(&context, 0, 7999);
	assert(changes == 2);
	pressure(&context, 0, 1);
	assert(changes == 3 && current == 2);
	pressure(&context, 0, 8000);
	assert(changes == 4 && current == 1 && shadow_device_gauge(metrics, SD_SPEAKER_BPS) == 128000);
	assert(context.selected_client_format == 1);
	assert(shadow_device_counter(metrics, SD_SPEAKER_CHANGES) == 4);
	/* A 24-only alternative needs an emergency. Never assume 64 exists. */
	context.num_client_formats = 2;
	playback.rate = rdpsnd_rates(&context);
	pressure(&context, 2, 30000);
	assert(changes == 4);
	pressure(&context, 3, 3000);
	assert(changes == 5 && !current);
	pressure(&context, 0, 12000);
	assert(changes == 6 && current == 1);

	/* A skipped encode tick is normal for AAC. Skip the silence interval,
	 * then accept only the first confirmation, including across wraps. */
	mockNow = 3 * 65536 - 45;
	context.block_no = 255;
	rdpsnd_audio_sent(&context, 110);
	mockNow += 40;
	context.block_no = 0;
	rdpsnd_audio_sent(&context, 103);
	const UINT16 stamp = (UINT16)mockNow;
	mockNow += 70;
	assert(rdpsnd_confirm(&context, 0, stamp) == CHANNEL_RC_OK);
	mockNow += 1;
	assert(rdpsnd_confirm(&context, 0, (UINT16)(stamp + 20)) == CHANNEL_RC_OK);
	assert(shadow_device_gauge(metrics, SD_SPEAKER_CONFIRM_MS) == 70);
	assert(!shadow_device_counter(metrics, SD_SPEAKER_LATE));
	rdpsnd_audio_sent(&context, 100);
	assert(shadow_device_counter(metrics, SD_SPEAKER_LATE) == 1);
	mockNow += 5000;
	assert(rdpsnd_confirm(&context, 255, stamp) == CHANNEL_RC_OK);
	assert(shadow_device_gauge(metrics, SD_SPEAKER_CONFIRM_MS) == 70);
	shadow_device_set(metrics, SD_SPEAKER_RESUME_AT, mockNow);
	rdpsnd_audio_sent(&context, 100);
	assert(shadow_device_counter(metrics, SD_SPEAKER_LATE) == 1);
}

int main(void)
{
	test_bulk();
	test_mic();
	test_playback();
	test_aac(48000);
	test_aac(44100);
	return 0;
}
