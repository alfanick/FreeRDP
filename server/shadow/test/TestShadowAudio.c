/* SPDX-License-Identifier: Apache-2.0 */
/* In-memory peer. No sound device, desktop, socket or external client needed. */
#include <winpr/crt.h>
#include <winpr/wtsapi.h>
#include <freerdp/channels/drdynvc.h>
#include <freerdp/channels/channels.h>
#include <freerdp/codec/dsp.h>

#include "../../../libfreerdp/core/rdp.h"
#include "../shadow.h"

#define DYN_ID 1004
#define SND_ID 1005

enum outcome
{
	ACCEPT,
	REJECT,
	TIMEOUT
};

static struct
{
	size_t formats, creates, packets, bytes;
	BOOL dynamic;
	UINT16 index, stamp;
	UINT32 sourceTime;
	BYTE block;
} wire;

static BOOL receive(freerdp_peer* peer, UINT16 id, const BYTE* p, size_t n)
{
	return peer->ReceiveChannelData(peer, id, p, n, CHANNEL_FLAG_FIRST | CHANNEL_FLAG_LAST, n);
}

static BOOL send_channel(WINPR_ATTR_UNUSED freerdp_peer* peer, UINT16 id, const BYTE* p, size_t n)
{
	if (id == DYN_ID)
	{
		if (n < 2)
			return FALSE;
		if ((p[0] >> 4) == 1)
		{
			wire.creates++;
			return n == sizeof(RDPSND_DVC_CHANNEL_NAME) + 2 &&
			       memcmp(p + 2, RDPSND_DVC_CHANNEL_NAME, n - 2) == 0;
		}
		if (p[0] != 0x30)
			return TRUE;
		p += 2;
		n -= 2;
	}
	if (n < 4 || (size_t)(p[2] + 256 * p[3]) != n - 4)
		return FALSE;
	if (p[0] == SNDC_FORMATS)
	{
		wire.formats++;
		wire.dynamic = (id == DYN_ID);
		return TRUE;
	}
	if (p[0] != SNDC_WAVE2 || n <= 16 || p[8] != (BYTE)(wire.packets + 1) || wire.dynamic != (id == DYN_ID))
		return FALSE;
	wire.index = (UINT16)(p[6] + 256 * p[7]);
	wire.stamp = (UINT16)(p[4] + 256 * p[5]);
	wire.block = p[8];
	wire.sourceTime = p[12] | ((UINT32)p[13] << 8) | ((UINT32)p[14] << 16) | ((UINT32)p[15] << 24);
	wire.packets++;
	wire.bytes += n - 16;
	return TRUE;
}

static BOOL negotiate(freerdp_peer* peer, const AUDIO_FORMAT* formats, UINT16 count)
{
	BYTE data[128] = WINPR_C_ARRAY_INIT;
	wStream buffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&buffer, data, sizeof(data));
	const UINT16 id = wire.dynamic ? DYN_ID : SND_ID;
	if (wire.dynamic)
	{
		Stream_Write_UINT8(s, 0x30);
		Stream_Write_UINT8(s, 1);
	}
	Stream_Write_UINT8(s, SNDC_FORMATS);
	Stream_Write_UINT8(s, 0);
	Stream_Write_UINT16(s, (UINT16)(20 + 18 * count));
	Stream_Write_UINT32(s, 1);
	Stream_Zero(s, 10);
	Stream_Write_UINT16(s, count);
	Stream_Write_UINT8(s, 0);
	Stream_Write_UINT16(s, 8);
	Stream_Write_UINT8(s, 0);
	/* Return PCM first. The server should still select its compressed offer. */
	for (UINT16 i = 0; i < count; i++)
		if (!audio_format_write(s, &formats[i < 2 ? 1 - i : i]))
			return FALSE;
	if (!receive(peer, id, data, Stream_GetPosition(s)))
		return FALSE;
	const BYTE quality[] = { 0x30, 1, SNDC_QUALITYMODE, 0, 4, 0, 0, 0, 0, 0 };
	const size_t skip = wire.dynamic ? 0 : 2;
	return receive(peer, id, quality + skip, sizeof(quality) - skip);
}

#define CHECK(expr)                                                                  \
	do                                                                               \
	{                                                                                \
		if (!(expr))                                                                 \
		{                                                                            \
			(void)fprintf(stderr, "case %d line %d: %s\n", result, __LINE__, #expr); \
			goto out;                                                                \
		}                                                                            \
	} while (0)

/* Leave half a PCM input pending across a suppressed pause. A burst of
 * synthetic leading silence must advance by AAC sample time from the first
 * post-pause source timestamp, without carrying the old fragment's clock. */
static BOOL verify_aac_resume(rdpShadowClient* client, UINT64 stamp, UINT32 rate)
{
	RdpsndServerContext* context = client->rdpsnd;
	const INT16 quiet[960 * 2] = WINPR_C_ARRAY_INIT;
	const size_t base = wire.packets;
	if (rdpsnd_server_send_samples_at(context, quiet, 480, stamp) != CHANNEL_RC_OK)
		return FALSE;
	const UINT64 resume = stamp + 3000;
	for (size_t i = 0; i < 12; i++)
	{
		const size_t prior = wire.packets;
		if (rdpsnd_server_send_samples_at(context, quiet, i ? 960 : 480, resume + (i / 4) * 80) !=
		        CHANNEL_RC_OK ||
		    !WTSVirtualChannelManagerCheckFileDescriptor(client->vcm))
			return FALSE;
		if (wire.packets != prior &&
		    wire.sourceTime != (UINT32)(resume + (prior - base) * 1024000ULL / rate))
			return FALSE;
	}
	if (wire.packets - base < 8)
		return FALSE;

	/* The legacy API supplies both timestamps verbatim, even when used
	 * immediately after the clocked monitor API on the same channel. */
	const size_t previous = wire.packets;
	for (UINT16 i = 0; i < 5; i++)
	{
		const size_t prior = wire.packets;
		const UINT16 legacy = (UINT16)(65520 + i * 20);
		if (context->SendSamples(context, quiet, 960, legacy) != CHANNEL_RC_OK ||
		    !WTSVirtualChannelManagerCheckFileDescriptor(client->vcm))
			return FALSE;
		if (wire.packets != prior && (wire.sourceTime != legacy || wire.stamp != legacy))
			return FALSE;
	}
	return wire.packets - previous >= 3;
}

/* Measure two seconds of actual payload after one second of priming.
 * Exercise both normal tiers with independent stereo tones. FFmpeg 9.1
 * can spend ~65 kbps on those tones even at a 24 kbps target. For the
 * emergency tier and both adjacent 64 kbps steps, replay the same broadband
 * noise in both channels so the drop and recovery use identical content. */
static BOOL verify_rates(rdpShadowClient* client, const AUDIO_FORMAT* codec)
{
	RdpsndServerContext* context = client->rdpsnd;
	const BOOL aac = codec->wFormatTag == WAVE_FORMAT_AAC_MS;
	const UINT16 steps[] = { 1, 2, 1, 2, 3, 2, 1 };
	const size_t stereoSteps = 3;
	const size_t count = aac ? ARRAYSIZE(steps) : stereoSteps;
	INT16 pcm[960 * 2];
	BOOL inPlace = TRUE;
	UINT64 stamp = UINT32_MAX - 1000;
	UINT64 anchor = stamp;
	size_t first = wire.packets;
	size_t previous = 0;
	for (size_t step = 0; step < count; step++)
	{
		UINT32 sample = 1;
		const BOOL dualMono = step >= stereoSteps;
		const UINT16 index = steps[step];
		const UINT32 target = context->client_formats[index].nAvgBytesPerSec * 8;
		if (step && !rdpsnd_server_set_bitrate(context, index))
		{
#ifdef WITH_OPUS
			if (!aac)
				return FALSE;
#endif
			/* Wrappers lacking live rate control use the pause-only path. */
			if (step > 1 && inPlace)
				return FALSE;
			inPlace = FALSE;
			if (context->SelectFormat(context, index) != CHANNEL_RC_OK)
				return FALSE;
			anchor = stamp;
			first = wire.packets;
		}
		size_t start = 0, packets = 0;
		for (size_t i = 0; i < 150; i++, stamp += 20)
		{
			if (i == 50)
			{
				start = wire.bytes;
				packets = wire.packets;
			}
			for (int n = 0; n < 960; n++)
			{
				sample = 1664525u * sample + 1013904223u;
				if (dualMono)
				{
					pcm[2 * n] = pcm[2 * n + 1] = (INT16)((int)(sample >> 17) - 16384);
					continue;
				}
				pcm[2 * n] = (INT16)(abs(n % 96 - 48) * 400 - 9600 + (int)(sample >> 27));
				pcm[2 * n + 1] =
				    (INT16)(abs(n % 120 - 60) * 300 - 9000 + (int)((sample >> 16) & 31));
			}
			const size_t prior = wire.packets;
			/* Duplicate and delayed callbacks straddle the 32-bit wrap.
			 * Count emitted packets across live bitrate changes, including
			 * the 20 ms inputs where AAC produces no output. */
			const UINT64 source = stamp - ((i % 3 == 1) ? 20 : 0);
			if (rdpsnd_server_send_samples_at(context, pcm, 960, source) != CHANNEL_RC_OK ||
			    !WTSVirtualChannelManagerCheckFileDescriptor(client->vcm))
				return FALSE;
			const UINT32 expected =
			    aac ? (UINT32)(anchor + (prior - first) * 1024000ULL / codec->nSamplesPerSec)
			        : (UINT32)source;
			if (wire.packets != prior &&
			    (wire.index != (inPlace ? 1 : index) || wire.sourceTime != expected ||
			     wire.block != context->block_no))
				return FALSE;
		}
		const size_t bps = (wire.bytes - start) * 4;
		fprintf(stderr, "speaker %s %u Hz: %u target, %zu payload bit/s (%s, %s)\n",
		        aac ? "AAC" : "Opus", codec->nSamplesPerSec, target, bps,
		        inPlace ? "stable index" : "pause-only", dualMono ? "dual mono" : "stereo");
		if (wire.packets - packets < 80 || wire.packets - packets > 100 || bps < target / 2 ||
		    bps > (aac ? target * 2 : target * 5 / 2) ||
		    (step &&
		     (index > steps[step - 1] ? bps * 10 >= previous * 9 : bps * 9 <= previous * 10)))
			return FALSE;
		previous = bps;
	}
	return TRUE;
}

static BOOL playback(enum outcome result, const AUDIO_FORMAT* codec, BOOL adaptive)
{
	BOOL ok = FALSE;
	freerdp_peer peer = WINPR_C_ARRAY_INIT;
	rdpShadowEncoder encoder = WINPR_C_ARRAY_INIT;
	rdpShadowSubsystem subsystem = WINPR_C_ARRAY_INIT;
	rdpShadowClient client = WINPR_C_ARRAY_INIT;
	AUDIO_FORMAT formats[] = {
		*codec, { WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0, nullptr }, *codec, *codec
	};
	const UINT16 count = codec->wFormatTag == WAVE_FORMAT_AAC_MS ? 4
	                     : codec->wFormatTag == WAVE_FORMAT_OPUS ? 3
	                                                             : 2;
	formats[2].nAvgBytesPerSec /= 2;
	formats[3].nAvgBytesPerSec = 3000;
	subsystem.rdpsndFormats = formats;
	subsystem.nRdpsndFormats = count;
	encoder.adaptive = TRUE;
	encoder.perf.predictive.mode = adaptive ? SHADOW_PREDICT_AUTO : SHADOW_PREDICT_OFF;
	client.encoder = &encoder;
	client.subsystem = &subsystem;
	client.activated = TRUE;
	ZeroMemory(&wire, sizeof(wire));
	peer.ContextSize = sizeof(rdpContext);
	CHECK(freerdp_peer_context_new(&peer));
	peer.SendChannelData = send_channel;
	rdpMcs* mcs = peer.context->rdp->mcs;
	mcs->channelCount = 2;
	mcs->channels[0].ChannelId = DYN_ID;
	mcs->channels[0].joined = TRUE;
	(void)strncpy(mcs->channels[0].Name, DRDYNVC_SVC_CHANNEL_NAME, CHANNEL_NAME_LEN);
	mcs->channels[1].ChannelId = SND_ID;
	mcs->channels[1].joined = TRUE;
	(void)strncpy(mcs->channels[1].Name, RDPSND_CHANNEL_NAME, CHANNEL_NAME_LEN);

	client.vcm = WTSOpenServerA((LPSTR)peer.context);
	CHECK(client.vcm && client.vcm != INVALID_HANDLE_VALUE);
	CHECK(WTSVirtualChannelManagerOpen(client.vcm));
	CHECK(shadow_client_rdpsnd_init(&client) == 1);
	const BYTE caps[] = { 0x50, 0, 1, 0 };
	CHECK(receive(&peer, DYN_ID, caps, sizeof(caps)));
	shadow_client_rdpsnd_tick(&client);
	CHECK(WTSVirtualChannelManagerCheckFileDescriptor(client.vcm));
	CHECK(wire.creates == 1 && wire.formats == 0);
	const BYTE create[] = { 0x10, 1, 0, 0, 0, result == ACCEPT ? 0 : 0x80 };
	if (result == TIMEOUT)
		Sleep(5050);
	else
		CHECK(receive(&peer, DYN_ID, create, sizeof(create)));
	shadow_client_rdpsnd_tick(&client);
	CHECK(WTSVirtualChannelManagerCheckFileDescriptor(client.vcm));
	CHECK(wire.formats == 1 && wire.dynamic == (result == ACCEPT));
	CHECK(negotiate(&peer, formats, count));
	shadow_client_rdpsnd_tick(&client);
	CHECK(client.rdpsnd &&
	      shadow_device_gauge(&encoder.perf.devices, SD_SPEAKER_FORMAT) == codec->wFormatTag);
	CHECK(!shadow_device_gauge(&encoder.perf.devices, SD_SPEAKER_ACTIVE));
	CHECK(client.rdpsnd->src_format->wFormatTag == WAVE_FORMAT_PCM);
	INT16 pcm[960 * 2] = WINPR_C_ARRAY_INIT;
	for (size_t x = 0; x < ARRAYSIZE(pcm); x++)
		pcm[x] = (INT16)((int)(x % 96) * 200 - 9600);
	for (UINT16 i = 0; i < 25; i++)
		CHECK(client.rdpsnd->SendSamples(client.rdpsnd, pcm, 960, i * 20) == CHANNEL_RC_OK);
	CHECK(WTSVirtualChannelManagerCheckFileDescriptor(client.vcm));
	CHECK(wire.packets >= 20 && wire.packets <= 25 &&
	      wire.bytes == shadow_device_counter(&encoder.perf.devices, SD_SPEAKER_BYTES));
	CHECK(shadow_device_gauge(&encoder.perf.devices, SD_SPEAKER_ACTIVE));
	/* Advancing the last-packet age must clear activity without losing the negotiated format. */
	shadow_device_set(&encoder.perf.devices, SD_SPEAKER_ACTIVE, GetTickCount64() - 2000);
	CHECK(!shadow_device_gauge(&encoder.perf.devices, SD_SPEAKER_ACTIVE));
	CHECK(shadow_device_gauge(&encoder.perf.devices, SD_SPEAKER_FORMAT) == codec->wFormatTag);
	if (codec->wFormatTag != WAVE_FORMAT_PCM)
	{
		CHECK(wire.bytes < 8 * sizeof(pcm));
		CHECK(!rdpsnd_server_set_bitrate(client.rdpsnd, 0));
		if (!adaptive)
		{
			/* The peer accepted 24 kbps, but the server started with
			 * adaptive playback off. No low-rate setup should have run. */
			CHECK(!rdpsnd_server_set_bitrate(client.rdpsnd, 3));
			ok = TRUE;
			goto out;
		}
		CHECK(verify_rates(&client, codec));
		CHECK(wire.packets > 256);
		const BYTE confirm[] = { 0x30,       1, SNDC_WAVECONFIRM, 0,
			                     4,          0, (BYTE)wire.stamp, (BYTE)(wire.stamp >> 8),
			                     wire.block, 0 };
		CHECK(receive(&peer, DYN_ID, confirm, sizeof(confirm)));
		shadow_client_rdpsnd_tick(&client);
		CHECK(shadow_device_gauge(&encoder.perf.devices, SD_SPEAKER_CONFIRM_AT));
		if (codec->wFormatTag == WAVE_FORMAT_AAC_MS)
		{
			CHECK(verify_aac_resume(&client, wire.sourceTime + 20ULL, codec->nSamplesPerSec));
			/* Set up a fresh 128/64-only ladder. Emergency preparation
			 * must not happen midstream or survive a codec reset. */
			CHECK(!rdpsnd_server_prepare_bitrate(client.rdpsnd, 3));
			CHECK(client.rdpsnd->SelectFormat(client.rdpsnd, 1) == CHANNEL_RC_OK);
			if (rdpsnd_server_prepare_bitrate(client.rdpsnd, 2))
			{
				CHECK(rdpsnd_server_set_bitrate(client.rdpsnd, 2));
				CHECK(!rdpsnd_server_set_bitrate(client.rdpsnd, 3));
			}
		}
		shadow_client_rdpsnd_failed(&client);
		CHECK(client.rdpsnd &&
		      shadow_device_gauge(&encoder.perf.devices, SD_SPEAKER_FORMAT) == WAVE_FORMAT_PCM);
	}
	else
	{
		CHECK(wire.bytes == sizeof(pcm) * 25 && wire.stamp == 480 && wire.sourceTime == 480);
		CHECK(rdpsnd_server_send_samples_at(client.rdpsnd, pcm, 480, 0x1234fffc) == CHANNEL_RC_OK);
		CHECK(rdpsnd_server_send_samples_at(client.rdpsnd, pcm, 480, 0x12350006) == CHANNEL_RC_OK);
		CHECK(WTSVirtualChannelManagerCheckFileDescriptor(client.vcm));
		CHECK(wire.sourceTime == 0x1234fffc && wire.packets == 26);
	}

	ok = TRUE;
out:
	shadow_client_rdpsnd_uninit(&client);
	if (client.vcm && client.vcm != INVALID_HANDLE_VALUE)
		WTSCloseServer(client.vcm);
	freerdp_peer_context_free(&peer);
	return ok && !shadow_device_gauge(&encoder.perf.devices, SD_SPEAKER_FORMAT) &&
	       !shadow_device_gauge(&encoder.perf.devices, SD_SPEAKER_ACTIVE);
}

int TestShadowAudio(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	const AUDIO_FORMAT aac = { WAVE_FORMAT_AAC_MS, 2, 48000, 16000, 4, 16, 0, nullptr };
	const AUDIO_FORMAT opus = { WAVE_FORMAT_OPUS, 2, 48000, 12000, 1, 16, 0, nullptr };
	const AUDIO_FORMAT pcm = { WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0, nullptr };
	if (!WTSRegisterWtsApiFunctionTable(FreeRDP_InitWtsApi()))
		return -1;
	if (freerdp_dsp_supports_format(&aac, TRUE) &&
	    (!playback(ACCEPT, &aac, TRUE) || !playback(ACCEPT, &aac, FALSE)))
		return -1;
#ifdef WITH_DSP_FFMPEG
	AUDIO_FORMAT aac441 = aac;
	aac441.nSamplesPerSec = 44100;
	if (freerdp_dsp_supports_format(&aac441, TRUE) && !playback(ACCEPT, &aac441, TRUE))
		return -1;
#endif
	if (freerdp_dsp_supports_format(&opus, TRUE) && !playback(ACCEPT, &opus, TRUE))
		return -1;
	return playback(REJECT, &pcm, FALSE) && playback(TIMEOUT, &pcm, FALSE) ? 0 : -1;
}
