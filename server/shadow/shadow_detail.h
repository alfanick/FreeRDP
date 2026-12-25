/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_DETAIL_H
#define FREERDP_SHADOW_DETAIL_H
#include "shadow_encoder.h"

BOOL shadow_detail_filter(rdpShadowEncoder* e, RDPGFX_SURFACE_COMMAND* cmd, const BYTE* data,
                          UINT32 stride, RFX_RECT* tiles, UINT16* count, UINT32 level,
                          BOOL progressive, BOOL moved);
void shadow_detail_avc(rdpShadowEncoder* e, const BYTE* src, UINT32 stride,
                       const RDPGFX_SURFACE_COMMAND* cmd, const RECTANGLE_16* damage);
void shadow_detail_copy(rdpShadowEncoder* e, const RDPGFX_SURFACE_TO_SURFACE_PDU* move);
void shadow_detail_cancel(ShadowPerformance* p);
void shadow_detail_transition(ShadowPerformance* p, UINT64 now);
BOOL shadow_detail_idle(rdpShadowEncoder* e);
#endif
