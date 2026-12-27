// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <freerdp/config.h>
#include <freerdp/freerdp.h>
#include <freerdp/client/rdpgfx.h>

/* Relay protocol v1. Every packet begins with a LE u32 payload size, excluding
 * the prefix. The opcode byte starts the payload. New operations may add their
 * own fields, without changing the framing of other streams. */
enum
{
	WEB_SIZE = 1,
	WEB_AVC,
	WEB_HEVC,
	WEB_PIXELS,
	WEB_COPY,
	WEB_FILL,
	WEB_CURSOR,
	WEB_END_FRAME,
	WEB_CONNECTED,
	WEB_ERROR,
	WEB_PROGRESSIVE
};

#define WEB_MAX_PACKET (68u * 1024u * 1024u)
#define WEB_AVC_FLAG 1
#define WEB_HEVC_FLAG 2
#define WEB_TILES_FLAG 4

static inline void put16(BYTE* p, UINT16 v)
{
	p[0] = (BYTE)v;
	p[1] = (BYTE)(v >> 8);
}

static inline void put32(BYTE* p, UINT32 v)
{
	put16(p, (UINT16)v);
	put16(p + 2, (UINT16)(v >> 16));
}

static inline BOOL valid_size(UINT32 width, UINT32 height)
{
	return width >= 200 && width <= 8192 && height >= 200 && height <= 8192 &&
	       width * height <= 16777216;
}

BOOL emit(const BYTE* header, size_t headerLen, const void* data, size_t size);
BOOL graphics_open(RdpgfxClientContext* gfx, BYTE flags);
void graphics_close(void);
BOOL graphics_ack(UINT32 id, UINT32 depth);
BOOL graphics_flush(void);
