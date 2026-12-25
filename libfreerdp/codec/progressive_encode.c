/* Modified by the Console RDP project, 2026. */
/**
 * FreeRDP: RemoteFX Progressive encoder, [MS-RDPEGFX] 3.2.8.1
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
#include <freerdp/codec/progressive.h>
#include <freerdp/primitives.h>
#include <winpr/sysinfo.h>

#include "progressive.h"
#include "rfx_bitstream.h"
#include "rfx_constants.h"
#include "rfx_differential.h"
#include "rfx_encode.h"
#include "rfx_rlgr.h"

#define LL3_OFFSET 4015
#define TILE_PIXELS 4096
#define TILE_COMPONENTS 3
#define MAX_BATCH 128

/* Keep all references in the same units across changes in compression level.
 * The last band uses floor division, the other bands truncate towards zero. */
static const UINT16 bandEnd[] = { 1023, 2046, 3007, 3279, 3551, 3807, 3879, 3951, 4015, 4096 };
static const BYTE quantShift[] = { 7, 7, 8, 6, 6, 7, 5, 5, 5, 5 };

typedef struct
{
	BYTE pixels[TILE_PIXELS * 4];
	INT8 residual[TILE_COMPONENTS][TILE_PIXELS];
	UINT32 level;
} REFINEMENT;

typedef struct
{
	INT16 coeff[TILE_COMPONENTS][TILE_PIXELS];
} REFERENCE;

typedef struct
{
	REFERENCE* ref;
	REFINEMENT* pending;
} ENCODER_TILE;

struct S_PROGRESSIVE_ENCODER
{
	UINT32 width;
	UINT32 height;
	UINT32 format;
	UINT32 columns;
	UINT32 count;
	ENCODER_TILE tiles[];
};

typedef struct
{
	PROGRESSIVE_CONTEXT* ctx;
	ENCODER_TILE* tile;
	const BYTE* src;
	UINT32 stride;
	RECTANGLE_16 rect;
	BOOL upgrade;
	BOOL difference;
	BYTE* payload;
	UINT16 lengths[6];
	UINT32 size;
} TILE_JOB;

static RECTANGLE_16 tile_rect(const PROGRESSIVE_ENCODER* enc, UINT32 idx)
{
	const UINT32 x = (idx % enc->columns) * 64;
	const UINT32 y = (idx / enc->columns) * 64;
	const RECTANGLE_16 r = { (UINT16)x, (UINT16)y, (UINT16)MIN(x + 64, enc->width),
		                     (UINT16)MIN(y + 64, enc->height) };
	return r;
}

void progressive_invalidate(PROGRESSIVE_CONTEXT* ctx, const REGION16* region)
{
	if (!ctx || !ctx->encoder)
		return;

	PROGRESSIVE_ENCODER* enc = ctx->encoder;
	for (UINT32 i = 0; i < enc->count; i++)
	{
		const RECTANGLE_16 r = tile_rect(enc, i);
		if (region && !region16_intersects_rect(region, &r))
			continue;
		free(enc->tiles[i].ref);
		free(enc->tiles[i].pending);
		enc->tiles[i].ref = nullptr;
		enc->tiles[i].pending = nullptr;
	}
	if (!region)
	{
		free(enc);
		ctx->encoder = nullptr;
	}
}

BOOL progressive_context_set_refinement(PROGRESSIVE_CONTEXT* ctx, BOOL enabled, BOOL differential)
{
	if (!ctx || !ctx->Compressor)
		return FALSE;
	if (ctx->refinement != enabled || ctx->differential != differential)
		progressive_invalidate(ctx, nullptr);
	ctx->refinement = enabled;
	ctx->differential = differential;
	return TRUE;
}

BOOL progressive_has_pending(const PROGRESSIVE_CONTEXT* ctx)
{
	if (ctx && ctx->encoder)
	{
		for (UINT32 i = 0; i < ctx->encoder->count; i++)
		{
			if (ctx->encoder->tiles[i].pending)
				return TRUE;
		}
	}
	return FALSE;
}

/* Forward 5/3 lifting. At level 1 the extrapolated 65th sample makes the
 * last high coefficient zero. At the other levels mirror the boundary. */
static void forward_line(const INT16* src, size_t step, INT16* low, INT16* high, size_t outStep,
                         size_t n)
{
	const size_t nh = (n - 1) / 2;
	int prev = 0;
	for (size_t i = 0; i < nh; i++)
	{
		const int h = (src[step] - (src[0] + src[2 * step]) / 2) / 2;
		high[i * outStep] = (INT16)h;
		low[i * outStep] = (INT16)(src[0] + (i ? (prev + h) / 2 : h));
		prev = h;
		src += 2 * step;
	}
	if (n == 64)
	{
		low[nh * outStep] = (INT16)(src[0] + prev / 2);
		const int value = 2 * src[step] - src[0];
		low[(nh + 1) * outStep] = (INT16)MIN(INT16_MAX, MAX(INT16_MIN, value));
	}
	else
		low[nh * outStep] = (INT16)(src[0] + prev);
}

static void forward_level(INT16* data, INT16* tmp, size_t n)
{
	const size_t h = (n - 1) / 2;
	const size_t l = n - h;
	INT16* hl = data;
	INT16* lh = hl + h * l;
	INT16* hh = lh + h * l;
	INT16* ll = hh + h * h;
	for (size_t x = 0; x < n; x++)
		forward_line(data + x, n, tmp + x, tmp + l * n + x, n, n);
	for (size_t y = 0; y < l; y++)
		forward_line(tmp + y * n, 1, ll + y * l, hl + y * h, 1, n);
	for (size_t y = 0; y < h; y++)
		forward_line(tmp + (l + y) * n, 1, lh + y * l, hh + y * h, 1, n);
}

static void transform(INT16* data, INT16* tmp)
{
	forward_level(data, tmp, 64);
	forward_level(data + 3007, tmp, 33);
	forward_level(data + 3807, tmp, 17);

	size_t start = 0;
	for (size_t band = 0; band < ARRAYSIZE(bandEnd); band++)
	{
		const UINT32 shift = quantShift[band];
		const int half = 1 << (shift - 1);
		const int limit = INT16_MAX >> shift;
		for (; start < bandEnd[band]; start++)
		{
			const int q = (data[start] + half) >> shift;
			data[start] = (INT16)MIN(q, limit);
		}
	}
}

/* [MS-RDPEGFX] 3.2.8.1.4 compares the zero counts in the high luma bands.
 * Also require that the difference fits the decoder's signed 16-bit domain. */
static BOOL use_difference(const REFERENCE* ref, const INT16* const planes[])
{
	if (!ref)
		return FALSE;
	int gain = 0;
	for (size_t i = 0; i < LL3_OFFSET; i++)
		gain += (planes[0][i] == ref->coeff[0][i]) - (planes[0][i] == 0);
	if (gain <= 0)
		return FALSE;

	for (size_t c = 0; c < TILE_COMPONENTS; c++)
	{
		size_t i = 0;
		for (size_t b = 0; b < ARRAYSIZE(bandEnd); b++)
		{
			const int limit = 1 << (15 - quantShift[b]);
			for (; i < bandEnd[b]; i++)
			{
				const int diff = planes[c][i] - ref->coeff[c][i];
				if (diff < -limit || diff >= limit)
					return FALSE;
			}
		}
	}
	return TRUE;
}

/* Pack the residual magnitude (0..31), sign and whether an earlier pass
 * sent the sign. The latter selects RAW instead of SRL during refinement.
 * Never use the cumulative reference to infer the sign of a difference. */
#define RAW_MARKER 32

/* The preview defers five detail bits and four low-frequency bits.
 * FIRST, UPGRADE and the wire quantizer must use the same mapping. */
static UINT32 progressive_bits(UINT32 level, BOOL ll)
{
	if (level == 5 && ll)
		return 4;
	return ll ? level / 2 : level;
}

static BOOL quantize(INT16* values, INT16* ref, INT8* residual, UINT32 level, BOOL diff)
{
	BOOL detail = FALSE;
	for (size_t i = 0; i < TILE_PIXELS; i++)
	{
		const int base = diff ? ref[i] : 0;
		const int value = values[i] - base;
		const BOOL ll = i >= LL3_OFFSET;
		const UINT32 bits = progressive_bits(level, ll);
		const int scale = 1 << bits;
		const int q = ll ? (value >> bits) : (value / scale);
		values[i] = (INT16)q;
		if (ref)
			ref[i] = (INT16)(base + q * scale);
		if (residual)
		{
			const int rem = value - q * scale;
			detail |= rem != 0;
			const int marker = (q || ll) ? RAW_MARKER : 0;
			residual[i] = (INT8)(rem < 0 ? rem - marker : rem + marker);
		}
	}
	rfx_differential_encode(values + LL3_OFFSET, TILE_PIXELS - LL3_OFFSET);
	return detail;
}

static BOOL encode_first(TILE_JOB* job)
{
	ENCODER_TILE* tile = job->tile;
	const UINT32 level = job->ctx->compressionLevel;
	const UINT32 w = job->rect.right - job->rect.left;
	const UINT32 h = job->rect.bottom - job->rect.top;
	const BOOL useRef = job->ctx->differential;
	const BOOL hasRef = tile->ref != nullptr;
	if (useRef && !hasRef && !(tile->ref = malloc(sizeof(REFERENCE))))
		return FALSE;

	const BYTE* src = job->src;
	UINT32 stride = job->stride;
	if (level)
	{
		if (!tile->pending && !(tile->pending = malloc(sizeof(REFINEMENT))))
			return FALSE;
		tile->pending->level = level;
		for (size_t y = 0; y < h; y++)
			memcpy(tile->pending->pixels + y * w * 4, src + y * stride, w * 4);
		src = tile->pending->pixels;
		stride = w * 4;
	}

	DECLSPEC_ALIGN(32) INT16 data[TILE_COMPONENTS][TILE_PIXELS];
	INT16 tmp[TILE_PIXELS];
	INT16* planes[] = { data[0], data[1], data[2] };
	const INT16* in[] = { data[0], data[1], data[2] };
	static const prim_size_t roi = { 64, 64 };
	if (!rfx_encode_format_rgb(src, w, h, stride, job->ctx->encoder->format, nullptr, data[0],
	                           data[1], data[2]))
		return FALSE;
	const primitives_t* prims = primitives_get();
	if (prims->RGBToYCbCr_16s16s_P3P3(in, 128, planes, 128, &roi) != PRIMITIVES_SUCCESS)
		return FALSE;
	for (size_t c = 0; c < TILE_COMPONENTS; c++)
		transform(data[c], tmp);

	job->difference = hasRef && use_difference(tile->ref, in);
	BOOL detail = FALSE;
	for (size_t c = 0; c < TILE_COMPONENTS; c++)
	{
		detail |= quantize(data[c], useRef ? tile->ref->coeff[c] : nullptr,
		                   level ? tile->pending->residual[c] : nullptr, level, job->difference);
		const int rc = rfx_rlgr_encode(RLGR1, data[c], TILE_PIXELS, job->payload + job->size, 8192);
		if (rc < 1 || rc >= 8192)
			return FALSE;
		job->lengths[c] = (UINT16)rc;
		job->size += (UINT32)rc;
	}
	if (!detail)
	{
		free(tile->pending);
		tile->pending = nullptr;
	}
	return TRUE;
}

/* [MS-RDPEGFX] 3.1.8.1.5.1. The run counter spans all non-LL bands. */
static void write_run(RFX_BITSTREAM* stream, UINT32* kp, UINT32 zeros)
{
	UINT32 k = *kp / 8;
	while (zeros >= (1u << k))
	{
		rfx_bitstream_put_bits(stream, 0, 1);
		zeros -= 1u << k;
		*kp = MIN(80, *kp + 4);
		k = *kp / 8;
	}
	rfx_bitstream_put_bits(stream, 1, 1);
	rfx_bitstream_put_bits(stream, zeros, k);
	*kp = (*kp > 6) ? *kp - 6 : 0;
}

static BOOL encode_upgrade(TILE_JOB* job)
{
	ENCODER_TILE* tile = job->tile;
	const REFINEMENT* pending = tile->pending;
	const UINT32 level = pending->level;
	for (size_t c = 0; c < TILE_COMPONENTS; c++)
	{
		BYTE raw[PROGRESSIVE_RAW_BYTES] = WINPR_C_ARRAY_INIT;
		RFX_BITSTREAM srlStream = WINPR_C_ARRAY_INIT;
		RFX_BITSTREAM rawStream = WINPR_C_ARRAY_INIT;
		rfx_bitstream_attach(&srlStream, job->payload + job->size, PROGRESSIVE_SRL_BYTES);
		rfx_bitstream_attach(&rawStream, raw, sizeof(raw));
		UINT32 kp = 8;
		UINT32 zeros = 0;

		for (size_t i = 0; i < TILE_PIXELS; i++)
		{
			const int code = pending->residual[c][i];
			const int mag = abs(code);
			const UINT32 bits = progressive_bits(level, i >= LL3_OFFSET);
			const UINT32 rem = (UINT32)(mag % RAW_MARKER);
			if (tile->ref)
			{
				const int delta = code < 0 ? -(int)rem : (int)rem;
				tile->ref->coeff[c][i] = (INT16)(tile->ref->coeff[c][i] + delta);
			}
			if (mag >= RAW_MARKER)
				rfx_bitstream_put_bits(&rawStream, rem, bits);
			else if (rem == 0)
				zeros++;
			else
			{
				write_run(&srlStream, &kp, zeros);
				zeros = 0;
				rfx_bitstream_put_bits(&srlStream, code < 0, 1);
				rfx_bitstream_put_bits(&srlStream, 0, rem - 1);
				if (rem < ((1u << bits) - 1))
					rfx_bitstream_put_bits(&srlStream, 1, 1);
			}
		}
		if (zeros > 0)
			write_run(&srlStream, &kp, zeros);
		if (rfx_bitstream_eos(&srlStream))
			return FALSE;

		/* The SRL stream always ends with an extra byte of zeros. */
		const UINT16 srlLen = (UINT16)(rfx_bitstream_get_processed_bytes(&srlStream) + 1);
		const UINT16 rawLen = (UINT16)rfx_bitstream_get_processed_bytes(&rawStream);
		job->lengths[2 * c] = srlLen;
		job->lengths[2 * c + 1] = rawLen;
		job->size += srlLen;
		memcpy(job->payload + job->size, raw, rawLen);
		job->size += rawLen;
	}
	free(tile->pending);
	tile->pending = nullptr;
	return TRUE;
}

static void encode_tile(TILE_JOB* job)
{
	const int capacity = job->upgrade ? PROGRESSIVE_ENCODE_BUFFER_SIZE : 3 * 8192;
	job->payload = BufferPool_Take(job->ctx->bufferPool, capacity);
	if (!job->payload)
		return;
	memset(job->payload, 0, (size_t)capacity);
	if (!(job->upgrade ? encode_upgrade(job) : encode_first(job)))
		job->size = 0;
}

static BOOL write_tile(wStream* s, const TILE_JOB* job)
{
	const BOOL first = !job->upgrade && (job->ctx->compressionLevel > 0);
	const UINT16 type = job->upgrade
	                        ? PROGRESSIVE_WBT_TILE_UPGRADE
	                        : (first ? PROGRESSIVE_WBT_TILE_FIRST : PROGRESSIVE_WBT_TILE_SIMPLE);
	const UINT32 size = (job->upgrade ? 26u : (first ? 23u : 22u)) + job->size;
	if (!job->size || !Stream_EnsureRemainingCapacity(s, size))
		return FALSE;
	Stream_Write_UINT16(s, type);
	Stream_Write_UINT32(s, size);
	Stream_Zero(s, 3); /* All three components use quant table 0. */
	Stream_Write_UINT16(s, job->rect.left / 64);
	Stream_Write_UINT16(s, job->rect.top / 64);
	if (!job->upgrade)
		Stream_Write_UINT8(s, job->difference ? RFX_TILE_DIFFERENCE : 0);
	if (first || job->upgrade)
		Stream_Write_UINT8(s, first ? 0 : 0xFF);
	for (size_t i = 0; i < (job->upgrade ? 6u : 4u); i++)
		Stream_Write_UINT16(s, job->lengths[i]);
	Stream_Write(s, job->payload, job->size);
	return TRUE;
}

typedef struct
{
	TILE_JOB* jobs;
	UINT32 count;
	UINT32 step;
	UINT64 queueNs;
} TILE_RANGE;

static void CALLBACK encode_range(WINPR_ATTR_UNUSED PTP_CALLBACK_INSTANCE instance, void* context,
                                  WINPR_ATTR_UNUSED PTP_WORK work)
{
	TILE_RANGE* range = context;
	if (range->queueNs)
	{
		const UINT64 now = winpr_GetTickCount64NS();
		range->queueNs = now > range->queueNs ? now - range->queueNs : 0;
	}
	for (UINT32 i = 0; i < range->count; i += range->step)
		encode_tile(&range->jobs[i]);
}

/* Interleave adjacent tiles across the available jobs. Finish every range
 * before writing the tiles in wire order, including on failure. */
static BOOL encode_batch(PROGRESSIVE_CONTEXT* ctx, TILE_JOB* jobs, UINT32 count)
{
	const RFX_CONTEXT_PRIV* priv = ctx->rfx_context->priv;
	const UINT32 limit = priv->workerLimit;
	const UINT32 workers = !priv->UseThreads ? 1 : limit ? MIN(count, limit) : count;
	TILE_RANGE ranges[MAX_BATCH];
	BOOL ok = TRUE;
	for (UINT32 i = 0; i < workers; i++)
	{
		TILE_RANGE* range = &ranges[i];
		*range = (TILE_RANGE){ &jobs[i], count - i, workers, 0 };
		PTP_WORK work = workers > 1 ? CreateThreadpoolWork(encode_range, range, nullptr) : nullptr;
		ctx->work_objects[i] = work;
		if (work)
		{
			if (priv->workerObserved)
				range->queueNs = winpr_GetTickCount64NS();
			SubmitThreadpoolWork(work);
		}
		else
			encode_range(nullptr, range, nullptr);
	}
	for (UINT32 i = 0; i < workers; i++)
	{
		const PTP_WORK work = ctx->work_objects[i];
		if (work)
		{
			WaitForThreadpoolWorkCallbacks(work, FALSE);
			CloseThreadpoolWork(work);
			if (priv->workerObserved)
				priv->workerObserved(priv->workerUser, ranges[i].queueNs);
		}
	}
	for (UINT32 i = 0; i < count; i++)
	{
		if (ok && !write_tile(ctx->buffer, &jobs[i]))
			ok = FALSE;
		if (jobs[i].payload)
			BufferPool_Return(ctx->bufferPool, jobs[i].payload);
	}
	return ok;
}

static BOOL unchanged(const REFINEMENT* pending, const RECTANGLE_16* r, const BYTE* src,
                      UINT32 stride)
{
	const size_t bytes = (r->right - r->left) * 4u;
	for (size_t y = 0; y < (size_t)(r->bottom - r->top); y++)
	{
		if (memcmp(pending->pixels + y * bytes, src + y * stride, bytes) != 0)
			return FALSE;
	}
	return TRUE;
}

static BOOL write_header(PROGRESSIVE_CONTEXT* ctx, const RECTANGLE_16* rects, UINT16 numRects,
                         UINT16 count, UINT32 level)
{
	wStream* s = ctx->buffer;
	Stream_ResetPosition(s);
	if (!Stream_EnsureRemainingCapacity(s, 73ull + numRects * 8ull))
		return FALSE;
	Stream_Write_UINT16(s, PROGRESSIVE_WBT_SYNC);
	Stream_Write_UINT32(s, 12);
	Stream_Write_UINT32(s, 0xCACCACCA);
	Stream_Write_UINT16(s, 0x0100);
	Stream_Write_UINT16(s, PROGRESSIVE_WBT_CONTEXT);
	Stream_Write_UINT32(s, 10);
	Stream_Write_UINT8(s, 0);
	Stream_Write_UINT16(s, 64);
	Stream_Write_UINT8(s, RFX_SUBBAND_DIFFING);
	Stream_Write_UINT16(s, PROGRESSIVE_WBT_FRAME_BEGIN);
	Stream_Write_UINT32(s, 12);
	Stream_Write_UINT32(s, ctx->rfx_context->frameIdx++);
	Stream_Write_UINT16(s, 1);

	Stream_Write_UINT16(s, PROGRESSIVE_WBT_REGION);
	Stream_Zero(s, 4); /* block length, filled after all tiles */
	Stream_Write_UINT8(s, 64);
	Stream_Write_UINT16(s, numRects);
	Stream_Write_UINT8(s, 1);
	Stream_Write_UINT8(s, level ? 1 : 0);
	Stream_Write_UINT8(s, RFX_DWT_REDUCE_EXTRAPOLATE);
	Stream_Write_UINT16(s, count);
	Stream_Zero(s, 4); /* size of tile data */
	for (UINT16 i = 0; i < numRects; i++)
	{
		const RECTANGLE_16* r = &rects[i];
		Stream_Write_UINT16(s, r->left);
		Stream_Write_UINT16(s, r->top);
		Stream_Write_UINT16(s, r->right - r->left);
		Stream_Write_UINT16(s, r->bottom - r->top);
	}

	/* RFX_COMPONENT_CODEC_QUANT in wire order, corresponding to quantShift. */
	static const BYTE quant[] = { 0x66, 0x66, 0x77, 0x88, 0x98 };
	Stream_Write(s, quant, sizeof(quant));
	if (level)
	{
		const UINT32 detail = progressive_bits(level, FALSE);
		const UINT32 low = progressive_bits(level, TRUE);
		Stream_Write_UINT8(s, (BYTE)(100 - level * 15));
		for (size_t c = 0; c < TILE_COMPONENTS; c++)
		{
			Stream_Write_UINT8(s, (BYTE)((detail << 4) | low));
			for (size_t b = 1; b < 5; b++)
				Stream_Write_UINT8(s, (BYTE)(detail * 0x11));
		}
	}
	return TRUE;
}

static int encode_frame(PROGRESSIVE_CONTEXT* ctx, const BYTE* src, UINT32 stride,
                        const REGION16* region, BOOL upgrade, BYTE** out, UINT32* outSize)
{
	PROGRESSIVE_ENCODER* enc = ctx->encoder;
	TILE_JOB* jobs = calloc(enc->count, sizeof(TILE_JOB));
	if (!jobs)
		return -1;
	int result = -1;
	REGION16 dirty;
	region16_init(&dirty);
	UINT16 count = 0;
	for (UINT32 i = 0; i < enc->count; i++)
	{
		ENCODER_TILE* tile = &enc->tiles[i];
		if (upgrade && !tile->pending)
			continue;
		const RECTANGLE_16 r = tile_rect(enc, i);
		if (region && !region16_intersects_rect(region, &r))
			continue;
		const BYTE* pixels = src + (size_t)r.top * stride + r.left * 4;
		if (upgrade && !unchanged(tile->pending, &r, pixels, stride))
		{
			free(tile->pending);
			tile->pending = nullptr;
			continue;
		}

		if (!region16_union_rect(&dirty, &dirty, &r))
			goto out;
		TILE_JOB* job = &jobs[count++];
		job->ctx = ctx;
		job->tile = tile;
		job->rect = r;
		job->src = pixels;
		job->stride = stride;
		job->upgrade = upgrade;
	}
	if (!count)
	{
		result = 0;
		goto out;
	}
	UINT32 numRects = 0;
	const RECTANGLE_16* rects = region16_rects(&dirty, &numRects);
	if (numRects > UINT16_MAX ||
	    !write_header(ctx, rects, (UINT16)numRects, count, upgrade ? 0 : ctx->compressionLevel))
		goto out;
	wStream* s = ctx->buffer;
	const size_t start = Stream_GetPosition(s);
	for (UINT32 i = 0; i < count; i += MAX_BATCH)
	{
		if (!encode_batch(ctx, &jobs[i], MIN(count - i, MAX_BATCH)))
			goto out;
	}
	const size_t end = Stream_GetPosition(s);
	if (end > UINT32_MAX - 6 || !Stream_SetPosition(s, 36))
		goto out;
	Stream_Write_UINT32(s, (UINT32)(end - 34));
	if (!Stream_SetPosition(s, 48))
		goto out;
	Stream_Write_UINT32(s, (UINT32)(end - start));
	if (!Stream_SetPosition(s, end) || !Stream_EnsureRemainingCapacity(s, 6))
		goto out;
	Stream_Write_UINT16(s, PROGRESSIVE_WBT_FRAME_END);
	Stream_Write_UINT32(s, 6);
	*out = Stream_Buffer(s);
	*outSize = (UINT32)Stream_GetPosition(s);
	result = 1;
out:
	region16_uninit(&dirty);
	free(jobs);
	if (result < 0)
		progressive_invalidate(ctx, nullptr);
	return result;
}

int progressive_encode(PROGRESSIVE_CONTEXT* ctx, const BYTE* src, UINT32 format, UINT32 width,
                       UINT32 height, UINT32 stride, const REGION16* region, BYTE** out,
                       UINT32* outSize)
{
	if (ctx->encoder && (ctx->encoder->format != format || ctx->encoder->width != width ||
	                     ctx->encoder->height != height))
		progressive_invalidate(ctx, nullptr);
	if (!ctx->encoder)
	{
		const UINT32 columns = (width + 63) / 64;
		const UINT32 count = columns * ((height + 63) / 64);
		if (count > UINT16_MAX)
			return -1;
		PROGRESSIVE_ENCODER* enc = calloc(1, sizeof(*enc) + count * sizeof(ENCODER_TILE));
		if (!enc)
			return -1;
		enc->columns = columns;
		enc->count = count;
		enc->width = width;
		enc->height = height;
		enc->format = format;
		ctx->encoder = enc;
	}
	return encode_frame(ctx, src, stride, region, FALSE, out, outSize);
}

int progressive_compress_upgrade(PROGRESSIVE_CONTEXT* ctx, const BYTE* src, UINT32 srcSize,
                                 UINT32 format, UINT32 width, UINT32 height, UINT32 stride,
                                 const REGION16* region, BYTE** out, UINT32* outSize)
{
	if (!ctx || !src || !out || !outSize || !ctx->Compressor)
		return -1;
	*out = nullptr;
	*outSize = 0;
	if (!ctx->encoder)
		return 0;
	if (ctx->encoder->format != format || ctx->encoder->width != width ||
	    ctx->encoder->height != height)
	{
		progressive_invalidate(ctx, nullptr);
		return 0;
	}
	if (!stride)
		stride = width * 4;
	if (stride < width * 4 || height > srcSize / stride)
		return -1;
	return encode_frame(ctx, src, stride, region, TRUE, out, outSize);
}
