// SPDX-License-Identifier: Apache-2.0
// One endpoint per worker. Opus stays encoded across the browser bridge.
#include "devices.h"
#include "audio.h"

#include <freerdp/client/cmdline.h>
#include <pthread.h>
#include <stdatomic.h>

enum
{
	SPEAKER_START = 1,
	SPEAKER_STOP,
	SPEAKER_PACKET,
	MIC_REQUEST,
	MIC_CANCEL,
	MIC_PACKET,
	MIC_STOP,
	MAX_OPUS_PACKET = 1275
};

static atomic_uint speaker;
static pthread_mutex_t micLock = PTHREAD_MUTEX_INITIALIZER;
static struct
{
	AudinReceive receive;
	void* user;
	AUDIO_FORMAT format;
	UINT32 serial, id, announced;
	BOOL stopped;
} mic;

static BOOL opus(const AUDIO_FORMAT* format, UINT16 channels)
{
	return format && format->wFormatTag == WAVE_FORMAT_OPUS && format->nChannels == channels &&
	       format->nSamplesPerSec == 48000 && format->cbSize == 0;
}

static BOOL speaker_supported(WINPR_ATTR_UNUSED rdpsndDevicePlugin* device,
                              const AUDIO_FORMAT* format)
{
	return opus(format, 2);
}

static BOOL speaker_open(rdpsndDevicePlugin* device, const AUDIO_FORMAT* format,
                         WINPR_ATTR_UNUSED UINT32 latency)
{
	return speaker_supported(device, format);
}

static UINT speaker_play(rdpsndDevicePlugin* device, const AUDIO_FORMAT* format, const BYTE* data,
                         size_t size)
{
	const UINT32 id = atomic_load(&speaker);
	if (id && data && size && size <= MAX_OPUS_PACKET && speaker_supported(device, format))
		(void)web_device_send(SPEAKER_PACKET, id, data, size);
	return 0; // The bridge adds no local playback delay.
}

static BOOL mic_supported(WINPR_ATTR_UNUSED IAudinDevice* device, const AUDIO_FORMAT* format)
{
	return opus(format, 1);
}

static UINT mic_format(IAudinDevice* device, const AUDIO_FORMAT* format, UINT32 frames)
{
	if (!mic_supported(device, format) || frames != 960)
		return ERROR_NOT_SUPPORTED;
	pthread_mutex_lock(&micLock);
	mic.format = *format;
	mic.format.data = NULL;
	pthread_mutex_unlock(&micLock);
	return CHANNEL_RC_OK;
}

// Formats discovers the PipeWire source. Only Open signifies a real consumer.
static UINT mic_open(WINPR_ATTR_UNUSED IAudinDevice* device, AudinReceive receive, void* user)
{
	pthread_mutex_lock(&micLock);
	if (!mic.stopped)
	{
		if (++mic.serial == 0)
			++mic.serial;
		mic.id = mic.serial;
		mic.receive = receive;
		mic.user = user;
	}
	pthread_mutex_unlock(&micLock);
	return CHANNEL_RC_OK;
}

static UINT mic_close(WINPR_ATTR_UNUSED IAudinDevice* device)
{
	pthread_mutex_lock(&micLock);
	mic.id = 0;
	mic.receive = NULL;
	mic.user = NULL;
	pthread_mutex_unlock(&micLock);
	return CHANNEL_RC_OK;
}

BOOL web_audio_load(rdpContext* ctx)
{
	static rdpsndDevicePlugin output = { .Open = speaker_open,
		                                 .FormatSupported = speaker_supported,
		                                 .PlayEx = speaker_play };
	static IAudinDevice input = { .Open = mic_open,
		                          .FormatSupported = mic_supported,
		                          .SetFormat = mic_format,
		                          .Close = mic_close,
		                          .Free = mic_close };
	// Both channel parsers accept a numeric format. Only rdpsnd understands names.
	const char* sound[] = { RDPSND_CHANNEL_NAME, "sys:web",   "format:0x704F",
		                    "rate:48000",        "channel:2", "quality:dynamic" };
	const char* capture[] = { AUDIN_CHANNEL_NAME, "sys:web", "format:0x704F", "rate:48000",
		                      "channel:1" };
	web_rdpsnd_bind(&output);
	web_audin_bind(&input);
	mic.stopped = FALSE;
	return freerdp_settings_set_bool(ctx->settings, FreeRDP_AudioPlayback, TRUE) &&
	       freerdp_settings_set_bool(ctx->settings, FreeRDP_AudioCapture, TRUE) &&
	       freerdp_client_add_dynamic_channel(ctx->settings, ARRAYSIZE(sound), sound) &&
	       freerdp_client_add_dynamic_channel(ctx->settings, ARRAYSIZE(capture), capture);
}

void web_audio_receive(BYTE op, UINT32 id, const BYTE* data, size_t size)
{
	if (!id)
		return;
	if (op == SPEAKER_START && !size)
		atomic_store(&speaker, id);
	else if (op == SPEAKER_STOP && !size)
		atomic_compare_exchange_strong(&speaker, &id, 0);
	else if (op == MIC_PACKET || op == MIC_STOP)
	{
		// AUDIN frees userData immediately after calling Close. Serialize
		// writes against Close, including when a consumer quickly reopens.
		pthread_mutex_lock(&micLock);
		if (mic.id == id && mic.receive)
		{
			if (op == MIC_STOP && !size)
				mic.id = 0;
			else if (op == MIC_PACKET && data && size && size <= MAX_OPUS_PACKET &&
			         mic.receive(&mic.format, data, size, mic.user) != CHANNEL_RC_OK)
				mic.id = 0;
		}
		pthread_mutex_unlock(&micLock);
	}
}

// Retry control messages on queue pressure. A replacement request can never
// overtake a cancel, even if the last reader left and returned in one tick.
void web_audio_tick(void)
{
	pthread_mutex_lock(&micLock);
	if (mic.announced && mic.announced != mic.id &&
	    web_device_send(MIC_CANCEL, mic.announced, NULL, 0))
		mic.announced = 0;
	if (!mic.announced && mic.id && web_device_send(MIC_REQUEST, mic.id, NULL, 0))
		mic.announced = mic.id;
	pthread_mutex_unlock(&micLock);
}

void web_audio_stop(void)
{
	atomic_store(&speaker, 0);
	pthread_mutex_lock(&micLock);
	mic.stopped = TRUE;
	mic.announced = 0;
	pthread_mutex_unlock(&micLock);
	mic_close(NULL);
}
