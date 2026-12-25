/* SPDX-License-Identifier: Apache-2.0 */
/* Publish client AUDIN samples on a per-session PipeWire virtual source. */
#include <freerdp/config.h>
#ifdef WITH_SHADOW_MICROPHONE
#include "x11_microphone.h"
#include "../shadow_encoder.h"
#include "../shadow_media.h"

#include <stdlib.h>
#include <string.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <winpr/synch.h>
#include <winpr/thread.h>
#include <freerdp/log.h>
#include <freerdp/codec/audio.h>
#include <freerdp/codec/dsp.h>

#define TAG SERVER_TAG("shadow.x11.microphone")

/* One compressed packet, with the zero padding required by FFmpeg readers. */
#define MAX_COMPRESSED_PACKET 16384U
#define PACKET_PADDING 64U

/* Prefer mono speech. Every compressed mode also has a matching PCM fallback. */
static const AUDIO_FORMAT offered[] = { { WAVE_FORMAT_OPUS, 1, 48000, 4000, 1, 16, 0, nullptr },
	                                    { WAVE_FORMAT_AAC_MS, 1, 48000, 8000, 2, 16, 0, nullptr },
	                                    { WAVE_FORMAT_AAC_MS, 2, 48000, 16000, 4, 16, 0, nullptr },
	                                    { WAVE_FORMAT_AAC_MS, 2, 44100, 12000, 4, 16, 0, nullptr },
	                                    { WAVE_FORMAT_PCM, 1, 16000, 32000, 2, 16, 0, nullptr },
	                                    { WAVE_FORMAT_PCM, 1, 48000, 96000, 2, 16, 0, nullptr },
	                                    { WAVE_FORMAT_PCM, 1, 44100, 88200, 2, 16, 0, nullptr },
	                                    { WAVE_FORMAT_PCM, 2, 44100, 176400, 4, 16, 0, nullptr },
	                                    { WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0, nullptr },
	                                    { WAVE_FORMAT_OPUS, 1, 48000, 2000, 1, 16, 0, nullptr },
	                                    { WAVE_FORMAT_AAC_MS, 1, 48000, 4000, 2, 16, 0, nullptr },
	                                    { WAVE_FORMAT_AAC_MS, 2, 48000, 8000, 4, 16, 0, nullptr },
	                                    { WAVE_FORMAT_AAC_MS, 2, 44100, 6000, 4, 16, 0, nullptr } };

typedef struct
{
	rdpShadowClient* client;
	psAudinServerChannelOpen openChannel;
	HANDLE worker;
	HANDLE stop;
	HANDLE changed;
	HANDLE negotiated;
	const AUDIO_FORMAT* format; /* Negotiated AUDIN wire format. */
	AUDIO_FORMAT pcm;           /* Immutable PipeWire format once the virtual source exists. */
	BOOL pcmOnly;
	UINT32 decodeFailures;
	FREERDP_DSP_CONTEXT* decoder;
	wStream* decoded;
	BYTE packet[MAX_COMPRESSED_PACKET + PACKET_PADDING];
	ShadowMicRate rate; /* Only the AUDIN callback thread accesses this. */
	struct pw_thread_loop* loop;
	struct pw_stream* stream;
	BOOL capturing;
	BOOL mustClose; /* Protected by the PipeWire loop lock. */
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
		const uint32_t stride = mic->pcm.nBlockAlign;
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

/* Never join the AUDIN thread under the PipeWire loop lock. It may be
 * waiting for that same lock to deliver the final packet. */
static void microphone_state(void* userdata, enum pw_stream_state old, enum pw_stream_state state,
                             WINPR_ATTR_UNUSED const char* error)
{
	ShadowMicrophone* mic = userdata;
	if (state != PW_STREAM_STATE_STREAMING)
		mic->queued = 0;
	/* Preserve the last-reader departure even if another reader appears
	 * before the worker can process the notification. */
	if (old == PW_STREAM_STATE_STREAMING)
		mic->mustClose = TRUE;
	if (old == PW_STREAM_STATE_STREAMING || state == PW_STREAM_STATE_STREAMING)
		(void)SetEvent(mic->changed);
}

static const struct pw_stream_events events = { .version = PW_VERSION_STREAM_EVENTS,
	                                            .state_changed = microphone_state,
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
		.rate = mic->pcm.nSamplesPerSec,
		.channels = mic->pcm.nChannels,
		.position = { mic->pcm.nChannels == 1 ? SPA_AUDIO_CHANNEL_MONO : SPA_AUDIO_CHANNEL_FL,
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

/* The worker closes and rejoins the DVC. Never join this AUDIN callback's
 * thread from itself, or while holding the PipeWire lock. */
static void microphone_retry_pcm(ShadowMicrophone* mic)
{
	if (mic->pcmOnly || mic->format->wFormatTag == WAVE_FORMAT_PCM)
		return;
	WLog_WARN(TAG, "Compressed microphone unavailable, switching to PCM");
	mic->pcmOnly = TRUE;
	pw_thread_loop_lock(mic->loop);
	mic->mustClose = TRUE;
	mic->queued = 0;
	pw_thread_loop_unlock(mic->loop);
	(void)SetEvent(mic->changed);
}

static UINT microphone_open_reply(audin_server_context* context, const SNDIN_OPEN_REPLY* reply)
{
	ShadowMicrophone* mic = context->userdata;
	/* An unspecified refusal can be a privacy decision. Retry only if the
	 * client specifically reports an unsupported format. */
	if (mic->capturing && reply->Result == ERROR_NOT_SUPPORTED)
		microphone_retry_pcm(mic);
	else if (reply->Result)
		WLog_WARN(TAG, "Client declined microphone capture (%" PRIu32 ")", reply->Result);
	return CHANNEL_RC_OK;
}

static UINT microphone_data(audin_server_context* context, const SNDIN_DATA* pdu)
{
	ShadowMicrophone* mic = context->userdata;
	const rdpShadowClient* client = mic->client;
	if (!client->activated || client->inLobby || !client->mayView || !client->mayInteract)
		return CHANNEL_RC_OK;
	if (!mic->capturing)
		return CHANNEL_RC_OK;
	size_t size = Stream_GetRemainingLength(pdu->Data);
	if (!size)
		return CHANNEL_RC_OK;
	const BYTE* data = Stream_Pointer(pdu->Data);
	if (client->encoder)
	{
		ShadowDeviceMetrics* devices = &client->encoder->perf.devices;
		shadow_device_set(devices, SD_MIC_FORMAT, mic->format->wFormatTag);
		shadow_device_set(devices, SD_MIC_ACTIVE, GetTickCount64());
		shadow_device_add(devices, SD_MIC_BYTES, size);
	}
	if (mic->format->wFormatTag != WAVE_FORMAT_PCM)
	{
		if (size > MAX_COMPRESSED_PACKET || mic->pcmOnly)
		{
			microphone_retry_pcm(mic);
			return CHANNEL_RC_OK;
		}
		memcpy(mic->packet, data, size);
		memset(mic->packet + size, 0, PACKET_PADDING);
		Stream_ResetPosition(mic->decoded);
		if (!freerdp_dsp_decode(mic->decoder, mic->format, mic->packet, size, mic->decoded))
		{
			if (++mic->decodeFailures >= 3)
				microphone_retry_pcm(mic);
			return CHANNEL_RC_OK;
		}
		mic->decodeFailures = 0;
		size = Stream_GetPosition(mic->decoded);
		if (!size)
			return CHANNEL_RC_OK;
		data = Stream_Buffer(mic->decoded);
	}
	if (size % mic->pcm.nBlockAlign)
		return ERROR_INVALID_DATA;
	pw_thread_loop_lock(mic->loop);
	const BOOL active =
	    !mic->mustClose && pw_stream_get_state(mic->stream, nullptr) == PW_STREAM_STATE_STREAMING;
	if (active)
	{
		const size_t capacity = mic->pcm.nAvgBytesPerSec / 5;
		const size_t count = MIN(size, capacity);
		const size_t keep = MIN(mic->queued, capacity - count);
		memmove(mic->samples, mic->samples + mic->queued - keep, keep);
		memcpy(mic->samples + keep, data + (size - count), count);
		mic->queued = keep + count;
	}
	else
		mic->queued = 0;
	pw_thread_loop_unlock(mic->loop);
	/* Never open a source or renegotiate capture for rate control. Send
	 * only a bitrate change for an already active, compatible stream. */
	if (active && client->encoder && mic->rate.reduced != UINT32_MAX && !mic->rate.pending)
	{
		const UINT64 pressure = shadow_device_gauge(&client->encoder->perf.devices, SD_PRESSURE);
		const UINT32 next = shadow_mic_request(&mic->rate, pressure, GetTickCount64());
		if (next != UINT32_MAX)
		{
			const SNDIN_FORMATCHANGE request = { .NewFormat = next };
			/* Pin the current rate if sending failed. An ignored request
			 * likewise stays pending until the source is closed. */
			if (context->SendFormatChange(context, &request) != CHANNEL_RC_OK)
			{
				mic->rate.pending = FALSE;
				mic->rate.disabled = TRUE;
			}
		}
	}
	return CHANNEL_RC_OK;
}

static BOOL microphone_wanted(ShadowMicrophone* mic)
{
	pw_thread_loop_lock(mic->loop);
	const BOOL wanted =
	    !mic->mustClose && pw_stream_get_state(mic->stream, nullptr) == PW_STREAM_STATE_STREAMING;
	pw_thread_loop_unlock(mic->loop);
	return wanted && WaitForSingleObject(mic->stop, 0) == WAIT_TIMEOUT;
}

static BOOL microphone_supported(const AUDIO_FORMAT* format, BOOL pcmOnly)
{
	return format->wFormatTag == WAVE_FORMAT_PCM ||
	       (!pcmOnly && freerdp_dsp_supports_format(format, FALSE));
}

static void microphone_decoder_free(ShadowMicrophone* mic)
{
	freerdp_dsp_context_free(mic->decoder);
	mic->decoder = nullptr;
	Stream_Free(mic->decoded, TRUE);
	mic->decoded = nullptr;
	mic->decodeFailures = 0;
}

static BOOL microphone_decoder_init(ShadowMicrophone* mic, const AUDIO_FORMAT* format,
                                    UINT32 frames)
{
	if (format->wFormatTag == WAVE_FORMAT_PCM)
		return TRUE;
	mic->decoded = Stream_New(nullptr, 8192);
	mic->decoder = freerdp_dsp_context_new(FALSE);
	if (mic->decoded && mic->decoder && freerdp_dsp_context_reset(mic->decoder, format, frames))
		return TRUE;
	microphone_decoder_free(mic);
	return FALSE;
}

static UINT microphone_formats(audin_server_context* context, const SNDIN_FORMATS* pdu)
{
	ShadowMicrophone* mic = context->userdata;
	if (mic->capturing)
		return ERROR_INVALID_STATE;
	/* The Open PDU indexes the client's list, which may omit or reorder formats. */
	for (size_t i = 0; i < ARRAYSIZE(offered); i++)
	{
		const AUDIO_FORMAT* format = &offered[i];
		if (!microphone_supported(format, mic->pcmOnly))
			continue;
		if (mic->running && (mic->pcm.nSamplesPerSec != format->nSamplesPerSec ||
		                     mic->pcm.nChannels != format->nChannels))
			continue;
		for (UINT32 j = 0; j < pdu->NumFormats; j++)
		{
			const AUDIO_FORMAT* f = &pdu->SoundFormats[j];
			if (f->wFormatTag != format->wFormatTag ||
			    f->wBitsPerSample != format->wBitsPerSample ||
			    f->nSamplesPerSec != format->nSamplesPerSec || f->nChannels != format->nChannels ||
			    f->nBlockAlign != format->nBlockAlign || f->cbSize)
				continue;
			/* First negotiate only the source capabilities. No Open PDU is sent
			 * until a desktop application starts consuming the PipeWire source. */
			if (!mic->running)
			{
				const UINT16 stride = (UINT16)(format->nChannels * 2U);
				mic->pcm = (AUDIO_FORMAT){ WAVE_FORMAT_PCM,
					                       format->nChannels,
					                       format->nSamplesPerSec,
					                       format->nSamplesPerSec * stride,
					                       stride,
					                       16,
					                       0,
					                       nullptr };
				mic->format = format;
				(void)SetEvent(mic->negotiated);
				return CHANNEL_RC_OK;
			}
			const UINT32 frames =
			    format->wFormatTag == WAVE_FORMAT_AAC_MS ? 1024U : format->nSamplesPerSec / 50U;
			if (!microphone_decoder_init(mic, format, frames))
				continue;
			(void)SetEvent(mic->negotiated);
			if (!microphone_wanted(mic))
				return CHANNEL_RC_OK;
			mic->format = format;
			mic->capturing = TRUE;
			/* Preserve compatibility with clients suggesting a custom
			 * bitrate, but prefer the full rate where both are supported. */
			const UINT32 bytes = format->nAvgBytesPerSec;
			const UINT32 exact =
			    shadow_audio_find(format, pdu->SoundFormats, pdu->NumFormats, bytes);
			mic->rate =
			    (ShadowMicRate){ .normal = exact == UINT32_MAX ? j : exact, .reduced = UINT32_MAX };
			const UINT32 lower = shadow_audio_find(format, offered, ARRAYSIZE(offered), bytes / 2);
			if (exact != UINT32_MAX && format->wFormatTag != WAVE_FORMAT_PCM &&
			    lower != UINT32_MAX && microphone_supported(&offered[lower], mic->pcmOnly))
				mic->rate.reduced =
				    shadow_audio_find(format, pdu->SoundFormats, pdu->NumFormats, bytes / 2);
			WLog_INFO(TAG, "Microphone capture requested (%s, %" PRIu32 " Hz, %u channels)",
			          audio_format_get_tag_string(format->wFormatTag), format->nSamplesPerSec,
			          format->nChannels);
			const SNDIN_OPEN request = { .initialFormat = mic->rate.normal,
				                         .captureFormat = mic->pcm,
				                         .FramesPerPacket = frames };
			return context->SendOpen(context, &request);
		}
	}
	WLog_WARN(TAG, "No compatible microphone format");
	(void)SetEvent(mic->negotiated);
	return CHANNEL_RC_OK;
}

static UINT microphone_change(audin_server_context* context, const SNDIN_FORMATCHANGE* pdu)
{
	ShadowMicrophone* mic = context->userdata;
	if (!mic->capturing || !shadow_mic_confirm(&mic->rate, pdu->NewFormat))
		return ERROR_INVALID_DATA;
	if (mic->client->encoder)
		shadow_device_set(&mic->client->encoder->perf.devices, SD_MIC_LIMITED, mic->rate.limited);
	return CHANNEL_RC_OK;
}

/* WTS only sends DVC Close after the client accepts Create. Do not race
 * that handshake when a reader briefly starts and stops during setup. */
static BOOL microphone_connect(audin_server_context* context)
{
	ShadowMicrophone* mic = context->userdata;
	HANDLE handles[] = { mic->stop, mic->negotiated };
	if (!ResetEvent(mic->negotiated) || !mic->openChannel(context))
		return FALSE;
	if (WaitForMultipleObjects(ARRAYSIZE(handles), handles, FALSE, 15000) == WAIT_OBJECT_0 + 1)
		return TRUE;
	if (!context->Close(context))
		WLog_WARN(TAG, "Could not close pending microphone channel");
	return FALSE;
}

static BOOL microphone_disconnect(audin_server_context* context)
{
	ShadowMicrophone* mic = context->userdata;
	if (!context->Close(context))
		return FALSE;
	if (mic->capturing)
		WLog_INFO(TAG, "Microphone capture stopped");
	if (mic->client->encoder)
	{
		shadow_device_set(&mic->client->encoder->perf.devices, SD_MIC_FORMAT, 0);
		shadow_device_set(&mic->client->encoder->perf.devices, SD_MIC_ACTIVE, 0);
		shadow_device_set(&mic->client->encoder->perf.devices, SD_MIC_LIMITED, 0);
	}
	microphone_decoder_free(mic);
	mic->capturing = FALSE;
	return TRUE;
}

static DWORD WINAPI microphone_worker(LPVOID userdata)
{
	audin_server_context* context = userdata;
	ShadowMicrophone* mic = context->userdata;
	HANDLE events[] = { mic->stop, mic->changed };
	if (!microphone_connect(context) || !context->Close(context) || !mic->format)
		return 0;
	if (!microphone_start(mic))
	{
		WLog_WARN(TAG, "Could not create PipeWire microphone");
		return 0;
	}

	/* There is no AUDIN Stop PDU. Close the DVC when the last consumer
	 * leaves, keeping the PipeWire node alive for the next application. */
	BOOL open = FALSE;
	while (WaitForMultipleObjects(ARRAYSIZE(events), events, FALSE, INFINITE) == WAIT_OBJECT_0 + 1)
	{
		if (!ResetEvent(mic->changed))
			break;
		if (open && !microphone_wanted(mic))
		{
			if (!microphone_disconnect(context))
				break;
			open = FALSE;
		}
		if (!open)
		{
			pw_thread_loop_lock(mic->loop);
			mic->mustClose = FALSE;
			pw_thread_loop_unlock(mic->loop);
			if (microphone_wanted(mic))
				open = microphone_connect(context);
		}
	}
	if (open && !microphone_disconnect(context))
		WLog_WARN(TAG, "Could not close microphone channel");
	return 0;
}

/* To the shadow peer the source is open for the duration of the session.
 * Only the worker opens and closes the underlying AUDIN channel. */
static BOOL microphone_open(audin_server_context* context)
{
	ShadowMicrophone* mic = context->userdata;
	mic->worker = CreateThread(nullptr, 0, microphone_worker, context, 0, nullptr);
	return mic->worker != nullptr;
}

static BOOL microphone_is_open(audin_server_context* context)
{
	const ShadowMicrophone* mic = context->userdata;
	return mic->worker != nullptr;
}

void x11_microphone_init(rdpShadowClient* client)
{
	const char* enabled = getenv("FREERDP_SHADOW_MICROPHONE");
	const BOOL pcmOnly = enabled && !strcmp(enabled, "pcm");
	if (!enabled || (!pcmOnly && strcmp(enabled, "1")) || !client->server->authentication ||
	    !client->mayView || !client->mayInteract || client->audin)
		return;
	audin_server_context* context = audin_server_context_new(client->vcm);
	if (!context)
		return;
	AUDIO_FORMAT formats[ARRAYSIZE(offered)] = { 0 };
	SSIZE_T count = 0;
	for (size_t i = 0; i < ARRAYSIZE(offered); i++)
		if (microphone_supported(&offered[i], pcmOnly))
			formats[count++] = offered[i];
	if (!audin_server_set_formats(context, count, formats))
		goto fail;
	ShadowMicrophone* mic = calloc(1, sizeof(*mic));
	if (!mic)
		goto fail;
	mic->client = client;
	mic->pcmOnly = pcmOnly;
	mic->openChannel = context->Open;
	mic->stop = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	mic->changed = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	mic->negotiated = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	context->userdata = mic;
	context->Open = microphone_open;
	context->IsOpen = microphone_is_open;
	context->ReceiveFormats = microphone_formats;
	context->ReceiveFormatChange = microphone_change;
	context->OpenReply = microphone_open_reply;
	context->Data = microphone_data;
	client->audin = context;
	if (!mic->stop || !mic->changed || !mic->negotiated)
		x11_microphone_uninit(client);
	return;
fail:
	audin_server_context_free(context);
}

void x11_microphone_uninit(rdpShadowClient* client)
{
	if (!client->audin || client->audin->Data != microphone_data)
		return;
	ShadowMicrophone* mic = client->audin->userdata;
	if (mic->worker)
	{
		(void)SetEvent(mic->stop);
		(void)WaitForSingleObject(mic->worker, INFINITE);
		(void)CloseHandle(mic->worker);
	}
	/* Join the AUDIN thread before releasing the source or its sample buffer. */
	audin_server_context_free(client->audin);
	client->audin = nullptr;
	microphone_decoder_free(mic);
	if (mic->running)
		pw_thread_loop_stop(mic->loop);
	if (mic->stream)
		pw_stream_destroy(mic->stream);
	if (mic->loop)
		pw_thread_loop_destroy(mic->loop);
	if (mic->initialized)
		pw_deinit();
	if (mic->stop)
		(void)CloseHandle(mic->stop);
	if (mic->changed)
		(void)CloseHandle(mic->changed);
	if (mic->negotiated)
		(void)CloseHandle(mic->negotiated);
	free(mic);
}
#endif
