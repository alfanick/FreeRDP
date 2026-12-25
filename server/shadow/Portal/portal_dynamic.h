/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_PORTAL_DYNAMIC_H
#define FREERDP_SHADOW_PORTAL_DYNAMIC_H
#include "portal_shadow.h"

BOOL portal_dynamic_init(PortalShadow* p);
void portal_dynamic_uninit(PortalShadow* p);
void portal_dynamic_process(PortalShadow* p);
void portal_dynamic_shutdown(PortalShadow* p);
#endif
