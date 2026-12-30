/* Modified by the Console RDP project, 2026. */
/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 *
 * Copyright 2026 Caomengxuan Cao <114896873+caomengxuan666@users.noreply.github.com>
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <freerdp/config.h>

#include <winpr/crt.h>
#include <winpr/assert.h>

#include <freerdp/log.h>

#include "shadow.h"
#include "shadow_encoder.h"
#include "shadow_rfx_dirty.h"

#define TAG SERVER_TAG("shadow.rfx_dirty")

#define RFX_TILE_SIZE 64ul

/* The RFX context is fixed to BGRX32 (validated by shadow_client_send_rfx) */
#define RFX_BYTES_PER_PIXEL 4ul

/* Telemetry counters shared by all client send threads (observation only,
 * racy reads are tolerated) */
static UINT64 sFrames = 0;
static UINT64 sTilesSeen = 0;
static UINT64 sTilesSent = 0;
static UINT64 sEmptyFrames = 0;
static UINT64 sWireBytes = 0;

void shadow_rfx_invalidate_snapshot(rdpShadowEncoder* encoder)
{
	WINPR_ASSERT(encoder);

	free(encoder->gfxSnapshot);
	encoder->gfxSnapshot = nullptr;
	free(encoder->gfxTileEncoded);
	encoder->gfxTileEncoded = nullptr;
	encoder->gfxSnapshotWidth = 0;
	encoder->gfxSnapshotHeight = 0;
	encoder->gfxSnapshotStep = 0;
	encoder->gfxSnapshotValid = FALSE;
}

static BOOL shadow_rfx_snapshot_ensure(rdpShadowEncoder* encoder, UINT16 width, UINT16 height,
                                       UINT32 step)
{
	WINPR_ASSERT(encoder);

	if (encoder->gfxSnapshotValid && (encoder->gfxSnapshotWidth == width) &&
	    (encoder->gfxSnapshotHeight == height) && (encoder->gfxSnapshotStep == step))
		return TRUE;

	shadow_rfx_invalidate_snapshot(encoder);

	if (width == 0 || height == 0 || step == 0)
	{
		WLog_WARN(TAG, "invalid snapshot geometry (%" PRIu16 "x%" PRIu16 " step=%" PRIu32 ")",
		          width, height, step);
		return FALSE;
	}
	if (step > SIZE_MAX / height)
	{
		WLog_WARN(TAG, "snapshot size overflows SIZE_MAX (%" PRIu32 "x%" PRIu16 ")", step, height);
		return FALSE;
	}

	const UINT32 gridW = (width + RFX_TILE_SIZE - 1) / RFX_TILE_SIZE;
	const UINT32 gridH = (height + RFX_TILE_SIZE - 1) / RFX_TILE_SIZE;

	encoder->gfxSnapshot = calloc(height, step);
	encoder->gfxTileEncoded = calloc(gridW, gridH * sizeof(BOOL));

	if (!encoder->gfxSnapshot || !encoder->gfxTileEncoded)
	{
		WLog_WARN(TAG, "snapshot alloc failed (%ux%u step=%" PRIu32 ")", width, height, step);
		shadow_rfx_invalidate_snapshot(encoder);
		return FALSE;
	}

	encoder->gfxSnapshotWidth = width;
	encoder->gfxSnapshotHeight = height;
	encoder->gfxSnapshotStep = step;
	encoder->gfxSnapshotValid = TRUE;
	return TRUE;
}

/* A shift is a source offset relative to a destination, never the reverse.
 * Only use the samples to find a candidate. The caller still plans every
 * damaged tile against the result of the copy, including the exposed edge. */
#define MOVE_LIMIT 512
#define MOVE_GRID 128

static const BYTE* shadow_rfx_pixel(const BYTE* data, UINT32 step, int x, int y)
{
	return data + (size_t)y * step + (size_t)x * RFX_BYTES_PER_PIXEL;
}

static BOOL shadow_rfx_find_shift(const BYTE* data, const BYTE* previous, UINT32 step,
                                  const RECTANGLE_16* rect, int* dx, int* dy)
{
	/* Sample changed, textured strips at staggered positions to avoid
	 * voting for blank space or always hitting the gaps between text lines. */
	UINT16 votes[2][2 * MOVE_LIMIT + 1] = { 0 };
	int best = 0;
	int probes = 0;
	const int width = rect->right - rect->left;
	const int height = rect->bottom - rect->top;
	const int maxX = MIN(MOVE_LIMIT, width / 2);
	const int maxY = MIN(MOVE_LIMIT, height / 2);
	for (int i = 0; i < 256 && probes < 64; i++)
	{
		const int x = rect->left + (i * 73 % 256) * (width - 16) / 256;
		const int y = rect->top + (i * 137 % 256) * height / 256;
		const BYTE* now = shadow_rfx_pixel(data, step, x, y);
		if (!memcmp(now, shadow_rfx_pixel(previous, step, x, y), 64))
			continue;
		if (!memcmp(now, now + 4, 60) &&
		    (y + 1 == rect->bottom || !memcmp(now, now + step, 64)))
			continue;
		probes++;
		for (int axis = 0; axis < 2; axis++)
		{
			const int start = axis ? MAX(-maxY, rect->top - y) : MAX(-maxX, rect->left - x);
			const int end = axis ? MIN(maxY, rect->bottom - y - 1) : MIN(maxX, rect->right - x - 16);
			for (int d = start; d <= end; d++)
			{
				const int sx = axis ? x : x + d;
				const int sy = axis ? y + d : y;
				if (d == 0 || memcmp(now, shadow_rfx_pixel(previous, step, sx, sy), 64))
					continue;
				const int n = ++votes[axis][d + MOVE_LIMIT];
				if (n > best || (n == best && abs(d) < abs(*dx + *dy)))
				{
					best = n;
					*dx = axis ? 0 : d;
					*dy = axis ? d : 0;
				}
			}
		}
		/* A strong early consensus avoids searching up to 64 strips for
		 * the common case of a single large scroll. */
		if (best >= 8 && best * 4 >= probes * 3)
			return TRUE;
	}
	return best >= 3 && best * 4 >= probes;
}

BOOL shadow_rfx_seed(rdpShadowEncoder* e, const BYTE* src, UINT32 step, UINT16 width, UINT16 height)
{
	if (!src || step < 4u * width || !shadow_rfx_snapshot_ensure(e, width, height, step))
		return FALSE;
	memcpy(e->gfxSnapshot, src, (size_t)step * height);
	const size_t n = ((width + 63u) / 64) * ((height + 63u) / 64);
	for (size_t i = 0; i < n; i++)
		e->gfxTileEncoded[i] = TRUE;
	return TRUE;
}

BOOL shadow_rfx_is_scroll(const BYTE* data, const BYTE* previous, UINT32 step,
                          const RECTANGLE_16* damage)
{
	int dx = 0, dy = 0;
	return damage && damage->right - damage->left >= 128 && damage->bottom - damage->top >= 128 &&
	       shadow_rfx_find_shift(data, previous, step, damage, &dx, &dy);
}

/* Estimate the benefit from three spaced scanlines per tile. A mismatch
 * costs one, a likely saved tile earns one and a blank background is neutral.
 * This only chooses the copy rectangle. shadow_rfx_plan_tiles still verifies
 * each candidate tile against the post-copy snapshot. */
static int shadow_rfx_move_score(const BYTE* data, const BYTE* previous, UINT32 step,
                                 int x, int y, int right, int bottom, int dx, int dy)
{
	const size_t bytes = (size_t)(right - x) * RFX_BYTES_PER_PIXEL;
	BOOL changed = FALSE;
	const int interval = MAX(1, (bottom - y) / 3);
	for (int row = y + interval / 2; row < bottom; row += interval)
	{
		const BYTE* now = shadow_rfx_pixel(data, step, x, row);
		if (memcmp(now, shadow_rfx_pixel(previous, step, x + dx, row + dy), bytes))
			return -1;
		if (!changed && memcmp(now, shadow_rfx_pixel(previous, step, x, row), bytes))
			changed = TRUE;
	}
	return changed ? 1 : 0;
}

/* Find the highest scoring rectangular scroll area on the RFX tile grid.
 * Static toolbars and neighbouring windows should not move with the page.
 * Intersect the outermost tiles with the actual overlap, without assuming
 * that either the shift or the start of the desktop is tile aligned. */
static BOOL shadow_rfx_move_area(const BYTE* data, const BYTE* previous, UINT32 step,
                                 const RECTANGLE_16* rect, int dx, int dy, RECTANGLE_16* area)
{
	const int left = rect->left + MAX(0, -dx);
	const int top = rect->top + MAX(0, -dy);
	const int right = rect->right - MAX(0, dx);
	const int bottom = rect->bottom - MAX(0, dy);
	const int tile = RFX_TILE_SIZE;
	const int x0 = left / tile;
	const int y0 = top / tile;
	const int x1 = (right + tile - 1) / tile;
	const int y1 = (bottom + tile - 1) / tile;
	INT8 score[MOVE_GRID][MOVE_GRID];
	for (int y = y0; y < y1; y++)
	{
		for (int x = x0; x < x1; x++)
		{
			score[y][x] = (INT8)shadow_rfx_move_score(data, previous, step, MAX(left, x * tile),
			                                          MAX(top, y * tile), MIN(right, (x + 1) * tile),
			                                          MIN(bottom, (y + 1) * tile), dx, dy);
		}
	}

	int best = 3; /* Require estimated savings of at least four tiles. */
	for (int first = y0; first < y1; first++)
	{
		int columns[MOVE_GRID] = { 0 };
		for (int y = first; y < y1; y++)
		{
			int sum = 0;
			int start = x0;
			for (int x = x0; x < x1; x++)
			{
				columns[x] += score[y][x];
				sum += columns[x];
				if (sum <= 0)
				{
					sum = 0;
					start = x + 1;
				}
				else if (sum > best)
				{
					best = sum;
					area->left = (UINT16)MAX(left, start * tile);
					area->top = (UINT16)MAX(top, first * tile);
					area->right = (UINT16)MIN(right, (x + 1) * tile);
					area->bottom = (UINT16)MIN(bottom, (y + 1) * tile);
				}
			}
		}
	}
	return best > 3;
}

BOOL shadow_rfx_plan_move(rdpShadowEncoder* encoder, const BYTE* data, UINT32 stride,
                          const RECTANGLE_16* damage, RDPGFX_SURFACE_TO_SURFACE_PDU* move,
                          RDPGFX_POINT16* destination)
{
	if (!encoder || !data || !damage || !move || !destination || !encoder->gfxSnapshotValid ||
	    !encoder->gfxSnapshot || !encoder->gfxTileEncoded || encoder->gfxSnapshotStep != stride)
		return FALSE;
	const UINT32 w = encoder->gfxSnapshotWidth;
	const UINT32 h = encoder->gfxSnapshotHeight;
	if (w != encoder->width || h != encoder->height || stride < w * RFX_BYTES_PER_PIXEL ||
	    w > MOVE_GRID * RFX_TILE_SIZE || h > MOVE_GRID * RFX_TILE_SIZE ||
	    damage->right > w || damage->bottom > h ||
	    damage->right - damage->left < 128 || damage->bottom - damage->top < 128)
		return FALSE;

	/* An allocated buffer can represent a partially encoded first frame.
	 * Never reference uninitialised surface tiles, even in the padding. */
	const size_t cols = (w + RFX_TILE_SIZE - 1) / RFX_TILE_SIZE;
	const size_t rows = (h + RFX_TILE_SIZE - 1) / RFX_TILE_SIZE;
	for (size_t i = 0; i < rows * cols; i++)
	{
		if (!encoder->gfxTileEncoded[i])
			return FALSE;
	}

	int dx = 0;
	int dy = 0;
	RECTANGLE_16 area = WINPR_C_ARRAY_INIT;
	BYTE* snapshot = encoder->gfxSnapshot;
	if (!shadow_rfx_find_shift(data, snapshot, stride, damage, &dx, &dy))
		return FALSE;

	/* The capture aligns damage to 16 pixels. Trim unchanged rows before
	 * intersecting the shift so a partial edge tile cannot pull a black
	 * letterbox bar into the scrolling picture or move the picture into it. */
	RECTANGLE_16 active = *damage;
	const size_t rowBytes = (size_t)(active.right - active.left) * RFX_BYTES_PER_PIXEL;
	while (active.top < active.bottom &&
	       !memcmp(shadow_rfx_pixel(data, stride, active.left, active.top),
	               shadow_rfx_pixel(snapshot, stride, active.left, active.top), rowBytes))
		active.top++;
	while (active.bottom > active.top &&
	       !memcmp(shadow_rfx_pixel(data, stride, active.left, active.bottom - 1),
	               shadow_rfx_pixel(snapshot, stride, active.left, active.bottom - 1), rowBytes))
		active.bottom--;
	if (active.bottom - active.top <= abs(dy) ||
	    !shadow_rfx_move_area(data, snapshot, stride, &active, dx, dy, &area))
		return FALSE;

	move->rectSrc.left = (UINT16)(area.left + dx);
	move->rectSrc.top = (UINT16)(area.top + dy);
	move->rectSrc.right = (UINT16)(area.right + dx);
	move->rectSrc.bottom = (UINT16)(area.bottom + dy);
	destination->x = area.left;
	destination->y = area.top;
	move->destPtsCount = 1;
	move->destPts = destination;

	/* Mirror the client's overlapping same-surface copy. A downward
	 * scroll must copy the bottom row first to preserve its source. */
	const size_t bytes = (size_t)(area.right - area.left) * RFX_BYTES_PER_PIXEL;
	if (bytes == stride)
	{
		memmove(snapshot + (size_t)area.top * stride,
		        snapshot + (size_t)move->rectSrc.top * stride,
		        bytes * (area.bottom - area.top));
		return TRUE;
	}
	for (int i = 0; i < area.bottom - area.top; i++)
	{
		const int y = dy < 0 ? area.bottom - 1 - i : area.top + i;
		BYTE* dst = snapshot + (size_t)y * stride + (size_t)area.left * RFX_BYTES_PER_PIXEL;
		memmove(dst, shadow_rfx_pixel(snapshot, stride, area.left + dx, y + dy), bytes);
	}
	return TRUE;
}

int shadow_rfx_plan_tiles(rdpShadowEncoder* encoder, const BYTE* pSrcData, UINT32 nSrcStep,
                          const RDPGFX_SURFACE_COMMAND* cmd, UINT16 srcWidth, UINT16 srcHeight,
                          RFX_RECT** outRects, UINT16* outNumRects)
{
	WINPR_ASSERT(encoder);
	WINPR_ASSERT(pSrcData);
	WINPR_ASSERT(cmd);
	WINPR_ASSERT(outRects);
	WINPR_ASSERT(outNumRects);
	WINPR_ASSERT(nSrcStep > 0);

	*outRects = nullptr;
	*outNumRects = 0;

	UINT32 x1 = cmd->right;
	UINT32 y1 = cmd->bottom;
	/* the rect must not exceed the source image (surface) bounds */
	if (x1 > srcWidth)
		x1 = srcWidth;
	if (y1 > srcHeight)
		y1 = srcHeight;

	if ((cmd->left >= x1) || (cmd->top >= y1))
		return 0; /* empty rect: no tiles */

	const UINT32 gridW = (srcWidth + RFX_TILE_SIZE - 1) / RFX_TILE_SIZE;
	const UINT32 gridH = (srcHeight + RFX_TILE_SIZE - 1) / RFX_TILE_SIZE;
	const UINT32 startTx = cmd->left / RFX_TILE_SIZE;
	const UINT32 endTx = (x1 - 1) / RFX_TILE_SIZE;
	const UINT32 startTy = cmd->top / RFX_TILE_SIZE;
	const UINT32 endTy = (y1 - 1) / RFX_TILE_SIZE;

	RFX_RECT* rects = calloc(gridW, gridH * sizeof(RFX_RECT));
	if (!rects)
		return -1;

	const BOOL snapOk = shadow_rfx_snapshot_ensure(encoder, srcWidth, srcHeight, nSrcStep);
	UINT16 numRects = 0;

	/* per-tile dirty flags within one tile row (reused per band) */
	BOOL* bandChanged = calloc(gridW, sizeof(BOOL));
	if (!bandChanged)
	{
		free(rects);
		return -1;
	}

	for (UINT32 ty = startTy; ty <= endTy; ty++)
	{
		const UINT32 tileY = ty * RFX_TILE_SIZE;
		UINT32 tileH = RFX_TILE_SIZE;
		if ((tileY + RFX_TILE_SIZE) > srcHeight)
			tileH = srcHeight - tileY;

		memset(bandChanged, 0, gridW * sizeof(BOOL));

		if (snapOk)
		{
			/* Keep the whole-row fast path until the first changed scanline.
			 * Then compare tiles in memory order, skipping tiles that already
			 * need an update. Panning often changes one tile per band. */
			const size_t start = startTx * RFX_TILE_SIZE;
			const size_t end = MIN(srcWidth, (endTx + 1) * RFX_TILE_SIZE);
			const UINT32 count = endTx - startTx + 1;
			UINT32 pending = count;
			for (UINT32 r = 0; r < tileH && pending; r++)
			{
				const size_t row = (size_t)(tileY + r) * nSrcStep;
				const size_t first = row + start * RFX_BYTES_PER_PIXEL;
				if (pending == count &&
				    !memcmp(pSrcData + first, encoder->gfxSnapshot + first,
				            (end - start) * RFX_BYTES_PER_PIXEL))
					continue;

				for (UINT32 tx = startTx; tx <= endTx; tx++)
				{
					if (bandChanged[tx])
						continue;
					const UINT32 x = tx * RFX_TILE_SIZE;
					const size_t ofs = row + x * RFX_BYTES_PER_PIXEL;
					const UINT32 w = MIN(RFX_TILE_SIZE, srcWidth - x);
					if (memcmp(pSrcData + ofs, encoder->gfxSnapshot + ofs, w * RFX_BYTES_PER_PIXEL))
					{
						bandChanged[tx] = TRUE;
						pending--;
					}
				}
			}
		}

		for (UINT32 tx = startTx; tx <= endTx; tx++)
		{
			const UINT32 tileX = tx * RFX_TILE_SIZE;
			const UINT32 tileW = MIN(RFX_TILE_SIZE, srcWidth - tileX);
			const BOOL changed =
			    !snapOk || !encoder->gfxTileEncoded[ty * gridW + tx] || bandChanged[tx];

			if (changed)
			{
				rects[numRects].x = WINPR_ASSERTING_INT_CAST(UINT16, tileX);
				rects[numRects].y = WINPR_ASSERTING_INT_CAST(UINT16, tileY);
				rects[numRects].width = WINPR_ASSERTING_INT_CAST(UINT16, tileW);
				rects[numRects].height = WINPR_ASSERTING_INT_CAST(UINT16, tileH);
				numRects++;
			}
		}
	}

	free(bandChanged);

	sTilesSeen += (UINT64)(endTx - startTx + 1) * (endTy - startTy + 1);
	if (numRects == 0)
		sEmptyFrames += 1;

	*outRects = rects;
	*outNumRects = numRects;
	return 0;
}

BOOL shadow_rfx_probe_tile(const rdpShadowEncoder* encoder, const BYTE* data, UINT32 col,
                           UINT32 row, RFX_RECT* tile)
{
	const UINT32 width = encoder->gfxSnapshotWidth, height = encoder->gfxSnapshotHeight;
	const UINT32 cols = (width + RFX_TILE_SIZE - 1) / RFX_TILE_SIZE;
	if (!encoder->gfxSnapshotValid || col >= cols ||
	    row >= (height + RFX_TILE_SIZE - 1) / RFX_TILE_SIZE)
		return FALSE;
	const UINT32 x = col * RFX_TILE_SIZE, y = row * RFX_TILE_SIZE;
	*tile = (RFX_RECT){ (UINT16)x, (UINT16)y, (UINT16)MIN(width - x, RFX_TILE_SIZE),
		                (UINT16)MIN(height - y, RFX_TILE_SIZE) };
	sTilesSeen++;
	if (!encoder->gfxTileEncoded[row * cols + col])
		return TRUE;
	for (UINT32 i = 0; i < tile->height; i++)
	{
		const size_t offset = (size_t)(y + i) * encoder->gfxSnapshotStep + x * RFX_BYTES_PER_PIXEL;
		if (memcmp(data + offset, encoder->gfxSnapshot + offset, tile->width * RFX_BYTES_PER_PIXEL))
			return TRUE;
	}
	return FALSE;
}

void shadow_rfx_commit_tiles(rdpShadowEncoder* encoder, const BYTE* pSrcData, UINT32 nSrcStep,
                             const RFX_RECT* rects, UINT16 numRects, UINT32 wireBytes)
{
	WINPR_ASSERT(encoder);
	WINPR_ASSERT(pSrcData);
	WINPR_ASSERT(rects || (numRects == 0));
	WINPR_ASSERT(nSrcStep > 0);

	if (!encoder->gfxSnapshotValid)
		return;

	const UINT32 gridW = (encoder->gfxSnapshotWidth + RFX_TILE_SIZE - 1) / RFX_TILE_SIZE;
	const UINT32 gridH = (encoder->gfxSnapshotHeight + RFX_TILE_SIZE - 1) / RFX_TILE_SIZE;

	for (UINT16 i = 0; i < numRects; i++)
	{
		const UINT32 tileX = rects[i].x;
		const UINT32 tileY = rects[i].y;
		const UINT32 tx = tileX / RFX_TILE_SIZE;
		const UINT32 ty = tileY / RFX_TILE_SIZE;

		if ((tx < gridW) && (ty < gridH))
		{
			for (UINT32 r = 0; r < rects[i].height; r++)
			{
				const size_t ofs =
				    ((size_t)(tileY + r)) * nSrcStep + ((size_t)tileX * RFX_BYTES_PER_PIXEL);
				CopyMemory(&encoder->gfxSnapshot[ofs], &pSrcData[ofs],
				           rects[i].width * RFX_BYTES_PER_PIXEL);
			}

			encoder->gfxTileEncoded[ty * gridW + tx] = TRUE;
		}
	}

	sFrames += 1;
	sTilesSent += numRects;
	sWireBytes += wireBytes;

	if ((sFrames % 120) == 0)
	{
		WLog_DBG(TAG,
		         "stats: frames=%" PRIu64 " tiles_seen=%" PRIu64 " tiles_sent=%" PRIu64
		         " tiles_skipped=%" PRIu64 " empty_frames=%" PRIu64 " wire_bytes=%" PRIu64,
		         sFrames, sTilesSeen, sTilesSent, sTilesSeen - sTilesSent, sEmptyFrames,
		         sWireBytes);
	}
}
