/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_ACTIVITY_H
#define FREERDP_SHADOW_ACTIVITY_H

#include "shadow_telemetry.h"
#include <freerdp/codec/rfx.h>
#include <string.h>

typedef struct
{
	UINT64 changed, lastPen;
	BYTE motion, ui, exact, fill;
} ShadowRegion;

typedef struct
{
	ShadowRegion* regions;
	size_t count, cursor;
	UINT32 columns;
	BYTE* filtered;
	size_t capacity;
	RECTANGLE_16 focus, anchor;
	/* Screen-local bounds for embedded pointers. The previous position is
	 * the last one delivered, even if several captures were skipped. */
	RECTANGLE_16 pointer, sentPointer;
	UINT64 pointerGeneration, sentGeneration;
	UINT64 pointerWake, pointerInput, pointerSent, lastScene;
	UINT16 pointerTiles;
	BOOL pointerOnly;
	UINT64 captured, key, lastKey, wake, scrollUntil, streamUntil, nextBulk, videoUntil;
	UINT64 lastHeavy, nextDetail, nextImage, lastStep;
	UINT32 heavy, scale, videoFps, stable, pendingText, pendingImage;
	UINT32 bulkIndex;
	BOOL urgent, remaining, bypass;
	UINT64 ackStart[64];
	UINT32 ackId[64];
	UINT64 interactiveBytes, interactiveFrames, analyzed, copiedPixels, mediaFrames, pointerFrames;
	ShadowLatency inputLatency, responseLatency, detailLatency, analysisLatency;
} ShadowActivity;

static inline BOOL shadow_solid_tile(const BYTE* src, UINT32 stride, UINT32 w, UINT32 h)
{
	if (w > 1 && memcmp(src, src + 4, 4 * (w - 1)))
		return FALSE;
	for (size_t y = 1; y < h; y++)
		if (memcmp(src, src + y * stride, w * 4))
			return FALSE;
	return TRUE;
}

const char* shadow_activity_name(const ShadowActivity* a, UINT64 now);
void shadow_activity_clear(ShadowActivity* a);
void shadow_activity_pause(ShadowActivity* a);
BOOL shadow_activity_grid(ShadowActivity* a, UINT32 width, UINT32 height);
void shadow_activity_observe(rdpShadowEncoder* e, const BYTE* src, UINT32 step,
                             const RFX_RECT* tiles, UINT16 count, BOOL moved);
const BYTE* shadow_activity_filter(rdpShadowEncoder* e, const BYTE* src, UINT32 step,
                                   const RFX_RECT* tiles, UINT16 count);
UINT16 shadow_activity_select(rdpShadowEncoder* e, RFX_RECT* tiles, UINT16 count, BOOL moved);
UINT16 shadow_activity_pointer(ShadowActivity* a, RFX_RECT* tiles, UINT16 count, UINT16 prefix);
void shadow_activity_feedback(rdpShadowEncoder* e, UINT64 bytes, UINT64 now);
#endif
