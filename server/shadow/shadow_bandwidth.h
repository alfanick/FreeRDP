/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_BANDWIDTH_H
#define FREERDP_SHADOW_BANDWIDTH_H

#include <stdint.h>

/* Public controls use whole kbit/s. Shadow stores the pacing rate in UINT32 bit/s. */
#define SHADOW_DEFAULT_KBPS 100000u
#define SHADOW_MIN_KBPS 500u
#define SHADOW_MAX_KBPS (UINT32_MAX / 1000u)

/* Return zero for invalid input, including signs and overflow on 32-bit hosts. */
static inline uint32_t shadow_bandwidth_kbps(const char* text)
{
	uint32_t value = 0;
	for (; text && *text; ++text)
	{
		if (*text < '0' || *text > '9')
			return 0;
		/* The previous digit was already checked against UINT32_MAX / 1000. */
		value = value * 10u + (uint32_t)(*text - '0');
		if (value > SHADOW_MAX_KBPS)
			return 0;
	}
	return value >= SHADOW_MIN_KBPS ? value : 0;
}

#endif /* FREERDP_SHADOW_BANDWIDTH_H */
