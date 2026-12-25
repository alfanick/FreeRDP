/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_DYNAMIC_H
#define FREERDP_SHADOW_DYNAMIC_H

#include <freerdp/server/shadow.h>

typedef struct
{
	UINT32 width, height;
	UINT64 elapsed, changes, fallbacks, failures;
	BOOL listening, exact, pending, grace, failed;
	const char* reason;
} ShadowDynamicStats;

void shadow_dynamic_start(rdpShadowServer* server);
DWORD shadow_dynamic_events(rdpShadowServer* server, HANDLE* events, DWORD available);
DWORD shadow_dynamic_timeout(rdpShadowServer* server);
void shadow_dynamic_dispatch(rdpShadowServer* server, DWORD index);
void shadow_dynamic_stop(rdpShadowServer* server);
void shadow_dynamic_capture(rdpShadowClient* client);
BOOL shadow_dynamic_connect(rdpShadowClient* client);
BOOL shadow_dynamic_resize(rdpShadowClient* client, UINT32 width, UINT32 height);
void shadow_dynamic_disconnect(rdpShadowClient* client);
ShadowDynamicStats shadow_dynamic_stats(const rdpShadowServer* server);
#endif
