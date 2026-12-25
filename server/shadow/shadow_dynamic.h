/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_DYNAMIC_H
#define FREERDP_SHADOW_DYNAMIC_H

#include <freerdp/server/shadow.h>

/* Both phases block absolute input. Only the first blocks frame delivery. */
enum
{
	SHADOW_LAYOUT_STABLE = 0,
	SHADOW_LAYOUT_APPLYING,
	SHADOW_LAYOUT_REPAINT
};

typedef struct
{
	UINT32 width, height;
	UINT32 orientation, appliedWidth, appliedHeight, graphicsWidth, graphicsHeight;
	UINT64 layouts, duplicates, firstFrameMs;
	UINT64 elapsed, changes, fallbacks, failures;
	BOOL listening, exact, aligned, pending, grace, failed;
	const char* reason;
} ShadowDynamicStats;

void shadow_dynamic_start(rdpShadowServer* server);
DWORD shadow_dynamic_events(rdpShadowServer* server, HANDLE* events, DWORD available);
DWORD shadow_dynamic_timeout(rdpShadowServer* server);
void shadow_dynamic_dispatch(rdpShadowServer* server, DWORD index);
void shadow_dynamic_stop(rdpShadowServer* server);
void shadow_dynamic_capture(rdpShadowClient* client);
BOOL shadow_dynamic_connect(rdpShadowClient* client);
BOOL shadow_dynamic_layout(rdpShadowClient* client, UINT32 width, UINT32 height,
                           UINT32 orientation);
void shadow_dynamic_frame(rdpShadowClient* client, LONG generation, UINT32 width, UINT32 height);
void shadow_dynamic_disconnect(rdpShadowClient* client);
ShadowDynamicStats shadow_dynamic_stats(const rdpShadowServer* server);
#endif
