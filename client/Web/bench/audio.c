// SPDX-License-Identifier: Apache-2.0
// Standalone exercise of the web addins, using a generated host config header.
// cc -std=gnu11 -pthread -Iinclude -Iwinpr/include -Ibuild-web/host/include \
//   -Ibuild-web/host/winpr/include -Iclient/Web client/Web/{bench/,}audio.c \
//   channels/{audin,rdpsnd}/client/web/*.c -o /tmp/test-web-audio && /tmp/test-web-audio
#include "audio.h"
#include "devices.h"
#include <freerdp/client/cmdline.h>
#include <assert.h>
#include <string.h>

extern UINT
    VCAPITYPE web_freerdp_rdpsnd_client_subsystem_entry(PFREERDP_RDPSND_DEVICE_ENTRY_POINTS);
extern UINT VCAPITYPE web_freerdp_audin_client_subsystem_entry(PFREERDP_AUDIN_DEVICE_ENTRY_POINTS);

static rdpsndDevicePlugin* speaker;
static IAudinDevice* mic;
static UINT32 channels, lastId, written, voices;
static BYTE lastOp;
static BOOL full;
static const BYTE packet[] = { 0xf8, 0xff, 0xfe };

BOOL freerdp_settings_set_bool(WINPR_ATTR_UNUSED rdpSettings* settings,
                               FreeRDP_Settings_Keys_Bool key, BOOL enabled)
{
	return enabled && (key == FreeRDP_AudioPlayback || key == FreeRDP_AudioCapture);
}

BOOL freerdp_client_add_dynamic_channel(WINPR_ATTR_UNUSED rdpSettings* settings, size_t count,
                                        const char* const* args)
{
	assert(count >= 5 && !strcmp(args[1], "sys:web") && !strcmp(args[2], "format:0x704F"));
	assert(!strcmp(args[3], "rate:48000"));
	if (!strcmp(args[0], "audin"))
	{
		assert(!strcmp(args[4], "channel:1"));
		channels |= 1;
	}
	else
	{
		assert(!strcmp(args[0], "rdpsnd") && !strcmp(args[4], "channel:2"));
		assert(count == 6 && !strcmp(args[5], "quality:dynamic"));
		channels |= 2;
	}
	return TRUE;
}

BOOL web_device_send(BYTE op, UINT32 id, const void* data, size_t size)
{
	if (full)
		return FALSE;
	if (op == 3)
		assert(data && size == sizeof(packet) && !memcmp(data, packet, size));
	else
		assert((op == 4 || op == 5) && !data && !size);
	++written;
	lastOp = op;
	lastId = id;
	return TRUE;
}

static void output(WINPR_ATTR_UNUSED rdpsndPlugin* plugin, rdpsndDevicePlugin* device)
{
	speaker = device;
}

static UINT input(WINPR_ATTR_UNUSED IWTSPlugin* plugin, IAudinDevice* device)
{
	mic = device;
	return CHANNEL_RC_OK;
}

static UINT receive(const AUDIO_FORMAT* format, const BYTE* data, size_t size, void* user)
{
	assert(format->wFormatTag == WAVE_FORMAT_OPUS && format->nChannels == 1);
	assert(user == mic && size == sizeof(packet) && !memcmp(data, packet, size));
	voices++;
	return CHANNEL_RC_OK;
}

int main(void)
{
	rdpContext ctx = { 0 };
	assert(web_audio_load(&ctx) && channels == 3);
	FREERDP_RDPSND_DEVICE_ENTRY_POINTS play = { .pRegisterRdpsndDevice = output };
	FREERDP_AUDIN_DEVICE_ENTRY_POINTS record = { .pRegisterAudinDevice = input };
	assert(web_freerdp_rdpsnd_client_subsystem_entry(&play) == CHANNEL_RC_OK);
	assert(web_freerdp_audin_client_subsystem_entry(&record) == CHANNEL_RC_OK);
	AUDIO_FORMAT stereo = { WAVE_FORMAT_OPUS, 2, 48000, 12000, 1, 16, 0, NULL };
	AUDIO_FORMAT mono = { WAVE_FORMAT_OPUS, 1, 48000, 4000, 1, 16, 0, NULL };
	assert(!speaker->FormatSupported(speaker, &mono) && !mic->FormatSupported(mic, &stereo));
	assert(speaker->Open(speaker, &stereo, 0));
	assert(!speaker->PlayEx(speaker, &stereo, packet, sizeof(packet)) && !written);
	web_audio_receive(1, 42, NULL, 0);
	web_audio_receive(2, 41, NULL, 0);
	assert(!speaker->PlayEx(speaker, &stereo, packet, sizeof(packet)));
	assert(written == 1 && lastOp == 3 && lastId == 42);
	web_audio_receive(2, 42, NULL, 0);
	assert(!speaker->PlayEx(speaker, &stereo, packet, sizeof(packet)) && written == 1);

	assert(!mic->SetFormat(mic, &mono, 960));
	web_audio_tick();
	assert(written == 1); // No prompt during initial format discovery.
	assert(!mic->Open(mic, receive, mic));
	full = TRUE;
	web_audio_tick();
	assert(written == 1);
	full = FALSE;
	web_audio_tick();
	assert(written == 2 && lastOp == 4 && lastId);
	const UINT32 first = lastId;
	web_audio_receive(6, first, packet, sizeof(packet));
	web_audio_receive(6, first, packet, 1276);
	assert(voices == 1);
	assert(!mic->Close(mic) && !mic->Open(mic, receive, mic));
	web_audio_receive(6, first, packet, sizeof(packet));
	web_audio_tick();
	assert(written == 4 && lastOp == 4 && lastId != first && voices == 1);
	const UINT32 second = lastId;
	web_audio_receive(7, first, NULL, 0);
	web_audio_receive(6, second, packet, sizeof(packet));
	assert(voices == 2);
	web_audio_receive(7, second, NULL, 0);
	web_audio_receive(6, second, packet, sizeof(packet));
	web_audio_tick();
	assert(written == 5 && lastOp == 5 && lastId == second && voices == 2);
	web_audio_stop();
	assert(!mic->Close(mic) && !mic->Open(mic, receive, mic));
	web_audio_tick();
	assert(written == 5);
	return 0;
}
