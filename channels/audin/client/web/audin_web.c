// SPDX-License-Identifier: Apache-2.0
#include "audio.h"

static IAudinDevice* microphone;

void web_audin_bind(IAudinDevice* device)
{
	microphone = device;
}

FREERDP_ENTRY_POINT(UINT VCAPITYPE web_freerdp_audin_client_subsystem_entry(
    PFREERDP_AUDIN_DEVICE_ENTRY_POINTS entry))
{
	if (!microphone)
		return ERROR_NOT_SUPPORTED;
	return entry->pRegisterAudinDevice(entry->plugin, microphone);
}
