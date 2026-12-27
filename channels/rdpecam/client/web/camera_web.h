// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <freerdp/api.h>
#include <freerdp/channels/rdpecam.h>

/* A web worker or WASM module owns exactly one connection. Zero means no consumer. */
FREERDP_LOCAL UINT32 rdpecam_web_demand(void);
FREERDP_LOCAL BOOL rdpecam_web_submit(UINT32 generation, const BYTE* sample, size_t size);
