// SPDX-License-Identifier: Apache-2.0
// Lazy fallback for browsers without native raw Opus WebCodecs. Each stream
// has an independent, short-lived instance, with no shared microphone state.
#include <emscripten.h>
#include <opus.h>

static OpusEncoder* encoder;
static OpusDecoder* decoder;
static float samples[5760 * 2]; // Stereo, up to 120 ms at 48 kHz.
static unsigned char packet[1275];

EMSCRIPTEN_KEEPALIVE float* pcm(void)
{
	return samples;
}

EMSCRIPTEN_KEEPALIVE unsigned char* encoded(void)
{
	return packet;
}

EMSCRIPTEN_KEEPALIVE int init(int capture)
{
	int err = OPUS_OK;
	if (capture)
	{
		encoder = opus_encoder_create(48000, 1, OPUS_APPLICATION_VOIP, &err);
		if (encoder)
			return opus_encoder_ctl(encoder, OPUS_SET_BITRATE(32000));
	}
	else
		decoder = opus_decoder_create(48000, 2, &err);
	return err;
}

EMSCRIPTEN_KEEPALIVE int encode(void)
{
	return opus_encode_float(encoder, samples, 960, packet, sizeof(packet));
}

EMSCRIPTEN_KEEPALIVE int decode(int size)
{
	if (size <= 0 || size > (int)sizeof(packet))
		return OPUS_BAD_ARG;
	return opus_decode_float(decoder, packet, size, samples, 5760, 0);
}
