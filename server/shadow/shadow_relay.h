/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FREERDP_SHADOW_RELAY_H
#define FREERDP_SHADOW_RELAY_H

#include <winpr/wtypes.h>
#include <stdlib.h>
#include <errno.h>

/* Local control datagram, v1. Only the owner of the disposable Shadow runtime
 * can submit these. All timing uses milliseconds. Unavailable fields are zero.
 * Keep decoding and message cadence separate from network delay and loss. */
typedef struct
{
	UINT64 updated;
	UINT32 interval, bytes, rtt, queued, decode, limited;
	UINT32 http, ice, sctp, cwnd, rwnd, buffered;
	UINT32 gap, jitter, present;
} ShadowRelaySample;

static inline BOOL shadow_relay_fresh(const ShadowRelaySample* s, UINT64 now)
{
	return s && s->updated && now >= s->updated && now - s->updated < 3000;
}

static inline UINT32 shadow_relay_rate(const ShadowRelaySample* s)
{
	return s->interval ? (UINT32)(8ULL * s->bytes / s->interval) : 0;
}

static inline BOOL shadow_relay_parse(ShadowRelaySample* sample, const char* data, UINT64 now)
{
	ShadowRelaySample s = { .updated = now };
	UINT32* fields[] = { &s.interval, &s.bytes,    &s.rtt, &s.queued, &s.decode,
		                 &s.limited,  &s.http,     &s.ice, &s.sctp,   &s.cwnd,
		                 &s.rwnd,     &s.buffered, &s.gap, &s.jitter, &s.present };
	const size_t count = sizeof(fields) / sizeof(fields[0]);
	for (size_t i = 0; i < count; i++)
	{
		if (*data < '0' || *data > '9')
			return FALSE;
		char* end = NULL;
		errno = 0;
		const unsigned long value = strtoul(data, &end, 10);
		if (errno || value > UINT32_MAX || *end != (i + 1 == count ? '\0' : ' '))
			return FALSE;
		*fields[i] = (UINT32)value;
		data = end + 1;
	}
	if (s.interval < 120 || s.interval > 8000 || s.bytes > 1073741824 || !s.rtt || s.rtt > 60000 ||
	    s.queued > 67108864 || s.decode > 67108864 || s.limited > 1 || s.http > 60000 ||
	    s.ice > 60000 || s.sctp > 60000 || s.gap > 60000 || s.jitter > 60000 || s.present > 60000)
		return FALSE;
	*sample = s;
	return TRUE;
}

#endif /* FREERDP_SHADOW_RELAY_H */
