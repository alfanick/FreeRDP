/* SPDX-License-Identifier: Apache-2.0 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <winpr/sysinfo.h>
#include <winpr/thread.h>
#include <freerdp/codec/progressive.h>
#include <freerdp/settings_types.h>

typedef struct
{
	DWORD owner;
	UINT32 jobs;
	UINT64 start;
	BOOL invalid;
} Observer;

static void observed(void* user, UINT64 queueNs)
{
	Observer* observer = user;
	observer->jobs++;
	if (observer->owner != GetCurrentThreadId() ||
	    queueNs > winpr_GetTickCount64NS() - observer->start)
		observer->invalid = TRUE;
}

/* Simple Progressive uses the RFX encoder. Refinement uses a second
 * implementation for FIRST and UPGRADE. Cross its 128-tile batch boundary
 * with 17 x 8 tiles, clipped edges and a padded source stride. */
static BOOL check_workers(BOOL refinement)
{
	enum
	{
		width = 1053,
		height = 475,
		stride = width * 4 + 12,
		size = stride * height
	};
	BYTE* src = malloc(size);
	PROGRESSIVE_CONTEXT* enc = progressive_context_new(TRUE);
	PROGRESSIVE_CONTEXT* baseline =
	    progressive_context_new_ex(TRUE, THREADING_FLAGS_DISABLE_THREADS);
	Observer serial = { .owner = GetCurrentThreadId() };
	BOOL ok = FALSE;
	if (!src || !enc || !baseline ||
	    !progressive_context_set_refinement(enc, refinement, refinement) ||
	    !progressive_context_set_refinement(baseline, refinement, refinement) ||
	    !progressive_context_set_compression(enc, 3) ||
	    !progressive_context_set_compression(baseline, 3) ||
	    !progressive_context_set_workers(baseline, 4, observed, &serial))
		goto out;

	for (size_t i = 0; i < size; i++)
		src[i] = (BYTE)((i * 31) ^ (i >> 7));

	const UINT32 limits[] = { 3, 1, 2, 0 };
	for (size_t i = 0; i < ARRAYSIZE(limits); i++)
	{
		const UINT32 limit = limits[i];
		Observer obs = { .owner = GetCurrentThreadId(), .start = winpr_GetTickCount64NS() };
		if (!progressive_context_set_workers(enc, limit, observed, &obs))
			goto out;
		/* Exercise the same reference history in both contexts. Change part
		 * of every tile so all tiles have residuals in the upgrade pass. */
		for (size_t offset = 0; offset < size; offset += 32)
			src[offset] ^= (BYTE)(0x57 + i);
		for (unsigned pass = 0; pass <= (unsigned)refinement; pass++)
		{
			BYTE* got = nullptr;
			BYTE* want = nullptr;
			UINT32 gotSize = 0;
			UINT32 wantSize = 0;
			obs.jobs = 0;
			const int a =
			    pass ? progressive_compress_upgrade(enc, src, size, PIXEL_FORMAT_BGRX32, width,
			                                        height, stride, nullptr, &got, &gotSize)
			         : progressive_compress(enc, src, size, PIXEL_FORMAT_BGRX32, width, height,
			                                stride, nullptr, &got, &gotSize);
			const int b =
			    pass ? progressive_compress_upgrade(baseline, src, size, PIXEL_FORMAT_BGRX32, width,
			                                        height, stride, nullptr, &want, &wantSize)
			         : progressive_compress(baseline, src, size, PIXEL_FORMAT_BGRX32, width, height,
			                                stride, nullptr, &want, &wantSize);
			const UINT32 expected = (limit == 1) ? 0 : limit * (refinement ? 2U : 1U);
			if (a != 1 || b != 1 || gotSize != wantSize || memcmp(got, want, gotSize) ||
			    obs.invalid || serial.jobs || (limit ? obs.jobs != expected : obs.jobs < 2))
			{
				fprintf(stderr, "refinement=%d pass=%u limit=%u jobs=%u serial=%u sizes=%u,%u\n",
				        refinement, pass, limit, obs.jobs, serial.jobs, gotSize, wantSize);
				goto out;
			}
		}
	}
	ok = TRUE;
out:
	free(src);
	progressive_context_free(enc);
	progressive_context_free(baseline);
	return ok;
}

int TestFreeRDPCodecWorkers(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	return check_workers(FALSE) && check_workers(TRUE) ? 0 : -1;
}
