/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_PORTAL_INPUT_H
#define FREERDP_SHADOW_PORTAL_INPUT_H

#include "portal_shadow.h"

/* All except disconnect run on the portal owner thread. */
BOOL portal_input_init(PortalShadow* shadow);
int portal_input_fd(PortalShadow* shadow);
BOOL portal_input_dispatch(PortalShadow* shadow);
void portal_input_disconnect(PortalShadow* shadow);
BOOL portal_input_rebind(PortalShadow* head);
BOOL portal_input_center(PortalShadow* head);
void portal_input_set_layout(PortalShadow* shadow, const PortalShadow* head);
void portal_input_uninit(PortalShadow* shadow);

#endif /* FREERDP_SHADOW_PORTAL_INPUT_H */
