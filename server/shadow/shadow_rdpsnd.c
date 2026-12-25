/* Modified by the Console RDP project, 2026. */
/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 *
 * Copyright 2015 Jiang Zihao <zihao.jiang@yahoo.com>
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

#include <winpr/crt.h>
#include <winpr/assert.h>
#include <winpr/sysinfo.h>

#include <freerdp/log.h>
#include <freerdp/channels/drdynvc.h>
#include <freerdp/server/server-common.h>

#include "shadow.h"

#include "shadow_rdpsnd.h"
#include "shadow_media.h"
#ifdef WITH_SHADOW_PULSE
#include "X11/x11_audio.h"
#endif

#define TAG SERVER_TAG("shadow")

#define AUDIO_SETUP_TIMEOUT_MS 5000

/* Owned by the peer loop. No channel worker can race a format switch,
 * an audio send, or replacement of a rejected DVC with the static channel. */
typedef struct
{
	rdpShadowClient* client;
	UINT64 deadline;
	BOOL started;
	BOOL failed;
	size_t nextFormat;
	ShadowSpeakerRate rate;
	UINT64 lastSent;
	UINT64 sent[256];
#ifdef WITH_SHADOW_PULSE
	x11ShadowAudio* audio;
#endif
} ShadowPlayback;

static void rdpsnd_audio_sent(RdpsndServerContext* context, UINT32 bytes)
{
	ShadowPlayback* playback = context->data;
	ShadowDeviceMetrics* devices = &playback->client->encoder->perf.devices;
	if (!bytes)
		return;
	const UINT64 now = GetTickCount64();
	const UINT64 last = playback->lastSent;
	shadow_device_add(devices, SD_SPEAKER_BYTES, bytes);
	shadow_device_set(devices, SD_SPEAKER_ACTIVE, now);
	playback->sent[context->block_no] = now;
	playback->lastSent = now;

	/* Exclude the first packet after quiet and channel negotiation. AAC
	 * accumulates 1024 samples, so some 20 ms calls produce no packet. */
	if (!last || shadow_device_gauge(devices, SD_SPEAKER_RESUME_AT) > last)
		return;
	const UINT64 gap = now - last;
	const AUDIO_FORMAT* format = &context->client_formats[context->selected_client_format];
	const UINT64 expected = format->wFormatTag == WAVE_FORMAT_AAC_MS ? 40 : 20;
	shadow_speaker_observe(devices, SD_SPEAKER_GAP, gap);
	if (gap > expected + 10)
	{
		shadow_device_add(devices, SD_SPEAKER_LATE, 1);
		shadow_device_set(devices, SD_SPEAKER_GAP_MS, gap);
		shadow_device_set(devices, SD_SPEAKER_GAP_AT, now);
	}
	const ShadowDeviceCounter times[] = { SD_SPEAKER_NORMAL_MS, SD_SPEAKER_REDUCED_MS,
		                                  SD_SPEAKER_EMERGENCY_MS };
	shadow_device_add(devices, times[playback->rate.current], MIN(gap, 2000u));
}

static UINT rdpsnd_confirm(RdpsndServerContext* context, BYTE block, UINT16 stamp)
{
	ShadowPlayback* playback = context->data;
	const UINT64 sent = playback->sent[block];
	const UINT64 now = GetTickCount64();
	/* A client can send two confirmations per block or none. Only take
	 * the first plausible one. The 8-bit block number wraps in ~5 s,
	 * and the returned 16-bit timestamp may include render latency. */
	const UINT16 delta = (UINT16)(stamp - (UINT16)sent);
	if (!sent || now - sent >= 4000 || (delta > 4000 && delta < UINT16_MAX - 250))
		return CHANNEL_RC_OK;
	playback->sent[block] = 0;
	ShadowDeviceMetrics* devices = &playback->client->encoder->perf.devices;
	shadow_speaker_observe(devices, SD_SPEAKER_CONFIRM, now - sent);
	shadow_device_set(devices, SD_SPEAKER_CONFIRM_MS, now - sent);
	shadow_device_set(devices, SD_SPEAKER_CONFIRM_AT, now);
	return CHANNEL_RC_OK;
}

/* Filtered and reordered formats are normal. Require an exact match in
 * both lists; never infer acceptance from the codec tag alone. */
static UINT16 rdpsnd_variant(const RdpsndServerContext* context, UINT32 bytes)
{
	const AUDIO_FORMAT* normal = &context->client_formats[context->selected_client_format];
	if (context->clientVersion < 6 || context->qualityMode != DYNAMIC_QUALITY ||
	    bytes >= normal->nAvgBytesPerSec)
		return UINT16_MAX;
	for (size_t i = 0; i < context->num_server_formats; i++)
	{
		if (shadow_audio_match(normal, &context->server_formats[i], bytes))
			return (UINT16)shadow_audio_find(normal, context->client_formats,
			                                 context->num_client_formats, bytes);
	}
	return UINT16_MAX;
}

static ShadowSpeakerRate rdpsnd_rates(const RdpsndServerContext* context)
{
	const UINT16 index = context->selected_client_format;
	const AUDIO_FORMAT* normal = &context->client_formats[index];
	ShadowSpeakerRate rate = { .formats = { index, UINT16_MAX, UINT16_MAX } };
	if (normal->wFormatTag == WAVE_FORMAT_AAC_MS)
	{
		rate.formats[1] = rdpsnd_variant(context, 8000);
		rate.formats[2] = rdpsnd_variant(context, 3000);
	}
	else if (normal->wFormatTag == WAVE_FORMAT_OPUS)
		rate.formats[1] = rdpsnd_variant(context, 6000);
	return rate;
}

static BOOL rdpsnd_select_next(RdpsndServerContext* context)
{
	ShadowPlayback* playback = context->data;
	while (playback->nextFormat < context->num_server_formats)
	{
		const AUDIO_FORMAT* offered = &context->server_formats[playback->nextFormat++];
		for (UINT16 i = 0; i < context->num_client_formats; i++)
		{
			const AUDIO_FORMAT* format = &context->client_formats[i];
			if (!audio_format_compatible(offered, format) ||
			    (format->nAvgBytesPerSec != offered->nAvgBytesPerSec) ||
			    (format->nBlockAlign != offered->nBlockAlign))
				continue;
			if (context->SelectFormat(context, i) != CHANNEL_RC_OK)
				continue;

			rdpShadowClient* client = playback->client;
			playback->rate = rdpsnd_rates(context);
			/* Opt into live control before the first packet, while the
			 * encoder can still choose a backend without losing PCM. */
			const UINT16 minimum = playback->rate.formats[2] != UINT16_MAX
			                           ? playback->rate.formats[2]
			                           : playback->rate.formats[1];
			if (minimum != UINT16_MAX)
			{
				/* Leave fixed playback untouched. If the policy is enabled
				 * later, use the safe silence-only path for this stream. */
				playback->rate.pauseOnly =
				    !client->encoder->adaptive ||
				    client->encoder->perf.predictive.mode == SHADOW_PREDICT_OFF ||
				    !rdpsnd_server_prepare_bitrate(context, minimum);
			}
			playback->lastSent = 0;
			ZeroMemory(playback->sent, sizeof(playback->sent));
			shadow_device_set(&client->encoder->perf.devices, SD_SPEAKER_BPS,
			                  8ULL * format->nAvgBytesPerSec);
			shadow_device_set(&client->encoder->perf.devices, SD_SPEAKER_LIMITED, 0);
			shadow_device_set(&client->encoder->perf.devices, SD_SPEAKER_FORMAT,
			                  format->wFormatTag);
#ifdef WITH_SHADOW_PULSE
			/* Subscribe only after the authenticated, viewable desktop has
			 * negotiated a usable audio channel and a supported codec. */
			if (!playback->audio && client->activated && client->mayView && !client->inLobby &&
			    client->server && client->server->authentication)
				playback->audio = x11_audio_start(client);
#endif
			WLog_INFO(TAG, "Speaker playback over %s: %s, %" PRIu32 " Hz, %" PRIu16 " channels",
			          context->use_dynamic_virtual_channel ? RDPSND_DVC_CHANNEL_NAME
			                                               : RDPSND_CHANNEL_NAME,
			          audio_format_get_tag_string(format->wFormatTag), format->nSamplesPerSec,
			          format->nChannels);
			return TRUE;
		}
	}
	return FALSE;
}

static void rdpsnd_activated(RdpsndServerContext* context)
{
	ShadowPlayback* playback = context->data;
	playback->nextFormat = 0;
	playback->failed = !rdpsnd_select_next(context);
}

static BOOL rdpsnd_prepare(rdpShadowClient* client, BOOL dynamic)
{
	RdpsndServerContext* rdpsnd = client->rdpsnd = rdpsnd_server_context_new(client->vcm);
	if (!rdpsnd)
		return FALSE;

	ShadowPlayback* playback = calloc(1, sizeof(*playback));
	if (!playback)
		goto fail;
	rdpsnd->data = playback;
	playback->client = client;
	playback->deadline = GetTickCount64() + AUDIO_SETUP_TIMEOUT_MS;
	rdpsnd->use_dynamic_virtual_channel = dynamic;
	rdpsnd->deferFormats = dynamic;
	rdpsnd->AudioSent = rdpsnd_audio_sent;
	rdpsnd->ConfirmBlock = rdpsnd_confirm;
	rdpsnd->latency = 20;

	if (client->subsystem->rdpsndFormats)
	{
		const size_t count = client->subsystem->nRdpsndFormats;
		rdpsnd->server_formats = audio_formats_new(count);
		if (!rdpsnd->server_formats)
			goto fail;
		rdpsnd->num_server_formats = count;
		for (size_t x = 0; x < count; x++)
		{
			if (!audio_format_copy(&client->subsystem->rdpsndFormats[x],
			                       &rdpsnd->server_formats[x]))
				goto fail;
		}
	}
	else
		rdpsnd->num_server_formats = server_rdpsnd_get_formats(&rdpsnd->server_formats);

	/* SelectFormat sizes the input buffer from src_format. Capture is PCM
	 * even when the preferred wire format is compressed or resampled. */
	for (size_t i = 0; i < rdpsnd->num_server_formats; i++)
	{
		if (rdpsnd->server_formats[i].wFormatTag == WAVE_FORMAT_PCM)
		{
			rdpsnd->src_format = &rdpsnd->server_formats[i];
			break;
		}
	}
	if (!rdpsnd->src_format)
		goto fail;
	if (!dynamic)
	{
		if (rdpsnd->Initialize(rdpsnd, FALSE) != CHANNEL_RC_OK)
			goto fail;
		playback->started = TRUE;
		rdpsnd->Activated = rdpsnd_activated;
	}
	return TRUE;
fail:
	shadow_client_rdpsnd_uninit(client);
	return FALSE;
}

int shadow_client_rdpsnd_init(rdpShadowClient* client)
{
	WINPR_ASSERT(client);
	const BOOL dynamic =
	    client->subsystem->rdpsndFormats &&
	    WTSVirtualChannelManagerIsChannelJoined(client->vcm, DRDYNVC_SVC_CHANNEL_NAME);
	return rdpsnd_prepare(client, dynamic) ? 1 : -1;
}

void shadow_client_rdpsnd_uninit(rdpShadowClient* client)
{
	WINPR_ASSERT(client);
	RdpsndServerContext* context = client->rdpsnd;
	if (context)
	{
#ifdef WITH_SHADOW_PULSE
		const ShadowPlayback* playback = context->data;
		if (playback)
			x11_audio_stop(playback->audio);
#endif
		client->rdpsnd = nullptr;
		shadow_device_set(&client->encoder->perf.devices, SD_SPEAKER_BPS, 0);
		shadow_device_set(&client->encoder->perf.devices, SD_SPEAKER_GAP_AT, 0);
		shadow_device_set(&client->encoder->perf.devices, SD_SPEAKER_GAP_MS, 0);
		shadow_device_set(&client->encoder->perf.devices, SD_SPEAKER_CONFIRM_AT, 0);
		shadow_device_set(&client->encoder->perf.devices, SD_SPEAKER_CONFIRM_MS, 0);
		shadow_device_set(&client->encoder->perf.devices, SD_SPEAKER_FORMAT, 0);
		shadow_device_set(&client->encoder->perf.devices, SD_SPEAKER_ACTIVE, 0);
		shadow_device_set(&client->encoder->perf.devices, SD_SPEAKER_LIMITED, 0);
		free(context->data);
		audio_formats_free(context->server_formats, context->num_server_formats);
		context->server_formats = nullptr;
		rdpsnd_server_context_free(context);
	}
}

static void rdpsnd_fallback(rdpShadowClient* client)
{
	const BOOL dynamic = client->rdpsnd->use_dynamic_virtual_channel;
	shadow_client_rdpsnd_uninit(client);
	if (dynamic && WTSVirtualChannelManagerIsChannelJoined(client->vcm, RDPSND_CHANNEL_NAME) &&
	    rdpsnd_prepare(client, FALSE))
	{
		WLog_INFO(TAG, "Using static rdpsnd after dynamic playback was unavailable");
		return;
	}
	WLog_WARN(TAG, "Speaker playback unavailable for this connection");
}

void shadow_client_rdpsnd_failed(rdpShadowClient* client)
{
	if (!client->rdpsnd)
		return;
	/* An unavailable encoder can still leave a usable channel. */
	if (!rdpsnd_select_next(client->rdpsnd))
		rdpsnd_fallback(client);
}

static BOOL rdpsnd_poll(RdpsndServerContext* context)
{
	ShadowPlayback* playback = context->data;
	if (!playback->started)
	{
		const BYTE state = WTSVirtualChannelManagerGetDrdynvcState(context->vcm);
		if (state != DRDYNVC_STATE_READY)
			return state != DRDYNVC_STATE_FAILED;
		if (context->Initialize(context, FALSE) != CHANNEL_RC_OK)
			return FALSE;
		playback->started = TRUE;
		playback->deadline = GetTickCount64() + AUDIO_SETUP_TIMEOUT_MS;
	}

	if (context->use_dynamic_virtual_channel)
	{
		const UINT ready = context->IsReady(context);
		if (ready == ERROR_IO_PENDING)
			return TRUE;
		if (ready != CHANNEL_RC_OK)
			return FALSE;
		if (!context->Activated)
		{
			if (context->SendFormats(context) != CHANNEL_RC_OK)
				return FALSE;
			context->Activated = rdpsnd_activated;
			playback->deadline = GetTickCount64() + AUDIO_SETUP_TIMEOUT_MS;
		}
	}

	/* Header and body are consumed separately. Limit work per peer tick. */
	for (size_t n = 0; n < 32; n++)
	{
		const UINT rc = rdpsnd_server_handle_messages(context);
		if (rc == ERROR_NO_DATA)
			break;
		if ((rc != CHANNEL_RC_OK) || playback->failed)
			return FALSE;
	}
	return TRUE;
}

/* vcmLock serializes this with SendSamples. An in-place change takes
 * effect on the next encoder frame, without changing the wire index. */
static BOOL rdpsnd_adapt(RdpsndServerContext* context)
{
	ShadowPlayback* playback = context->data;
	ShadowSpeakerRate* rate = &playback->rate;
	if (context->selected_client_format >= context->num_client_formats ||
	    (rate->formats[1] == UINT16_MAX && rate->formats[2] == UINT16_MAX))
		return TRUE;
	rdpShadowClient* client = playback->client;
	ShadowDeviceMetrics* metrics = &client->encoder->perf.devices;
	const UINT64 now = GetTickCount64();
	const UINT16 target =
	    shadow_speaker_target(rate, shadow_device_gauge(metrics, SD_SPEAKER_PRESSURE), now);
	if (target == rate->current)
		return TRUE;
	const UINT16 index = rate->formats[target];
	if (index >= context->num_client_formats)
		return TRUE;
	if (rate->pauseOnly || !rdpsnd_server_set_bitrate(context, index))
	{
		/* Unsupported encoder. A new wire index may reopen the client
		 * device, so wait for the silence tail and queued PCM to drain. */
		rate->pauseOnly = TRUE;
		if (shadow_device_gauge(metrics, SD_SPEAKER_ACTIVE) ||
		    MessageQueue_Size(client->SoundQueue))
			return TRUE;
		const UINT16 old = context->selected_client_format;
		if (context->SelectFormat(context, index) != CHANNEL_RC_OK)
		{
			/* SelectFormat invalidates the old index even on failure. */
			rate->formats[1] = rate->formats[2] = UINT16_MAX;
			return context->SelectFormat(context, old) == CHANNEL_RC_OK;
		}
		playback->lastSent = 0;
	}
	rate->lastDown = target > rate->current;
	rate->changed = rate->since = now;
	rate->current = target;
	shadow_device_set(metrics, SD_SPEAKER_LIMITED, target > 0);
	shadow_device_set(metrics, SD_SPEAKER_BPS,
	                  8ULL * context->client_formats[index].nAvgBytesPerSec);
	shadow_device_add(metrics, SD_SPEAKER_CHANGES, 1);
	return TRUE;
}

void shadow_client_rdpsnd_tick(rdpShadowClient* client)
{
	RdpsndServerContext* context = client->rdpsnd;
	if (!context || !client->activated)
		return;
	const ShadowPlayback* playback = context->data;
	if (!rdpsnd_poll(context) || !rdpsnd_adapt(context) ||
	    ((context->selected_client_format == UINT16_MAX) && GetTickCount64() >= playback->deadline))
		rdpsnd_fallback(client);
}
