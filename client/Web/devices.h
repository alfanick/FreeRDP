// SPDX-License-Identifier: Apache-2.0
/* Shared browser redirection endpoints. One RDP connection per worker. */
#pragma once

#include <freerdp/config.h>
#include <freerdp/freerdp.h>

#define WEB_DEVICES 8u
#define WEB_CAMERA_AVC 16u

BOOL web_devices_load(rdpContext* ctx, BYTE flags);
void web_devices_channel(const char* name, void* iface);
void web_devices_tick(void);
void web_devices_stop(void);
BOOL web_device_send(BYTE op, UINT32 id, const void* data, size_t size);
BOOL web_device_camera_avc(void);
BOOL web_load_static(rdpContext* ctx, const char* name);
void web_clipboard_channel(void* iface);

BOOL web_audio_load(rdpContext* ctx);
void web_audio_receive(BYTE op, UINT32 id, const BYTE* data, size_t size);
void web_audio_tick(void);
void web_audio_stop(void);

BOOL web_camera_load(rdpContext* ctx);
void web_camera_receive(BYTE op, UINT32 id, const BYTE* data, size_t size);
void web_camera_tick(void);
void web_camera_stop(void);

BOOL web_clipboard_load(rdpContext* ctx);
void web_clipboard_receive(BYTE op, UINT32 id, const BYTE* data, size_t size);
void web_clipboard_tick(void);
void web_clipboard_stop(void);
