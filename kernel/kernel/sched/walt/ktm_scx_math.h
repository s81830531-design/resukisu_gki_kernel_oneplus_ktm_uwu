/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _KTM_SCX_MATH_H
#define _KTM_SCX_MATH_H
#ifdef KTM_SCX_HOST_TEST
#include <stdint.h>
#include <stdbool.h>
typedef uint64_t u64;
typedef uint32_t u32;
typedef int32_t s32;
#else
#include <linux/types.h>
#endif

struct ktm_scx_load_acc {
	u64 ordinary_sum;
	u64 ordinary_max;
	u64 exclusive_max;
	u32 ordinary_count;
};

static inline bool ktm_scx_window_event(u32 flags)
{
	return (flags & 3U) == 1U;
}

static inline void ktm_scx_accumulate(struct ktm_scx_load_acc *acc,
				    u64 load, bool exclusive)
{
	if (exclusive) {
		if (load > acc->exclusive_max)
			acc->exclusive_max = load;
	} else {
		acc->ordinary_sum += load;
		acc->ordinary_count++;
		if (load > acc->ordinary_max)
			acc->ordinary_max = load;
	}
}

static inline u64 ktm_scx_aggregate(const struct ktm_scx_load_acc *acc)
{
	u64 average;

	if (!acc->exclusive_max)
		return acc->ordinary_max;
	average = acc->ordinary_count ?
		acc->ordinary_sum / acc->ordinary_count : 0;
	return average > acc->exclusive_max ? average : acc->exclusive_max;
}

static inline u64 ktm_scx_div_ceil(u64 value, u64 divisor)
{
	return value / divisor + !!(value % divisor);
}

/* Recovered integer rounding; not a floating-point proportional controller. */
static inline u32 ktm_scx_load_to_freq(u64 load, u32 window, u32 capacity,
				     u32 max_freq, u32 target_load)
{
	u64 target_window, divisor, frequency;

	if (!window || !capacity || !max_freq || !target_load || target_load > 100)
		return 0;
	target_window = (u64)window * target_load / 100;
	if (!target_window)
		return 0;
	divisor = ktm_scx_div_ceil((u64)capacity * target_window, max_freq);
	if (!divisor)
		return 0;
	/* Corrupt/out-of-domain counters must not wrap into a small frequency. */
	if (load > (~(u64)0 >> 10))
		return ~(u32)0;
	frequency = ktm_scx_div_ceil(load << 10, divisor);
	return frequency > ~(u32)0 ? ~(u32)0 : (u32)frequency;
}

/* Stock scx_boost_update_cpufreq 0x1b2c4..0x1b2fc:
 * compare with the bottom first; only a higher prior target is weighted.
 * Exact in the validated OEM domain; saturate corrupt input, never wrap.
 */
static inline u32 ktm_scx_stock_boost_target(u32 previous, u32 bottom, u32 weight)
{
    u64 result;
    if (previous <= bottom)
        return bottom;
    result = (u64)(previous / 100) * weight +
             ((u64)(previous % 100) * weight) / 100;
    return result > ~(u32)0 ? ~(u32)0 : (u32)result;
}

static inline u32 ktm_scx_soft_clamp(u32 frequency, s32 minimum,
				   s32 maximum, u32 boost_floor)
{
	if (minimum >= 0 && frequency < (u32)minimum)
		frequency = minimum;
	if (maximum >= 0 && frequency > (u32)maximum)
		frequency = maximum;
	return frequency > boost_floor ? frequency : boost_floor;
}
#endif
