// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <freerdp/config.h>
#include <freerdp/client/audin.h>
#include <freerdp/client/rdpsnd.h>

// The standalone web endpoint supplies the devices before loading drdynvc.
// No browser symbols are required by other consumers of freerdp-client.
FREERDP_API void web_audin_bind(IAudinDevice* device);
FREERDP_API void web_rdpsnd_bind(rdpsndDevicePlugin* device);
