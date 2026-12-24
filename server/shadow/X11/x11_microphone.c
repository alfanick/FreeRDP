/* SPDX-License-Identifier: Apache-2.0 */
/* Publish client AUDIN samples on a per-session PipeWire virtual source. */
#include <freerdp/config.h>
#ifdef WITH_SHADOW_MICROPHONE
#include "x11_microphone.h"

#include <stdlib.h>
#include <string.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <freerdp/log.h>
#include <freerdp/codec/audio.h>

#define TAG SERVER_TAG("shadow.x11.microphone")

/* Prefer mono speech. No compressed client samples reach the PCM buffer. */
static const AUDIO_FORMAT offered[] = { { WAVE_FORMAT_PCM, 1, 16000, 32000, 2, 16, 0, nullptr },
	                                    { WAVE_FORMAT_PCM, 1, 48000, 96000, 2, 16, 0, nullptr },
	                                    { WAVE_FORMAT_PCM, 1, 44100, 88200, 2, 16, 0, nullptr },
	                                    { WAVE_FORMAT_PCM, 2, 44100, 176400, 4, 16, 0, nullptr },
	                                    { WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0, nullptr } };

typedef struct
{
	rdpShadowClient* client;
	const AUDIO_FORMAT* format;
	UINT32 index;
	struct pw_thread_loop* loop;
	struct pw_stream* stream;
	BOOL initialized;
	BOOL running;
	size_t queued;
	BYTE samples[48000 * 4 / 5]; /* At most 200 ms at the highest supported rate. */
} ShadowMicrophone;

/* The non-RT callback runs under the thread loop lock. Always provide the
 * requested number of frames, padding with silence on network underruns. */
static void microphone_process(void* userdata)
{
	ShadowMicrophone* mic = userdata;
	struct pw_buffer* buffer = pw_stream_dequeue_buffer(mic->stream);
	if (!buffer)
		return;
	struct spa_buffer* b = buffer->buffer;
	struct spa_data* plane = b->n_datas ? &b->datas[0] : nullptr;
	buffer->size = 0;
	if (plane && plane->data && plane->chunk)
	{
		const uint32_t stride = mic->format->nBlockAlign;
		uint32_t frames = plane->maxsize / stride;
#if PW_CHECK_VERSION(0, 3, 49)
		if (buffer->requested && buffer->requested < frames)
			frames = (uint32_t)buffer->requested;
#endif
		const uint32_t bytes = frames * stride;
		const size_t count = MIN(mic->queued, bytes);
		memcpy(plane->data, mic->samples, count);
		memset((BYTE*)plane->data + count, 0, bytes - count);
		mic->queued -= count;
		memmove(mic->samples, mic->samples + count, mic->queued);
		*plane->chunk = (struct spa_chunk){ .size = bytes, .stride = (int32_t)stride };
		buffer->size = frames;
	}
	pw_stream_queue_buffer(mic->stream, buffer);
}

static const struct pw_stream_events events = { .version = PW_VERSION_STREAM_EVENTS,
	                                            .process = microphone_process };

static BOOL microphone_start(ShadowMicrophone* mic)
{
	pw_init(nullptr, nullptr);
	mic->initialized = TRUE;
	mic->loop = pw_thread_loop_new("rdp-mic", nullptr);
	if (!mic->loop)
		return FALSE;
	struct pw_properties* props = pw_properties_new(
	    PW_KEY_MEDIA_CLASS, "Audio/Source", PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_ROLE,
	    "Communication", PW_KEY_NODE_NAME, "freerdp.microphone", PW_KEY_NODE_DESCRIPTION,
	    "FreeRDP Microphone", PW_KEY_NODE_VIRTUAL, "true", PW_KEY_PRIORITY_SESSION, "1", nullptr);
	if (!props)
		return FALSE;
	mic->stream = pw_stream_new_simple(pw_thread_loop_get_loop(mic->loop), "FreeRDP Microphone",
	                                   props, &events, mic);
	if (!mic->stream)
		return FALSE;

	uint8_t memory[512];
	struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(memory, sizeof(memory));
	const struct spa_audio_info_raw info = {
		.format = SPA_AUDIO_FORMAT_S16_LE,
		.rate = mic->format->nSamplesPerSec,
		.channels = mic->format->nChannels,
		.position = { mic->format->nChannels == 1 ? SPA_AUDIO_CHANNEL_MONO : SPA_AUDIO_CHANNEL_FL,
		              SPA_AUDIO_CHANNEL_FR }
	};
	const struct spa_pod* param = spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info);
	if (!param ||
	    pw_stream_connect(mic->stream, PW_DIRECTION_OUTPUT, PW_ID_ANY, PW_STREAM_FLAG_MAP_BUFFERS,
	                      &param, 1) < 0 ||
	    pw_thread_loop_start(mic->loop) < 0)
		return FALSE;
	mic->running = TRUE;
	return TRUE;
}

static UINT microphone_data(audin_server_context* context, const SNDIN_DATA* pdu)
{
	ShadowMicrophone* mic = context->userdata;
	const rdpShadowClient* client = mic->client;
	if (!client->activated || client->inLobby || !client->mayView || !client->mayInteract)
		return CHANNEL_RC_OK;
	if (!mic->format)
		return ERROR_INVALID_STATE;
	size_t size = Stream_GetRemainingLength(pdu->Data);
	if (!size)
		return CHANNEL_RC_OK;
	if (size % mic->format->nBlockAlign)
		return ERROR_INVALID_DATA;
	if (!mic->initialized && !microphone_start(mic))
		WLog_WARN(TAG, "Could not create PipeWire microphone");
	if (!mic->running)
		return CHANNEL_RC_OK;

	pw_thread_loop_lock(mic->loop);
	if (pw_stream_get_state(mic->stream, nullptr) == PW_STREAM_STATE_STREAMING)
	{
		const size_t capacity = mic->format->nAvgBytesPerSec / 5;
		const size_t count = MIN(size, capacity);
		const size_t keep = MIN(mic->queued, capacity - count);
		memmove(mic->samples, mic->samples + mic->queued - keep, keep);
		memcpy(mic->samples + keep, Stream_Pointer(pdu->Data) + (size - count), count);
		mic->queued = keep + count;
	}
	else
		mic->queued = 0;
	pw_thread_loop_unlock(mic->loop);
	return CHANNEL_RC_OK;
}

static UINT microphone_formats(audin_server_context* context, const SNDIN_FORMATS* pdu)
{
	ShadowMicrophone* mic = context->userdata;
	if (mic->format)
		return ERROR_INVALID_STATE;
	/* The Open PDU indexes the client's list, which may omit or reorder formats. */
	for (size_t i = 0; i < ARRAYSIZE(offered); i++)
	{
		const AUDIO_FORMAT* format = &offered[i];
		for (UINT32 j = 0; j < pdu->NumFormats; j++)
		{
			const AUDIO_FORMAT* f = &pdu->SoundFormats[j];
			if (f->wFormatTag != WAVE_FORMAT_PCM || f->wBitsPerSample != 16 ||
			    f->nSamplesPerSec != format->nSamplesPerSec || f->nChannels != format->nChannels ||
			    f->nBlockAlign != format->nBlockAlign || f->cbSize)
				continue;
			mic->format = format;
			mic->index = j;
			const SNDIN_OPEN request = { .initialFormat = j,
				                         .captureFormat = *format,
				                         .FramesPerPacket = format->nSamplesPerSec / 50 };
			return context->SendOpen(context, &request);
		}
	}
	return ERROR_NOT_SUPPORTED;
}

static UINT microphone_change(audin_server_context* context, const SNDIN_FORMATCHANGE* pdu)
{
	const ShadowMicrophone* mic = context->userdata;
	return mic->format && pdu->NewFormat == mic->index ? CHANNEL_RC_OK : ERROR_INVALID_DATA;
}

void x11_microphone_init(rdpShadowClient* client)
{
	const char* enabled = getenv("FREERDP_SHADOW_MICROPHONE");
	if (!enabled || strcmp(enabled, "1") || !client->server->authentication || !client->mayView ||
	    !client->mayInteract || client->audin)
		return;
	audin_server_context* context = audin_server_context_new(client->vcm);
	if (!context)
		return;
	if (!audin_server_set_formats(context, ARRAYSIZE(offered), offered))
		goto fail;
	ShadowMicrophone* mic = calloc(1, sizeof(*mic));
	if (!mic)
		goto fail;
	mic->client = client;
	context->userdata = mic;
	context->ReceiveFormats = microphone_formats;
	context->ReceiveFormatChange = microphone_change;
	context->Data = microphone_data;
	client->audin = context;
	return;
fail:
	audin_server_context_free(context);
}

void x11_microphone_uninit(rdpShadowClient* client)
{
	if (!client->audin || client->audin->Data != microphone_data)
		return;
	ShadowMicrophone* mic = client->audin->userdata;
	/* Join the AUDIN thread before releasing the source or its sample buffer. */
	audin_server_context_free(client->audin);
	client->audin = nullptr;
	if (mic->running)
		pw_thread_loop_stop(mic->loop);
	if (mic->stream)
		pw_stream_destroy(mic->stream);
	if (mic->loop)
		pw_thread_loop_destroy(mic->loop);
	if (mic->initialized)
		pw_deinit();
	free(mic);
}
#endif
