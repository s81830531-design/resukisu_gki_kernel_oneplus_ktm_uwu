/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KTM_MEMA_STAT_MATH_H
#define KTM_MEMA_STAT_MATH_H
#ifdef KTM_MEMA_HOST_TEST
#include <stdint.h>
#include <stdbool.h>
typedef uint64_t u64;
typedef uint32_t u32;
#else
#include <linux/types.h>
#endif

/* Timestamps are monotonic microseconds, matching the original cpu_load
 * timebase. Keeping frequency*time unnormalized avoids per-event division.
 */
struct ktm_mema_counters {
	u64 last_us;
	u64 total_us;
	u64 busy_us;
	u64 weighted_khz_us;
	u32 frequency_khz;
	u32 maximum_khz;
	bool idle;
	bool running;
	bool fault;
};

static inline void ktm_mema_account(struct ktm_mema_counters *s, u64 now_us)
{
	u64 delta, weight = 0;

	if (!s->running)
		return;
	if (now_us < s->last_us)
		goto fault;
	delta = now_us - s->last_us;
	if (!s->idle && s->frequency_khz) {
		if (delta > ~(u64)0 / s->frequency_khz)
			goto fault;
		weight = delta * s->frequency_khz;
	}
	if (s->total_us > ~(u64)0 - delta ||
	    (!s->idle && s->busy_us > ~(u64)0 - delta) ||
	    s->weighted_khz_us > ~(u64)0 - weight)
		goto fault;
	s->total_us += delta;
	if (!s->idle)
		s->busy_us += delta;
	s->weighted_khz_us += weight;
	s->last_us = now_us;
	return;
fault:
	s->fault = true;
	s->running = false;
}

static inline void ktm_mema_reset(struct ktm_mema_counters *s, u64 now_us)
{
	s->last_us = now_us;
	s->total_us = 0;
	s->busy_us = 0;
	s->weighted_khz_us = 0;
	s->idle = false;
	s->fault = false;
	s->running = s->frequency_khz && s->maximum_khz;
}
#endif
