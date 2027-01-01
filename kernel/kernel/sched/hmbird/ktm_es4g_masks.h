/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KTM_ES4G_MASKS_H
#define KTM_ES4G_MASKS_H
struct ktm_es4g_masks { unsigned int field[4]; };

/* Original update_real_isolate_cpumask .text+0x18754..0x187a0:
 * pipeline=keys; exclusive=fixed | (conditional & keys);
 * period_disallow=exclusive | period; nonperiod_disallow=exclusive.
 * Bounds are checked before changing output. No affinity/cpuset is widened.
 */
static inline int ktm_es4g_masks_build(unsigned int keys,
	unsigned int fixed, unsigned int conditional, unsigned int period,
	unsigned int possible, struct ktm_es4g_masks *out)
{
	struct ktm_es4g_masks next;
	if (!out || !possible || ((keys | fixed | conditional | period) & ~possible))
		return -1;
	next.field[0] = keys;
	next.field[1] = fixed | (conditional & keys);
	next.field[2] = next.field[1] | period;
	next.field[3] = next.field[1];
	*out = next;
	return 0;
}
#endif
