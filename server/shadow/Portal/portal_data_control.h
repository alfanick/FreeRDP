/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_PORTAL_DATA_CONTROL_H
#define FREERDP_SHADOW_PORTAL_DATA_CONTROL_H

#include "portal_shadow.h"

/* WLR data-control version 1, ordinary text clipboard only. All protocol
 * methods run on the owner thread. Returned fds go to the clipboard worker. */
typedef struct portal_data_control PortalDataControl;
PortalDataControl* portal_data_control_new(PortalShadow* p);
void portal_data_control_free(PortalDataControl* c);
BOOL portal_data_control_dispatch(PortalDataControl* c);
void portal_data_control_offer(PortalDataControl* c, char* const* mimes);
int portal_data_control_read(PortalDataControl* c, const char* mime);
int portal_data_control_write(PortalDataControl* c, UINT32 serial);
#endif
