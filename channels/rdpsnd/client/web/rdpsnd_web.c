// SPDX-License-Identifier: Apache-2.0
#include "audio.h"

static rdpsndDevicePlugin* speaker;

void web_rdpsnd_bind(rdpsndDevicePlugin* device)
{
	speaker = device;
}

FREERDP_ENTRY_POINT(UINT VCAPITYPE web_freerdp_rdpsnd_client_subsystem_entry(
    PFREERDP_RDPSND_DEVICE_ENTRY_POINTS entry))
{
	if (!speaker)
		return ERROR_NOT_SUPPORTED;
	entry->pRegisterRdpsndDevice(entry->rdpsnd, speaker);
	return CHANNEL_RC_OK;
}
