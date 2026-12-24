/* Modified by the Console RDP project, 2026. */
/* SPDX-License-Identifier: Apache-2.0 */
#include <stdio.h>
#include <freerdp/config.h>
#include <winpr/crt.h>
#include <winpr/stream.h>

#include <freerdp/codec/audio.h>
#include <freerdp/codec/dsp.h>

/* The filters rdpsnd and audin build from /sound:format: and /microphone:format:, all zero
 * without the option, and the one the resampler builds without a tag. */
static BOOL test_format_compatible(void)
{
	const AUDIO_FORMAT pcm = { .wFormatTag = WAVE_FORMAT_PCM,
		                       .nChannels = 2,
		                       .nSamplesPerSec = 44100,
		                       .nAvgBytesPerSec = 176400,
		                       .nBlockAlign = 4,
		                       .wBitsPerSample = 16 };
	AUDIO_FORMAT alaw = pcm;
	alaw.wFormatTag = WAVE_FORMAT_ALAW;
	AUDIO_FORMAT broken = pcm;
	broken.nSamplesPerSec = 0;

	const AUDIO_FORMAT any = WINPR_C_ARRAY_INIT;
	const AUDIO_FORMAT onlyPcm = { .wFormatTag = WAVE_FORMAT_PCM };
	const AUDIO_FORMAT only48k = { .nSamplesPerSec = 48000 };
	AUDIO_FORMAT noTag = pcm;
	noTag.wFormatTag = WAVE_FORMAT_UNKNOWN;
	noTag.wBitsPerSample = 0;

	BOOL rc = TRUE;
	const struct
	{
		const char* what;
		const AUDIO_FORMAT* with;
		const AUDIO_FORMAT* format;
		BOOL expected;
	} cases[] = {
		{ "no filter, PCM", &any, &pcm, TRUE },
		{ "no filter, A-law", &any, &alaw, TRUE },
		{ "PCM filter, PCM", &onlyPcm, &pcm, TRUE },
		{ "PCM filter, A-law", &onlyPcm, &alaw, FALSE },
		{ "48 kHz filter, 44.1 kHz", &only48k, &pcm, FALSE },
		{ "no tag, same rate", &noTag, &alaw, TRUE },
		{ "same format", &pcm, &pcm, TRUE },
		{ "no filter, no sample rate", &any, &broken, FALSE },
	};
	for (size_t i = 0; i < ARRAYSIZE(cases); i++)
	{
		const BOOL got = audio_format_compatible(cases[i].with, cases[i].format);
		if (got != cases[i].expected)
		{
			(void)fprintf(stderr, "[%s] %s: got %d, expected %d\n", __func__, cases[i].what, got,
			              cases[i].expected);
			rc = FALSE;
		}
	}
	return rc;
}

/* A capture chunk is 20 ms of signed PCM. Each nonempty encode must be a
 * single independently decodable access unit after the WAVE2 header. */
static BOOL check_format(const AUDIO_FORMAT* format)
{
	const UINT16 channels = format->nChannels;
	const AUDIO_FORMAT pcm = { WAVE_FORMAT_PCM, channels, 48000, 96000u * channels,
		                       2u * channels,   16,       0,     nullptr };
	INT16 samples[960 * 2] = WINPR_C_ARRAY_INIT;
	const size_t frameBytes = 2u * channels;
	const size_t chunk = 960 * frameBytes;
	const size_t expected = format->nSamplesPerSec / 2;
	size_t packets = 0;
	size_t frames = 0;
	size_t payload = 0;
	BOOL nonzero = FALSE;
	BOOL rc = FALSE;
	if (!freerdp_dsp_supports_format(format, TRUE) || !freerdp_dsp_supports_format(format, FALSE))
		return TRUE;

	FREERDP_DSP_CONTEXT* encoder = freerdp_dsp_context_new(TRUE);
	FREERDP_DSP_CONTEXT* decoder = freerdp_dsp_context_new(FALSE);
	wStream* encoded = Stream_New(nullptr, 32);
	wStream* decoded = Stream_New(nullptr, 4096);
	if (!encoder || !decoder || !encoded || !decoded ||
	    !freerdp_dsp_context_reset(encoder, format, 960) ||
	    !freerdp_dsp_context_reset(decoder, format, 0))
		goto fail;

	for (size_t x = 0; x < ARRAYSIZE(samples); x++)
		samples[x] = (INT16)((int)(x % (96 * channels)) * 145 - 6900);

	for (size_t x = 0; x < 25; x++)
	{
		Stream_ResetPosition(encoded);
		Stream_Zero(encoded, 16);
		if (!freerdp_dsp_encode(encoder, &pcm, (const BYTE*)samples, chunk, encoded))
			goto fail;
		const size_t size = Stream_GetPosition(encoded) - 16;
		if (!size)
			continue;
		packets++;
		payload += size;
		Stream_ResetPosition(decoded);
		if (!freerdp_dsp_decode(decoder, format, Stream_Buffer(encoded) + 16, size, decoded))
			goto fail;
		const size_t count = Stream_GetPosition(decoded) / frameBytes;
		if (count != (format->wFormatTag == WAVE_FORMAT_AAC_MS ? 1024 : 960))
			goto fail;
		frames += count;
		for (size_t i = 0; i < Stream_GetPosition(decoded); i++)
			nonzero |= Stream_Buffer(decoded)[i] != 0;
	}
	rc = nonzero && (frames <= expected) && ((expected - frames) < 3072) &&
	     (format->wFormatTag == WAVE_FORMAT_PCM ? payload == chunk * 25 : payload < chunk * 8);
fail:
	if (!rc)
		(void)fprintf(
		    stderr, "Audio tag 0x%x %u Hz %u channels: %zu packets, %zu frames, %zu bytes\n",
		    format->wFormatTag, format->nSamplesPerSec, channels, packets, frames, payload);
	Stream_Free(encoded, TRUE);
	Stream_Free(decoded, TRUE);
	freerdp_dsp_context_free(encoder);
	freerdp_dsp_context_free(decoder);
	return rc;
}

int TestFreeRDPCodecAudio(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	if (!test_format_compatible())
		return -1;
	const AUDIO_FORMAT formats[] = {
		{ WAVE_FORMAT_AAC_MS, 2, 48000, 16000, 4, 16, 0, nullptr },
#ifdef WITH_DSP_FFMPEG
		{ WAVE_FORMAT_AAC_MS, 2, 44100, 16000, 4, 16, 0, nullptr },
#endif
		{ WAVE_FORMAT_AAC_MS, 1, 48000, 8000, 2, 16, 0, nullptr },
		{ WAVE_FORMAT_OPUS, 2, 48000, 12000, 1, 16, 0, nullptr },
		{ WAVE_FORMAT_OPUS, 1, 48000, 4000, 1, 16, 0, nullptr },
		{ WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0, nullptr },
	};
	int result = 0;
	for (size_t i = 0; i < ARRAYSIZE(formats); i++)
		if (!check_format(&formats[i]))
			result = -1;
	return result;
}
