/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_PEN_H
#define FREERDP_SHADOW_PEN_H

#include <freerdp/server/shadow.h>
#include <freerdp/codec/rfx.h>

#define SHADOW_PEN_TAIL_MS 150u
#define SHADOW_PEN_BATCH 12u

typedef struct
{
	UINT64 time;
	UINT16 x, y;
	BOOL ink, join;
} ShadowPenPoint;

typedef struct
{
	ShadowPenPoint points[64]; /* Newest first. These are hints, never an input queue. */
	size_t count;
	LONG generation;
} ShadowPenPath;

typedef struct
{
	UINT32 ms[128];
	UINT64 count;
} ShadowPenLatency;

typedef struct
{
	/* Shared with the RDPEI worker under client->lock. */
	ShadowPenPath path;
	/* Worker-owned. The pressure itself never leaves the input path. */
	BOOL havePressure;
	UINT32 lastPressure;

	/* Peer-owned. Predictor mode changes must not discard a stroke. */
	UINT64 frameInput, measured, nextFrame;
	UINT16 frameTiles;
	UINT64 ackStart[64];
	ShadowPenLatency captureLatency, frameLatency, ackLatency;
} ShadowPen;

BOOL shadow_pen_record(rdpShadowClient* client, ShadowPenPoint point, UINT32 pressure,
                       LONG generation);
void shadow_pen_reset(rdpShadowClient* client);
BOOL shadow_pen_active(rdpShadowEncoder* e, UINT64 now);
UINT16 shadow_pen_plan(rdpShadowEncoder* e, const BYTE* data, const RECTANGLE_16* damage,
                       UINT64 now, RFX_RECT** tiles, BOOL* remaining);
void shadow_pen_sent(rdpShadowEncoder* e, UINT64 now);
void shadow_pen_ack(rdpShadowEncoder* e, UINT32 id, UINT64 now);
int shadow_pen_status(char* dst, size_t capacity, rdpShadowEncoder* e);

#endif
