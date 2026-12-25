/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * X11 shadow server audio output via a PulseAudio or PipeWire monitor
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <freerdp/config.h>

#ifdef WITH_SHADOW_PULSE

#include <stdlib.h>
#include <string.h>
#include <pulse/pulseaudio.h>

#include <winpr/sysinfo.h>
#include <freerdp/codec/audio.h>
#include <freerdp/codec/dsp.h>
#include <freerdp/log.h>

#include "x11_audio.h"
#include "../shadow_encoder.h"

#define TAG SERVER_TAG("shadow.x11.audio")

#define AUDIO_RATE 48000
#define FRAME_BYTES 4
#define CHUNK_BYTES ((AUDIO_RATE / 50) * FRAME_BYTES)
/* Pulse can split a 20 ms interval into many small fragments. Bound samples
 * outstanding (including the sample waiting for the channel lock), not calls. */
#define MAX_PENDING_FRAMES (AUDIO_RATE * 150 / 1000)

struct x11_shadow_audio
{
	rdpShadowClient* client;
	pa_threaded_mainloop* loop;
	pa_context* context;
	pa_stream* stream;
	BOOL running;
	uint32_t monitor;
	size_t silence;
	size_t skipped;
};

/* Server preference. Monitor capture stays stereo S16 at 48 kHz. */
static const AUDIO_FORMAT offered[] = {
	{ WAVE_FORMAT_AAC_MS, 2, AUDIO_RATE, 16000, 4, 16, 0, nullptr },
#ifdef WITH_DSP_FFMPEG
	{ WAVE_FORMAT_AAC_MS, 2, 44100, 16000, 4, 16, 0, nullptr },
#endif
	{ WAVE_FORMAT_OPUS, 2, AUDIO_RATE, 12000, 1, 16, 0, nullptr },
	{ WAVE_FORMAT_PCM, 2, AUDIO_RATE, AUDIO_RATE* FRAME_BYTES, FRAME_BYTES, 16, 0, nullptr },
	/* Preserve the original preference order. Only select cheaper variants
	 * of the same stream when the client negotiates dynamic quality. */
	{ WAVE_FORMAT_AAC_MS, 2, AUDIO_RATE, 8000, 4, 16, 0, nullptr },
#ifdef WITH_DSP_FFMPEG
	{ WAVE_FORMAT_AAC_MS, 2, 44100, 8000, 4, 16, 0, nullptr },
#endif
	{ WAVE_FORMAT_OPUS, 2, AUDIO_RATE, 6000, 1, 16, 0, nullptr },
#ifdef WITH_DSP_FFMPEG
	{ WAVE_FORMAT_AAC_MS, 2, AUDIO_RATE, 3000, 4, 16, 0, nullptr },
	{ WAVE_FORMAT_AAC_MS, 2, 44100, 3000, 4, 16, 0, nullptr },
#endif
};

/* rdpsnd retains this pointer beyond the lifetime of each message. */
static AUDIO_FORMAT source = { WAVE_FORMAT_PCM, 2,  AUDIO_RATE, AUDIO_RATE* FRAME_BYTES,
	                           FRAME_BYTES,     16, 0,          nullptr };

void x11_audio_init(rdpShadowSubsystem* subsystem)
{
	const char* enabled = getenv("FREERDP_SHADOW_AUDIO");
	if (!enabled || strcmp(enabled, "1") != 0)
		return;

	AUDIO_FORMAT* formats = audio_formats_new(ARRAYSIZE(offered));
	if (!formats)
		return;

	size_t count = 0;
	for (size_t i = 0; i < ARRAYSIZE(offered); i++)
	{
		if (freerdp_dsp_supports_format(&offered[i], TRUE))
			formats[count++] = offered[i];
	}
	if (count == 0)
	{
		audio_formats_free(formats, ARRAYSIZE(offered));
		return;
	}
	subsystem->rdpsndFormats = formats;
	subsystem->nRdpsndFormats = count;
}

void x11_audio_uninit(rdpShadowSubsystem* subsystem)
{
	audio_formats_free(subsystem->rdpsndFormats, subsystem->nRdpsndFormats);
	subsystem->rdpsndFormats = nullptr;
	subsystem->nRdpsndFormats = 0;
}

static void audio_free_message(WINPR_ATTR_UNUSED UINT32 id, SHADOW_MSG_OUT* msg)
{
	free(msg);
}

static void audio_post(x11ShadowAudio* audio, const BYTE* data, size_t bytes)
{
	ShadowDeviceMetrics* d = &audio->client->encoder->perf.devices;
	const size_t frames = bytes / FRAME_BYTES;
	UINT_PTR lead = 0;
	/* Flush the last rdpsnd packet, then avoid streaming silence indefinitely. */
	static const BYTE silence[CHUNK_BYTES] = { 0 };
	if (memcmp(data, silence, bytes) == 0)
	{
		if (audio->silence >= AUDIO_RATE * FRAME_BYTES / 5)
		{
			audio->skipped = MIN(7 * CHUNK_BYTES, audio->skipped + bytes);
			shadow_device_set(d, SD_SPEAKER_SILENCE, 1);
			return;
		}
		audio->silence += bytes;
	}
	else
	{
		if (shadow_device_gauge(d, SD_SPEAKER_SILENCE))
		{
			shadow_device_set(d, SD_SPEAKER_RESUME_AT, GetTickCount64());
			shadow_device_set(d, SD_SPEAKER_SILENCE, 0);
			/* Up to 140 ms of suppressed silence can prime the receiver on
			 * a constrained link. Queue only the duration, never extra PCM.
			 * An uninterrupted track is never padded or truncated. */
			if (shadow_device_gauge(d, SD_SPEAKER_PREROLL))
				lead = audio->skipped / CHUNK_BYTES;
			audio->skipped = 0;
		}
		audio->silence = 0;
	}

	if (shadow_device_gauge(d, SD_SPEAKER_QUEUE_FRAMES) + frames > MAX_PENDING_FRAMES)
	{
		shadow_device_add(d, SD_SPEAKER_DROP_FRAMES, frames);
		return;
	}

	SHADOW_MSG_OUT_AUDIO_OUT_SAMPLES* msg = calloc(1, sizeof(*msg) + bytes);
	if (!msg)
	{
		shadow_device_add(d, SD_SPEAKER_DROP_FRAMES, frames);
		return;
	}
	msg->common.Free = audio_free_message;
	msg->audio_format = &source;
	msg->buf = msg + 1;
	memcpy(msg->buf, data, bytes);
	msg->nFrames = frames;
	msg->wTimestamp = (UINT16)(GetTickCount64() & 0xffff);
	/* Dispatch releases its reference on failure as well. */
	shadow_device_adjust(&d->gauges[SD_SPEAKER_QUEUE_FRAMES], (LONG64)frames);
	if (!shadow_client_post_msg(audio->client, audio->client, SHADOW_MSG_OUT_AUDIO_OUT_SAMPLES_ID,
	                            &msg->common, (void*)lead))
	{
		shadow_device_adjust(&d->gauges[SD_SPEAKER_QUEUE_FRAMES], -(LONG64)frames);
		shadow_device_add(d, SD_SPEAKER_ERRORS, 1);
		WLog_WARN(TAG, "Could not queue audio samples");
	}
}

static void stream_read(pa_stream* stream, WINPR_ATTR_UNUSED size_t available, void* userdata)
{
	x11ShadowAudio* audio = userdata;
	const void* data = nullptr;
	size_t bytes = 0;
	if (pa_stream_peek(stream, &data, &bytes) < 0 || bytes == 0)
		return;
	/* A hole has a length but no data. Also discard any data from a moved stream. */
	if (!data)
		shadow_device_add(&audio->client->encoder->perf.devices, SD_SPEAKER_HOLE_FRAMES,
		                  bytes / FRAME_BYTES);
	else if (pa_stream_get_device_index(stream) == audio->monitor)
	{
		const BYTE* src = data;
		bytes -= bytes % FRAME_BYTES;
		while (bytes > 0)
		{
			const size_t chunk = MIN(bytes, CHUNK_BYTES);
			audio_post(audio, src, chunk);
			src += chunk;
			bytes -= chunk;
		}
	}
	if (pa_stream_drop(stream) < 0)
		WLog_WARN(TAG, "Failed to release monitor data");
}

static void stream_state(pa_stream* stream, void* userdata)
{
	x11ShadowAudio* audio = userdata;
	if (pa_stream_get_state(stream) == PA_STREAM_FAILED)
		WLog_WARN(TAG, "Failed to record the output monitor: %s",
		          pa_strerror(pa_context_errno(audio->context)));
}

static void sink_info(pa_context* context, const pa_sink_info* sink, int eol, void* userdata)
{
	x11ShadowAudio* audio = userdata;
	if (eol < 0)
		WLog_WARN(TAG, "No playback device found");
	if (!sink || audio->stream || !sink->monitor_source_name ||
	    sink->monitor_source == PA_INVALID_INDEX)
		return;

	/* Never fall back to recording the default source, which can be a microphone. */
	audio->monitor = sink->monitor_source;
	const pa_sample_spec spec = { PA_SAMPLE_S16LE, AUDIO_RATE, 2 };
	audio->stream = pa_stream_new(context, "RDP playback monitor", &spec, nullptr);
	if (!audio->stream)
		return;
	pa_stream_set_state_callback(audio->stream, stream_state, audio);
	pa_stream_set_read_callback(audio->stream, stream_read, audio);
	const pa_buffer_attr attr = { MAX_PENDING_FRAMES * FRAME_BYTES, UINT32_MAX, UINT32_MAX,
		                          UINT32_MAX, CHUNK_BYTES };
	if (pa_stream_connect_record(audio->stream, sink->monitor_source_name, &attr,
	                             PA_STREAM_DONT_MOVE | PA_STREAM_ADJUST_LATENCY) < 0)
		WLog_WARN(TAG, "Could not open playback monitor: %s",
		          pa_strerror(pa_context_errno(context)));
}

static void context_state(pa_context* context, void* userdata)
{
	if (pa_context_get_state(context) == PA_CONTEXT_READY)
	{
		pa_operation* op =
		    pa_context_get_sink_info_by_name(context, "@DEFAULT_SINK@", sink_info, userdata);
		if (op)
			pa_operation_unref(op);
		else
			WLog_WARN(TAG, "Failed to query default playback device");
	}
	else if (pa_context_get_state(context) == PA_CONTEXT_FAILED)
		WLog_WARN(TAG, "No audio for this connection: %s", pa_strerror(pa_context_errno(context)));
}

x11ShadowAudio* x11_audio_start(rdpShadowClient* client)
{
	if (!client || !client->activated || !client->mayView || !client->rdpsnd ||
	    !client->subsystem->rdpsndFormats)
		return nullptr;

	x11ShadowAudio* audio = calloc(1, sizeof(*audio));
	if (!audio)
		return nullptr;
	audio->client = client;
	audio->loop = pa_threaded_mainloop_new();
	if (!audio->loop)
		goto fail;
	audio->context = pa_context_new(pa_threaded_mainloop_get_api(audio->loop), "FreeRDP Shadow");
	if (!audio->context)
		goto fail;
	pa_context_set_state_callback(audio->context, context_state, audio);
	if (pa_context_connect(audio->context, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) < 0 ||
	    pa_threaded_mainloop_start(audio->loop) < 0)
		goto fail;
	audio->running = TRUE;
	return audio;

fail:
	WLog_WARN(TAG, "Unable to start audio capture");
	x11_audio_stop(audio);
	return nullptr;
}

void x11_audio_stop(x11ShadowAudio* audio)
{
	if (!audio)
		return;
	/* Join callbacks before the client frees its message queue. */
	if (audio->running)
		pa_threaded_mainloop_stop(audio->loop);
	if (audio->stream)
	{
		(void)pa_stream_disconnect(audio->stream);
		pa_stream_unref(audio->stream);
	}
	if (audio->context)
	{
		pa_context_disconnect(audio->context);
		pa_context_unref(audio->context);
	}
	if (audio->loop)
		pa_threaded_mainloop_free(audio->loop);
	free(audio);
}

#endif /* WITH_SHADOW_PULSE */
