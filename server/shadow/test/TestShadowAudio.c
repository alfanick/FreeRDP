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
	wire.packets++;
	wire.bytes += n - 16;
	return TRUE;
}

static BOOL negotiate(freerdp_peer* peer, const AUDIO_FORMAT* formats)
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
	Stream_Write_UINT16(s, 20 + 18 * 2);
	Stream_Write_UINT32(s, 1);
	Stream_Zero(s, 10);
	Stream_Write_UINT16(s, 2);
	Stream_Write_UINT8(s, 0);
	Stream_Write_UINT16(s, 8);
	Stream_Write_UINT8(s, 0);
	/* Return PCM first. The server should still select its compressed offer. */
	if (!audio_format_write(s, &formats[1]) || !audio_format_write(s, &formats[0]) ||
	    !receive(peer, id, data, Stream_GetPosition(s)))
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

static BOOL playback(enum outcome result, const AUDIO_FORMAT* codec)
{
	BOOL ok = FALSE;
	freerdp_peer peer = WINPR_C_ARRAY_INIT;
	rdpShadowEncoder encoder = WINPR_C_ARRAY_INIT;
	rdpShadowSubsystem subsystem = WINPR_C_ARRAY_INIT;
	rdpShadowClient client = WINPR_C_ARRAY_INIT;
	AUDIO_FORMAT formats[] = { *codec, { WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0, nullptr } };
	subsystem.rdpsndFormats = formats;
	subsystem.nRdpsndFormats = ARRAYSIZE(formats);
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
	CHECK(negotiate(&peer, formats));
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
		shadow_client_rdpsnd_failed(&client);
		CHECK(client.rdpsnd &&
		      shadow_device_gauge(&encoder.perf.devices, SD_SPEAKER_FORMAT) == WAVE_FORMAT_PCM);
	}
	else
		CHECK(wire.bytes == sizeof(pcm) * 25);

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
	if (freerdp_dsp_supports_format(&aac, TRUE) && !playback(ACCEPT, &aac))
		return -1;
	if (freerdp_dsp_supports_format(&opus, TRUE) && !playback(ACCEPT, &opus))
		return -1;
	return playback(REJECT, &pcm) && playback(TIMEOUT, &pcm) ? 0 : -1;
}
