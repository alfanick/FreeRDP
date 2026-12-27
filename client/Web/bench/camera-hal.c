// SPDX-License-Identifier: Apache-2.0
// Standalone Linux smoke after bash client/Web/build-host.sh. For a GCC build,
// omit -flto=thin -fuse-ld=lld. No display, relay, credentials, camera or network.
// b=build-web/host
// cc -flto=thin -fuse-ld=lld -Iwinpr/include -I"$b"/winpr/include -I"$b"/include -Iinclude -I"$b" \
//   client/Web/bench/camera-hal.c "$b"/client/common/libfreerdp-client3.a \
//   "$b"/channels/rdpsnd/common/librdpsnd-common.a "$b"/libfreerdp/libfreerdp3.a \
//   "$b"/winpr/libwinpr/libwinpr3.a -pthread -lz -lssl -lcrypto -ldl -lm -lsystemd \
//   -o "$b"/camera-test && "$b"/camera-test
#include <assert.h>
#include <freerdp/addin.h>
#include <freerdp/client/channels.h>
#include "../camera.c" /* reuse the synthetic samples and queue bounds */

static IWTSPlugin* plugin;
static IWTSListenerCallback* listener[2];
static IWTSVirtualChannelCallback* channel[2];
static const ADDIN_ARGV* args;
static BOOL avc;
static BYTE reply[1024];
static size_t length;
static UINT32 generation, acknowledged;
static BOOL keyRequired;

BOOL web_device_camera_avc(void)
{
	return avc;
}

BOOL web_device_send(BYTE op, UINT32 id, const void* data, size_t size)
{
	const BYTE* b = data;
	assert(id);
	if (op == START)
	{
		assert(!generation && size == 1 &&
		       b[0] == (avc ? CAM_MEDIA_FORMAT_H264 : CAM_MEDIA_FORMAT_MJPG));
		generation = id;
	}
	else if (op == STOP)
	{
		assert(id == generation && !size);
		generation = 0;
	}
	else
	{
		assert(op == ACK && id == generation && size == 5 && !b[1] && !b[2] && !b[3]);
		acknowledged = b[0];
		keyRequired = b[4];
	}
	return TRUE;
}

static UINT bind_plugin(WINPR_ATTR_UNUSED IDRDYNVC_ENTRY_POINTS* ep, const char* name,
                        IWTSPlugin* p)
{
	assert(!plugin && !strcmp(name, RDPECAM_CHANNEL_NAME));
	plugin = p;
	return CHANNEL_RC_OK;
}

static IWTSPlugin* find_plugin(WINPR_ATTR_UNUSED IDRDYNVC_ENTRY_POINTS* ep,
                               WINPR_ATTR_UNUSED const char* name)
{
	return plugin;
}

static const ADDIN_ARGV* arguments(WINPR_ATTR_UNUSED IDRDYNVC_ENTRY_POINTS* ep)
{
	return args;
}

static UINT listen_channel(WINPR_ATTR_UNUSED IWTSVirtualChannelManager* mgr, const char* name,
                           WINPR_ATTR_UNUSED ULONG flags, IWTSListenerCallback* cb,
                           WINPR_ATTR_UNUSED IWTSListener** out)
{
	assert(!strcmp(name, RDPECAM_CONTROL_DVC_CHANNEL_NAME) ||
	       !strcmp(name, "RDCamera_Device_web0"));
	listener[!!strcmp(name, RDPECAM_CONTROL_DVC_CHANNEL_NAME)] = cb;
	return CHANNEL_RC_OK;
}

static UINT write_channel(WINPR_ATTR_UNUSED IWTSVirtualChannel* c, ULONG n, const BYTE* bytes,
                          WINPR_ATTR_UNUSED void* reserved)
{
	assert(n <= sizeof(reply));
	memcpy(reply, bytes, n);
	length = n;
	return CHANNEL_RC_OK;
}

static UINT32 channel_id(WINPR_ATTR_UNUSED IWTSVirtualChannel* c)
{
	return 42;
}

static void request(BYTE code, const void* data, size_t n)
{
	BYTE packet[64] = { 2, code };
	assert(n <= sizeof(packet) - 2);
	if (n)
		memcpy(packet + 2, data, n);
	wStream temp = { 0 };
	wStream* s = Stream_StaticInit(&temp, packet, n + 2);
	length = 0;
	IWTSVirtualChannelCallback* c = channel[code != CAM_MSG_ID_SelectVersionResponse];
	assert(c->OnDataReceived(c, s) == CHANNEL_RC_OK);
}

static void run_test(void)
{
	rdpContext ctx = { .settings = freerdp_settings_new(0) };
	assert(ctx.settings && web_camera_load(&ctx));
	args = freerdp_dynamic_channel_collection_find(ctx.settings, RDPECAM_CHANNEL_NAME);
	assert(args && args->argc == 3);
	IDRDYNVC_ENTRY_POINTS ep = { .RegisterPlugin = bind_plugin,
		                         .GetPlugin = find_plugin,
		                         .GetPluginData = arguments };
	IWTSVirtualChannelManager manager = { .CreateListener = listen_channel,
		                                  .GetChannelId = channel_id };
	IWTSVirtualChannel transport = { .Write = write_channel };
	PVIRTUALCHANNELENTRY fn = freerdp_channels_load_static_addin_entry(
	    RDPECAM_CHANNEL_NAME, NULL, NULL, FREERDP_ADDIN_CHANNEL_DYNAMIC);
	assert(fn && WINPR_FUNC_PTR_CAST(fn, PDVC_PLUGIN_ENTRY)(&ep) == CHANNEL_RC_OK);
	assert(plugin && plugin->Initialize(plugin, &manager) == CHANNEL_RC_OK);
	for (int i = 0; i < 2; i++)
	{
		assert(listener[i] &&
		       listener[i]->OnNewChannelConnection(listener[i], &transport, NULL, NULL,
		                                           &channel[i]) == CHANNEL_RC_OK);
		assert(channel[i]->OnOpen(channel[i]) == CHANNEL_RC_OK);
		if (!i)
			request(CAM_MSG_ID_SelectVersionResponse, NULL, 0);
	}
	const BYTE index = 0;
	request(CAM_MSG_ID_ActivateDeviceRequest, NULL, 0);
	request(CAM_MSG_ID_StreamListRequest, NULL, 0);
	request(CAM_MSG_ID_MediaTypeListRequest, &index, 1);
	assert(length == 28 && reply[2] == (avc ? CAM_MEDIA_FORMAT_H264 : CAM_MEDIA_FORMAT_MJPG));
	BYTE start[27] = { 0 };
	memcpy(start + 1, reply + 2, 26);
	web_camera_tick();
	assert(!generation);
	request(CAM_MSG_ID_StartStreamsRequest, start, sizeof(start));
	request(CAM_MSG_ID_SampleRequest, &index, 1);
	web_camera_tick();
	const UINT32 id = generation;
	assert(id && length > 3 && reply[1] == CAM_MSG_ID_SampleResponse);
	const size_t n = length - 3;
	BYTE frame[1024] = { 1 };
	memcpy(frame + 4, reply + 3, n);
	acknowledged = 0;
	web_camera_receive(FRAME, id, frame, n + 4);
	web_camera_tick();
	assert(!acknowledged); // no server credit
	request(CAM_MSG_ID_SampleRequest, &index, 1);
	web_camera_tick();
	assert(acknowledged == 1 && !keyRequired && length == n + 3 &&
	       !memcmp(reply + 3, frame + 4, n));
	frame[0] = 2;
	web_camera_receive(FRAME, id, frame, 5); // malformed
	web_camera_tick();
	assert(acknowledged == 2 && keyRequired);
	for (BYTE i = 3; i < 12; ++i)
	{
		frame[0] = i;
		web_camera_receive(FRAME, id, frame, n + 4);
		assert(camera.count <= 6 && camera.bytes <= MAX_UPLOAD);
	}
	web_camera_receive(PAUSE_CAMERA, id, NULL, 0);
	assert(!camera.count && !camera.bytes);
	request(CAM_MSG_ID_StopStreamsRequest, NULL, 0);
	web_camera_tick();
	assert(!generation);
	request(CAM_MSG_ID_StartStreamsRequest, start, sizeof(start));
	web_camera_tick();
	assert(generation && generation != id);
	web_camera_receive(FRAME, id, frame, n + 4);
	assert(!camera.count);
	assert(channel[1]->OnClose(channel[1]) == CHANNEL_RC_OK);
	assert(channel[0]->OnClose(channel[0]) == CHANNEL_RC_OK);
	web_camera_tick();
	assert(!generation);
	web_camera_stop();
	assert(plugin->Terminated(plugin) == CHANNEL_RC_OK);
	plugin = NULL;
	freerdp_settings_free(ctx.settings);
}

int main(void)
{
	assert(freerdp_register_addin_provider(freerdp_channels_load_static_addin_entry, 0) ==
	       CHANNEL_RC_OK);
	run_test();
	avc = TRUE;
	run_test();
	puts("Web RDPECAM MJPEG and AVC passed");
	return 0;
}
