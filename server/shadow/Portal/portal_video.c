/* Modified by the Console RDP project, 2026. */
/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 *
 * Copyright 2026 Cong Zhang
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
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <winpr/assert.h>
#include <winpr/crt.h>
#include <winpr/collections.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>
#include <freerdp/server/server-common.h>
#include <freerdp/log.h>

#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/buffers.h>
#include <spa/buffer/meta.h>
#include <freerdp/codec/color.h>
#include <freerdp/codec/region.h>
#include "portal_video.h"
#include "portal_mirror.h"

#define TAG SERVER_TAG("shadow.portal.video")

struct portal_video
{
	PortalShadow* owner;
	struct pw_loop* loop;
	struct pw_context* context;
	struct pw_core* core;
	struct pw_stream* stream;
	struct spa_hook coreListener, streamListener;
	BOOL failed, active, pending, fullPaint, haveFormat, embedded;
	UINT32 format, lastSequence;
	BOOL haveSequence, resizing, fresh, subscribed;
	UINT32 cursorHash;
	BOOL cursorKnown, cursorResend;
	BYTE* cursorPixels;
	UINT32 cursorWidth, cursorHeight, cursorXHot, cursorYHot;
	INT32 cursorX, cursorY;
};

#define PORTAL_CURSOR_META_SIZE(width, height) \
	(sizeof(struct spa_meta_cursor) + sizeof(struct spa_meta_bitmap) + 4ull * (width) * (height))
#define PORTAL_CURSOR_META_MAX 384u

/* the largest pointer sent to the clients */
#define PORTAL_SHADOW_CURSOR_MAX 96u

/* how long after a client's own pointer motion the server leaves the pointer
 * position to that client */
#define PORTAL_SHADOW_CURSOR_QUIET_MS 500u

/* damage rectangles taken from one buffer */
#define PORTAL_MAX_DAMAGE 16u

static void portal_cursor_msg_free(UINT32 id, SHADOW_MSG_OUT* msg)
{
	if (msg && (id == SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE_ID))
	{
		SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE* shape = (SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE*)msg;
		free(shape->xorMaskData);
		free(shape->andMaskData);
	}
	free(msg);
}

WINPR_ATTR_NODISCARD
static UINT32 portal_cursor_hash(const BYTE* pixels, UINT32 width, UINT32 height, UINT32 xHot,
                                 UINT32 yHot)
{
	WINPR_ASSERT(pixels);

	/* FNV-1a over the size, the hot spot and the pixels */
	UINT32 hash = 2166136261u;
	const UINT32 header[] = { width, height, xHot, yHot };
	const BYTE* parts[] = { (const BYTE*)header, pixels };
	const size_t sizes[] = { sizeof(header), 4ull * width * height };
	for (size_t p = 0; p < ARRAYSIZE(parts); p++)
	{
		for (size_t x = 0; x < sizes[p]; x++)
		{
			hash ^= parts[p][x];
			hash *= 16777619u;
		}
	}
	return hash;
}

static void portal_cursor_send_shape(PortalVideo* v, const BYTE* pixels, UINT32 width,
                                     UINT32 height, UINT32 xHot, UINT32 yHot)
{
	WINPR_ASSERT(v);
	WINPR_ASSERT(pixels);

	const UINT32 hash = portal_cursor_hash(pixels, width, height, xHot, yHot);
	WLog_DBG(TAG, "pointer shape %" PRIu32 "x%" PRIu32 ", resend %d", width, height,
	         v->cursorResend);
	if (v->cursorKnown && !v->cursorResend && (hash == v->cursorHash))
		return;

	SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE* msg =
	    calloc(1, sizeof(SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE));
	if (!msg)
		return;

	msg->xHot = xHot;
	msg->yHot = yHot;
	msg->width = width;
	msg->height = height;
	/* Mutter's bitmaps are premultiplied RGBA */
	if (shadow_subsystem_pointer_convert_alpha_pointer_data_to_format(pixels, PIXEL_FORMAT_RGBA32,
	                                                                  TRUE, width, height, msg) < 0)
	{
		free(msg);
		return;
	}

	msg->common.Free = portal_cursor_msg_free;
	if (shadow_client_boardcast_msg(v->owner->common.server, nullptr,
	                                SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE_ID, &msg->common,
	                                nullptr) >= 0)
	{
		v->cursorHash = hash;
		v->cursorKnown = TRUE;
		v->cursorResend = FALSE;
	}
}

static void portal_cursor_send_position(PortalVideo* v, INT32 x, INT32 y)
{
	WINPR_ASSERT(v);

	if ((x == v->cursorX) && (y == v->cursorY))
		return;
	v->cursorX = x;
	v->cursorY = y;

	/* while a client moves the pointer, it already knows where it is */
	const UINT64 input = (UINT64)__atomic_load_n(&v->owner->pointerInput, __ATOMIC_RELAXED);
	if (GetTickCount64() - input < PORTAL_SHADOW_CURSOR_QUIET_MS)
		return;

	if ((x < 0) || (y < 0) || ((UINT32)x >= v->owner->width) || ((UINT32)y >= v->owner->height))
		return;

	x += v->owner->content.left;
	y += v->owner->content.top;
	v->owner->common.pointerX = (UINT32)x;
	v->owner->common.pointerY = (UINT32)y;

	SHADOW_MSG_OUT_POINTER_POSITION_UPDATE* msg =
	    calloc(1, sizeof(SHADOW_MSG_OUT_POINTER_POSITION_UPDATE));
	if (!msg)
		return;
	msg->xPos = (UINT32)x;
	msg->yPos = (UINT32)y;
	msg->common.Free = portal_cursor_msg_free;
	/* the message is freed with its last reference, also when no client took it */
	if (shadow_client_boardcast_msg(v->owner->common.server, nullptr,
	                                SHADOW_MSG_OUT_POINTER_POSITION_UPDATE_ID, &msg->common,
	                                nullptr) < 0)
		WLog_DBG(TAG, "the pointer position was not sent");
}

/* Mutter sends a shape only when it changes, so a client that connects later would
 * have no pointer until something else changed it */
static void portal_cursor_remember(PortalVideo* v, const BYTE* pixels, UINT32 width, UINT32 height,
                                   UINT32 xHot, UINT32 yHot)
{
	WINPR_ASSERT(v);
	WINPR_ASSERT(pixels);

	const size_t size = 4ull * width * height;
	BYTE* copy = malloc(size);
	if (!copy)
		return;
	memcpy(copy, pixels, size);

	free(v->cursorPixels);
	v->cursorPixels = copy;
	v->cursorWidth = width;
	v->cursorHeight = height;
	v->cursorXHot = xHot;
	v->cursorYHot = yHot;
}

/* Until Mutter has sent a shape, which it may not do for long: an arrow, so a client is
 * never left with no pointer */
static void portal_cursor_send_default(PortalVideo* v)
{
	static const char* const arrow[] = { "X          ", "XX         ", "X.X        ", "X..X       ",
		                                 "X...X      ", "X....X     ", "X.....X    ", "X......X   ",
		                                 "X.......X  ", "X........X ", "X.....XXXXX", "X..X..X    ",
		                                 "X.X X..X   ", "XX  X..X   ", "X    X..X  ", "     X..X  ",
		                                 "      XX   " };
	enum
	{
		ARROW_WIDTH = 11,
		ARROW_HEIGHT = ARRAYSIZE(arrow)
	};
	BYTE pixels[4ull * ARROW_WIDTH * ARROW_HEIGHT] = WINPR_C_ARRAY_INIT;
	for (size_t y = 0; y < ARROW_HEIGHT; y++)
	{
		for (size_t x = 0; x < ARROW_WIDTH; x++)
		{
			BYTE* pixel = &pixels[4ull * (y * ARROW_WIDTH + x)];
			if (arrow[y][x] == ' ')
				continue;
			const BYTE value = (arrow[y][x] == '.') ? 0xff : 0x00;
			pixel[0] = pixel[1] = pixel[2] = value;
			pixel[3] = 0xff;
		}
	}
	portal_cursor_send_shape(v, pixels, ARROW_WIDTH, ARROW_HEIGHT, 0, 0);
}

/* The cursor in a buffer's metadata: its position, and its shape when it changed */
static void portal_cursor_update(PortalVideo* v, struct spa_buffer* buf)
{
	WINPR_ASSERT(v);
	WINPR_ASSERT(buf);

	struct spa_meta* meta = spa_buffer_find_meta(buf, SPA_META_Cursor);
	if (!meta || !meta->data || (meta->size < sizeof(struct spa_meta_cursor)))
		return;

	const struct spa_meta_cursor* mc = (const struct spa_meta_cursor*)meta->data;
	if (mc->id == 0)
		return; /* no cursor in this buffer */

	if (mc->bitmap_offset != 0)
	{
		if ((size_t)mc->bitmap_offset + sizeof(struct spa_meta_bitmap) > meta->size)
			return;

		const struct spa_meta_bitmap* mb =
		    SPA_PTROFF(mc, mc->bitmap_offset, const struct spa_meta_bitmap);
		if ((mb->format == 0) || (mb->offset == 0) || (mb->size.width == 0) ||
		    (mb->size.height == 0))
		{
			/* Mutter sends an empty bitmap for a hidden pointer */
			const BYTE transparent[4] = WINPR_C_ARRAY_INIT;
			portal_cursor_remember(v, transparent, 1, 1, 0, 0);
			portal_cursor_send_shape(v, transparent, 1, 1, 0, 0);
		}
		else
		{
			const UINT32 width = mb->size.width;
			const UINT32 height = mb->size.height;
			const UINT32 stride = (mb->stride > 0) ? (UINT32)mb->stride : width * 4;
			if (((mb->format != SPA_VIDEO_FORMAT_RGBA) && (mb->format != SPA_VIDEO_FORMAT_BGRA)) ||
			    (width > PORTAL_CURSOR_META_MAX) || (height > PORTAL_CURSOR_META_MAX) ||
			    (stride < width * 4) ||
			    ((size_t)mc->bitmap_offset + mb->offset + (size_t)stride * height > meta->size))
			{
				WLog_DBG(TAG,
				         "unusable pointer bitmap (format %" PRIu32 ", %" PRIu32 "x%" PRIu32 ")",
				         mb->format, width, height);
			}
			else
			{
				const BYTE* src = SPA_PTROFF(mb, mb->offset, const BYTE);

				/* a pointer larger than the clients take is shrunk, nearest pixel */
				const UINT32 side = MAX(width, height);
				const UINT32 scaled = MIN(side, PORTAL_SHADOW_CURSOR_MAX);
				const UINT32 outW = MAX(1, width * scaled / side);
				const UINT32 outH = MAX(1, height * scaled / side);
				BYTE* pixels = calloc(4ull * outW, outH);
				if (pixels)
				{
					for (UINT32 y = 0; y < outH; y++)
					{
						const BYTE* row = src + (size_t)(y * side / scaled) * stride;
						for (UINT32 x = 0; x < outW; x++)
						{
							BYTE* dst = &pixels[4ull * (y * outW + x)];
							memcpy(dst, &row[4ull * (x * side / scaled)], 4);
							if (mb->format == SPA_VIDEO_FORMAT_BGRA)
							{
								const BYTE blue = dst[0];
								dst[0] = dst[2];
								dst[2] = blue;
							}
						}
					}
					const UINT32 xHot =
					    MIN((UINT32)MAX(mc->hotspot.x, 0) * scaled / side, outW - 1);
					const UINT32 yHot =
					    MIN((UINT32)MAX(mc->hotspot.y, 0) * scaled / side, outH - 1);
					portal_cursor_remember(v, pixels, outW, outH, xHot, yHot);
					portal_cursor_send_shape(v, pixels, outW, outH, xHot, yHot);
					free(pixels);
				}
			}
		}
	}

	portal_cursor_send_position(v, mc->position.x, mc->position.y);
}

static void portal_on_param_changed(void* data, uint32_t id, const struct spa_pod* param)
{
	PortalVideo* v = (PortalVideo*)data;
	WINPR_ASSERT(v);

	struct spa_video_info_raw info = WINPR_C_ARRAY_INIT;
	uint8_t podBuffer[1024] = WINPR_C_ARRAY_INIT;
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(podBuffer, sizeof(podBuffer));
	const struct spa_pod* params[4] = WINPR_C_ARRAY_INIT;

	if (!param || (id != SPA_PARAM_Format))
		return;
	if (spa_format_video_raw_parse(param, &info) < 0)
	{
		WLog_ERR(TAG, "cannot parse the stream format");
		return;
	}

	PortalShadow* p = v->owner;
	const PortalStream* source = portal_session_stream(p->session);
	/* Logical geometry may differ under fractional scaling. The pixel
	 * stream must still describe the same rectangle, up to rounding. */
	const UINT32 w = info.size.width;
	const UINT32 h = info.size.height;
	if (source->dynamic && (w != p->options.width || h != p->options.height))
	{
		/* Older KWin creates a fixed 1080p source before PipeWire connects.
		 * Accept that bootstrap format only on a new, inactive KDE child.
		 * No frames leave this stream before an exact mode is verified. */
		if (v->resizing)
			return;
		if (!p->physical || !source->kde || v->active || (v->haveFormat && !p->fixedVirtual) ||
		    w != 1920 || h != 1080)
		{
			WLog_ERR(TAG, "Unexpected virtual stream geometry %ux%u (requested %ux%u)", w, h,
			         p->options.width, p->options.height);
			v->failed = TRUE;
			return;
		}
		p->fixedVirtual = TRUE;
	}
	if (!w || !h || w > 8192 || h > 8192 || w * h > 16777216 ||
	    (!source->dynamic &&
	     llabs((INT64)w * source->height - (INT64)h * source->width) > 2LL * (w + h)) ||
	    (v->haveFormat && (w != p->width || h != p->height)))
	{
		WLog_ERR(TAG, "Unexpected or changed stream geometry %ux%u", w, h);
		v->failed = TRUE;
		return;
	}
	switch (info.format)
	{
		case SPA_VIDEO_FORMAT_BGRA:
		case SPA_VIDEO_FORMAT_BGRx:
			v->format = PIXEL_FORMAT_BGRX32;
			break;
		case SPA_VIDEO_FORMAT_RGBA:
		case SPA_VIDEO_FORMAT_RGBx:
			v->format = PIXEL_FORMAT_RGBX32;
			break;
		default:
			v->failed = TRUE;
			return;
	}
	p->width = w;
	p->height = h;
	v->haveFormat = TRUE;
	v->fullPaint = TRUE;
	WLog_INFO(TAG, "PipeWire display %ux%u, format %u", w, h, info.format);

	WINPR_PRAGMA_DIAG_PUSH
	WINPR_PRAGMA_DIAG("-Wgnu-statement-expression-from-macro-expansion")
	/* shared memory only (no dma-buf), with the damage and the cursor */
	const int32_t stride = (int32_t)v->owner->width * 4;
	params[0] = spa_pod_builder_add_object(
	    &b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_buffers,
	    SPA_POD_CHOICE_RANGE_Int(4, 2, 16), SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
	    SPA_PARAM_BUFFERS_size, SPA_POD_Int(stride * (int32_t)v->owner->height),
	    SPA_PARAM_BUFFERS_stride, SPA_POD_Int(stride), SPA_PARAM_BUFFERS_dataType,
	    SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr)));
	params[1] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
	                                       SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
	                                       SPA_PARAM_META_size,
	                                       SPA_POD_Int(sizeof(struct spa_meta_header)));
	params[2] = spa_pod_builder_add_object(
	    &b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type,
	    SPA_POD_Id(SPA_META_VideoDamage), SPA_PARAM_META_size,
	    SPA_POD_CHOICE_RANGE_Int(sizeof(struct spa_meta_region) * PORTAL_MAX_DAMAGE,
	                             sizeof(struct spa_meta_region),
	                             sizeof(struct spa_meta_region) * PORTAL_MAX_DAMAGE));
	params[3] = spa_pod_builder_add_object(
	    &b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type,
	    SPA_POD_Id(SPA_META_Cursor), SPA_PARAM_META_size,
	    SPA_POD_CHOICE_RANGE_Int(
	        PORTAL_CURSOR_META_SIZE(64, 64), PORTAL_CURSOR_META_SIZE(1, 1),
	        PORTAL_CURSOR_META_SIZE(PORTAL_CURSOR_META_MAX, PORTAL_CURSOR_META_MAX)));
	WINPR_PRAGMA_DIAG_POP

	if (pw_stream_update_params(v->stream, params, ARRAYSIZE(params)) < 0)
		v->failed = TRUE;
}

static const struct spa_pod* portal_stream_format(struct spa_pod_builder* b,
                                                  const struct spa_rectangle* size, BOOL exact)
{
	const struct spa_rectangle minSize = exact ? *size : SPA_RECTANGLE(1, 1);
	const struct spa_rectangle maxSize = exact ? *size : SPA_RECTANGLE(8192, 8192);
	const struct spa_fraction rate = SPA_FRACTION(0, 1);
	const struct spa_fraction maxRate = SPA_FRACTION(60, 1);
	const struct spa_fraction minRate = SPA_FRACTION(1, 1);

	WINPR_PRAGMA_DIAG_PUSH
	WINPR_PRAGMA_DIAG("-Wgnu-statement-expression-from-macro-expansion")

	/* No modifiers. Consume only mapped shared memory. */
	return spa_pod_builder_add_object(
	    b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType,
	    SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
	    SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format,
	    SPA_POD_CHOICE_ENUM_Id(5, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx,
	                           SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_RGBx, SPA_VIDEO_FORMAT_RGBA),
	    SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(size, &minSize, &maxSize),
	    SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&rate), SPA_FORMAT_VIDEO_maxFramerate,
	    SPA_POD_CHOICE_RANGE_Fraction(&maxRate, &minRate, &maxRate));
	WINPR_PRAGMA_DIAG_POP
}

static BOOL pad_aspect(const char* aspect, UINT32* width, UINT32* height)
{
	char* end = nullptr;
	const unsigned long w = strtoul(aspect, &end, 10);
	if (!w || w > UINT16_MAX || *end != 'x')
		return FALSE;
	const unsigned long h = strtoul(end + 1, &end, 10);
	if (!h || h > UINT16_MAX || *end)
		return FALSE;

	UINT64 paddedWidth = *width;
	UINT64 paddedHeight = *height;
	const UINT64 x = paddedWidth * h;
	const UINT64 y = paddedHeight * w;
	if (x > y)
		paddedHeight += 4 * ((x - y + 2 * w) / (4 * w));
	else
		paddedWidth += 4 * ((y - x + 2 * h) / (4 * h));

	if (paddedWidth > 8192 || paddedHeight > 8192 || paddedWidth * paddedHeight > 16777216)
		return FALSE;
	*width = (UINT32)paddedWidth;
	*height = (UINT32)paddedHeight;
	return TRUE;
}

static void copy_area(PortalVideo* v, rdpShadowSurface* surface, const BYTE* src, UINT32 stride,
                      UINT32 x, UINT32 y, UINT32 w, UINT32 h)
{
	PortalShadow* p = v->owner;
	if (x >= p->width || y >= p->height || !w || !h)
		return;
	w = MIN(w, p->width - x);
	h = MIN(h, p->height - y);
	const UINT32 dx = p->content.left + x;
	const UINT32 dy = p->content.top + y;
	const RECTANGLE_16 area = { (UINT16)dx, (UINT16)dy, (UINT16)(dx + w), (UINT16)(dy + h) };
	if (!freerdp_image_copy_no_overlap(surface->data, surface->format, surface->scanline, dx, dy, w,
	                                   h, src, v->format, stride, x, y, nullptr,
	                                   FREERDP_FLIP_NONE) ||
	    !region16_union_rect(&surface->invalidRegion, &surface->invalidRegion, &area))
		v->failed = TRUE;
	v->pending = TRUE;
}

static void process_buffer(PortalVideo* v, struct spa_buffer* buffer)
{
	PortalShadow* p = v->owner;
	if (!v->active || !v->haveFormat || v->failed || !p->common.server->surface || !buffer)
		return;
	if (!v->embedded)
		portal_cursor_update(v, buffer);
	if (!buffer->n_datas)
		return;
	const struct spa_data* d = &buffer->datas[0];
	const struct spa_meta_header* hdr =
	    spa_buffer_find_meta_data(buffer, SPA_META_Header, sizeof(struct spa_meta_header));
	if (hdr)
	{
		const UINT32 sequence = (UINT32)hdr->seq;
		if ((v->haveSequence && sequence != v->lastSequence + 1u) ||
		    (hdr->flags & SPA_META_HEADER_FLAG_DISCONT))
			v->fullPaint = TRUE;
		v->haveSequence = TRUE;
		v->lastSequence = sequence;
	}
	if (!d->data || !d->chunk || !d->chunk->size ||
	    (hdr && (hdr->flags & SPA_META_HEADER_FLAG_CORRUPTED)) ||
	    (d->chunk->flags & SPA_CHUNK_FLAG_CORRUPTED))
		return;
	const UINT32 stride = d->chunk->stride > 0 ? (UINT32)d->chunk->stride : 4u * p->width;
	const size_t need = (size_t)(p->height - 1u) * stride + 4u * p->width;
	if (d->chunk->stride < 0 || stride < 4u * p->width || need > d->chunk->size ||
	    d->chunk->offset > d->maxsize || need > d->maxsize - d->chunk->offset)
	{
		v->fullPaint = TRUE;
		return;
	}
	const BYTE* src = (const BYTE*)d->data + d->chunk->offset;
	rdpShadowSurface* surface = p->common.server->surface;
	struct spa_meta* damage = spa_buffer_find_meta(buffer, SPA_META_VideoDamage);
	EnterCriticalSection(&surface->lock);
	BOOL partial = FALSE;
	if (!v->fullPaint && damage && damage->data)
	{
		const struct spa_meta_region* regions = damage->data;
		const size_t count = damage->size / sizeof(*regions);
		for (size_t i = 0; i < count && i < PORTAL_MAX_DAMAGE; i++)
		{
			const struct spa_region* r = &regions[i].region;
			if (!r->size.width || !r->size.height)
				break;
			if (r->position.x < 0 || r->position.y < 0 || count > PORTAL_MAX_DAMAGE)
			{
				partial = FALSE;
				break;
			}
			copy_area(v, surface, src, stride, (UINT32)r->position.x, (UINT32)r->position.y,
			          r->size.width, r->size.height);
			partial = TRUE;
		}
	}
	if (!partial)
		copy_area(v, surface, src, stride, 0, 0, p->width, p->height);
	v->fullPaint = FALSE;
	v->fresh = TRUE;
	LeaveCriticalSection(&surface->lock);
}

static void process(void* data)
{
	PortalVideo* v = data;
	struct pw_buffer* pb = nullptr;
	/* Preserve cumulative damage. Return every PipeWire buffer before
	 * publishing the frame, even if a slow peer holds up its encoder. */
	while ((pb = pw_stream_dequeue_buffer(v->stream)))
	{
		process_buffer(v, pb->buffer);
		(void)pw_stream_queue_buffer(v->stream, pb);
	}
}

static void state_changed(void* data, enum pw_stream_state old, enum pw_stream_state state,
                          const char* error)
{
	PortalVideo* v = data;
	if (state == PW_STREAM_STATE_ERROR ||
	    (old != PW_STREAM_STATE_UNCONNECTED && state == PW_STREAM_STATE_UNCONNECTED))
	{
		WLog_WARN(TAG, "Screen stream stopped: %s", error ? error : "source closed");
		v->failed = TRUE;
	}
}

static void core_error(void* data, uint32_t id, WINPR_ATTR_UNUSED int seq, int res, const char* msg)
{
	PortalVideo* v = data;
	if (id == PW_ID_CORE || res == -EPIPE)
	{
		WLog_ERR(TAG, "PipeWire remote stopped: %s", msg);
		v->failed = TRUE;
	}
}

static const struct pw_core_events core_events = { PW_VERSION_CORE_EVENTS, .error = core_error };
static const struct pw_stream_events stream_events = { PW_VERSION_STREAM_EVENTS,
	                                                   .state_changed = state_changed,
	                                                   .param_changed = portal_on_param_changed,
	                                                   .process = process };

static BOOL iterate(PortalVideo* v, int timeout)
{
	pw_loop_enter(v->loop);
	const int rc = pw_loop_iterate(v->loop, timeout);
	pw_loop_leave(v->loop);
	return !v->failed && (rc >= 0 || rc == -EINTR);
}

/* Mutter attaches the EIS absolute pointer and touch viewports only while
 * the virtual source is streaming. Keep this node live across input setup,
 * without copying any buffers until portal_video_prime() sets v->active. */
static BOOL finish_format(PortalShadow* p)
{
	PortalVideo* v = p->video;
	if (!v->haveFormat)
		return FALSE;
	if (!p->physical || p->options.kde || p->options.hyprland)
		return pw_stream_set_active(v->stream, false) >= 0;

	const UINT64 end = GetTickCount64() + 1600;
	while (pw_stream_get_state(v->stream, nullptr) != PW_STREAM_STATE_STREAMING)
	{
		if (GetTickCount64() >= end || !iterate(v, 40) ||
		    !portal_session_dispatch(p->session, FALSE) || portal_session_locked(p->session) ||
		    !portal_session_dispatch(p->physical->session, FALSE) ||
		    portal_session_locked(p->physical->session))
			return FALSE;
	}
	return TRUE;
}

BOOL portal_video_init(PortalShadow* p)
{
	PortalVideo* v = calloc(1, sizeof(*v));
	if (!v)
		return FALSE;
	p->video = v;
	v->owner = p;
	const PortalStream* source = portal_session_stream(p->session);
	v->embedded = source->cursorMode == 2;
	WLog_INFO(TAG, "Wayland pointer: %s", v->embedded ? "embedded" : "metadata");
	pw_init(nullptr, nullptr);
	v->loop = pw_loop_new(nullptr);
	if (!v->loop || !(v->context = pw_context_new(v->loop, nullptr, 0)))
		return FALSE;
	const int fd = portal_session_take_pipewire_fd(p->session);
	if (fd < 0 || !(v->core = pw_context_connect_fd(v->context, fd, nullptr, 0)))
		return FALSE;
	pw_core_add_listener(v->core, &v->coreListener, &core_events, v);
	struct pw_properties* props =
	    pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture",
	                      PW_KEY_MEDIA_ROLE, "Screen", nullptr);
	if (!props)
		return FALSE;
	if (source->serial)
		pw_properties_setf(props, PW_KEY_TARGET_OBJECT, "%" PRIu64, source->serial);
	v->stream = pw_stream_new(v->core, "Console RDP", props);
	if (!v->stream)
		return FALSE;
	pw_stream_add_listener(v->stream, &v->streamListener, &stream_events, v);
	uint8_t storage[1024] = { 0 };
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
	const struct spa_rectangle size = SPA_RECTANGLE(source->width, source->height);
	/* XDPH changes its producer format immediately on an output modeset.
	 * Keep the consumer range open, validating exact pixels in on_param_changed. */
	const struct spa_pod* params[2] = {
		portal_stream_format(&b, &size, source->dynamic && !source->hyprland), nullptr
	};
	if (!params[0])
		return FALSE;
	uint32_t count = 1;
	if (source->dynamic && source->kde && (size.width != 1920 || size.height != 1080))
	{
		/* Keep exact size first for compositors supporting native negotiation. */
		const struct spa_rectangle initial = SPA_RECTANGLE(1920, 1080);
		params[1] = portal_stream_format(&b, &initial, TRUE);
		if (!params[1])
			return FALSE;
		count++;
	}
	if (pw_stream_connect(v->stream, PW_DIRECTION_INPUT, source->serial ? PW_ID_ANY : source->node,
	                      PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
	                          PW_STREAM_FLAG_DONT_RECONNECT,
	                      params, count) < 0)
		return FALSE;
	const UINT64 end = GetTickCount64() + (source->dynamic ? 3000 : 10000);
	while (!v->haveFormat && GetTickCount64() < end)
	{
		if (!iterate(v, 100) || !portal_session_dispatch(p->session, FALSE))
			return FALSE;
	}
	if (!finish_format(p))
	{
		WLog_ERR(TAG, "No usable PipeWire format for this output");
		return FALSE;
	}
	p->paddedWidth = p->width;
	p->paddedHeight = p->height;
	const char* aspect = source->dynamic ? nullptr : getenv("FREERDP_SHADOW_ASPECT");
	if (aspect && *aspect && !pad_aspect(aspect, &p->paddedWidth, &p->paddedHeight))
		WLog_WARN(TAG, "Ignoring oversized or invalid aspect ratio");
	p->content.left = (UINT16)((p->paddedWidth - p->width) / 2);
	p->content.top = (UINT16)((p->paddedHeight - p->height) / 2);
	p->content.right = (UINT16)(p->content.left + p->width);
	p->content.bottom = (UINT16)(p->content.top + p->height);
	return TRUE;
}

int portal_video_fd(PortalShadow* p)
{
	return pw_loop_get_fd(p->video->loop);
}

BOOL portal_video_dispatch(PortalShadow* p, BOOL active, BOOL refresh)
{
	PortalVideo* v = p->video;
	rdpShadowSurface* surface = p->common.server->surface;
	if (!surface)
		return FALSE;
	if (active != v->active)
	{
		v->active = active;
		v->fullPaint = TRUE;
		v->haveSequence = FALSE;
		refresh = TRUE;
		if (pw_stream_set_active(v->stream, active != FALSE) < 0)
			return FALSE;
		if (!active)
		{
			EnterCriticalSection(&surface->lock);
			memset(surface->data, 0, (size_t)surface->scanline * surface->height);
			region16_clear(&surface->invalidRegion);
			LeaveCriticalSection(&surface->lock);
			v->pending = FALSE;
			free(v->cursorPixels);
			v->cursorPixels = nullptr;
		}
	}
	/* A virtual display also feeds the mirror before peer activation and
	 * during reconnect grace. Give each subscriber a complete first frame. */
	const BOOL subscribed =
	    active && (!p->physical || InterlockedCompareExchange(&p->physical->active, 0, 0) > 0);
	if (subscribed && !v->subscribed)
		refresh = TRUE;
	v->subscribed = subscribed;
	if (subscribed && refresh)
	{
		v->cursorResend = TRUE;
		v->cursorX = v->cursorY = -1;
		if (v->embedded)
		{
			const BYTE clear[4] = { 0 };
			portal_cursor_send_shape(v, clear, 1, 1, 0, 0);
		}
		else if (v->cursorPixels)
			portal_cursor_send_shape(v, v->cursorPixels, v->cursorWidth, v->cursorHeight,
			                         v->cursorXHot, v->cursorYHot);
		else
			portal_cursor_send_default(v);
		const RECTANGLE_16 bounds = { 0, 0, (UINT16)p->paddedWidth, (UINT16)p->paddedHeight };
		EnterCriticalSection(&surface->lock);
		v->pending = region16_union_rect(&surface->invalidRegion, &surface->invalidRegion, &bounds);
		LeaveCriticalSection(&surface->lock);
	}
	const UINT64 captured = GetTickCount64();
	if (!iterate(v, 0))
		return FALSE;
	if (v->pending && active)
	{
		EnterCriticalSection(&surface->lock);
		surface->capturedAt = captured;
		LeaveCriticalSection(&surface->lock);
	}
	if (active && p->mirror && !portal_mirror_present(p->mirror, surface, v->pending))
		return FALSE;
	if (v->pending && active)
	{
		if (subscribed)
			shadow_subsystem_frame_update(p->physical ? &p->physical->common : &p->common);
		EnterCriticalSection(&surface->lock);
		region16_clear(&surface->invalidRegion);
		LeaveCriticalSection(&surface->lock);
		v->pending = FALSE;
	}
	return TRUE;
}

void portal_video_uninit(PortalShadow* p)
{
	PortalVideo* v = p->video;
	if (!v)
		return;
	if (v->stream)
	{
		spa_hook_remove(&v->streamListener);
		pw_stream_destroy(v->stream);
	}
	if (v->core)
	{
		spa_hook_remove(&v->coreListener);
		pw_core_disconnect(v->core);
	}
	if (v->context)
		pw_context_destroy(v->context);
	if (v->loop)
		pw_loop_destroy(v->loop);
	pw_deinit();
	free(v->cursorPixels);
	free(v);
	p->video = nullptr;
}

BOOL portal_video_resize(PortalShadow* p, UINT32 w, UINT32 h)
{
	PortalVideo* v = p->video;
	if (!v || !p->physical || v->active || v->failed)
		return FALSE;
	if (w == p->width && h == p->height)
		return TRUE;
	uint8_t storage[1024] = { 0 };
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
	const struct spa_rectangle size = SPA_RECTANGLE(w, h);
	const struct spa_pod* params[] = { portal_stream_format(
		&b, &size, !p->options.hyprland && !p->fixedVirtual) };
	p->options.width = w;
	p->options.height = h;
	v->resizing = TRUE;
	v->haveFormat = FALSE;
	if (!params[0] || pw_stream_update_params(v->stream, params, ARRAYSIZE(params)) < 0 ||
	    pw_stream_set_active(v->stream, true) < 0)
		return FALSE;
	const UINT64 deadline = GetTickCount64() + 2500;
	while (!v->haveFormat && GetTickCount64() < deadline)
	{
		if (!iterate(v, 40) || !portal_session_dispatch(p->session, FALSE) ||
		    portal_session_locked(p->session))
			return FALSE;
	}
	v->resizing = FALSE;
	if (!finish_format(p))
		return FALSE;
	p->paddedWidth = w;
	p->paddedHeight = h;
	p->content = (RECTANGLE_16){ 0, 0, (UINT16)w, (UINT16)h };
	return TRUE;
}

/* Wait for the new head's actual pixels before announcing the new layout.
 * The first publication is postponed until the peer has been activated. */
BOOL portal_video_prime(PortalShadow* p)
{
	PortalVideo* v = p->video;
	if (!p->physical || !v || !v->haveFormat || !p->mirror ||
	    pw_stream_set_active(v->stream, true) < 0)
		return FALSE;
	v->fresh = FALSE;
	v->active = TRUE;
	v->fullPaint = TRUE;
	v->haveSequence = FALSE;
	const UINT64 end = GetTickCount64() + 2000;
	while (!v->fresh && GetTickCount64() < end)
	{
		if (!portal_session_dispatch(p->session, FALSE) || portal_session_locked(p->session) ||
		    !portal_session_dispatch(p->physical->session, FALSE) ||
		    portal_session_locked(p->physical->session) || !iterate(v, 40))
			return FALSE;
	}
	return v->fresh && portal_mirror_present(p->mirror, p->common.server->surface, TRUE);
}
