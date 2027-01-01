/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KTM_PIPELINE_CLOCK_H
#define KTM_PIPELINE_CLOCK_H

/* Frame-event-relative directions recovered from OGKI notify_pipeline_swap_start,
 * notify_pipeline_swap, migrate_reset and swap_pipeline_work_func.
 * The adapter supplies CLOCK_MONOTONIC nanoseconds and serializes calls.
 * Original sync_ctrl_ioctl calls this on produce/consume/TLPRED; the adapter
 * uses event receipt time, just as OEM ktime_get() does. No rendering cost is inferred.
 */
enum ktm_pipeline_action {
	KTM_PIPELINE_NONE,
	KTM_PIPELINE_BASE,
	KTM_PIPELINE_SWAP,
	KTM_PIPELINE_RELEASE,
};

struct ktm_pipeline_clock {
	unsigned long long frame_ns, swap_at_ns, reset_at_ns, expires_ns;
	unsigned long long sequence, last_ns;
	unsigned int active, swapped;
};

static inline void ktm_pipeline_clock_clear(struct ktm_pipeline_clock *p)
{
	struct ktm_pipeline_clock empty = {0};
	*p = empty;
}

/* Configuration is explicit: OEM set_pipeline_swap constrains its swap delay
 * to 2..20ms. The lease is a KTM safety boundary, not an OEM configuration.
 * Invalid/replayed events leave the current transaction unchanged.
 */
static inline int ktm_pipeline_clock_frame(struct ktm_pipeline_clock *p,
	unsigned long long now, unsigned long long start,
	unsigned long long sequence, unsigned int swap_ms,
	unsigned int reset_ms, unsigned int lease_ms)
{
	struct ktm_pipeline_clock next;
	unsigned long long swap_delay = (unsigned long long)swap_ms * 1000000ULL;
	unsigned long long reset_delay = (unsigned long long)reset_ms * 1000000ULL;
	unsigned long long lease = (unsigned long long)lease_ms * 1000000ULL;
	const unsigned long long maximum = ~0ULL;

	/* A late event cannot resurrect a lease whose expiry work was delayed. */
	if (p && p->active && now >= p->expires_ns)
		return -2;
	if (!p || !now || !start || !sequence || start > now ||
	    swap_ms < 2 || swap_ms > 20 || reset_ms > 2000 ||
	    lease_ms < 10 || lease_ms > 2000 || swap_delay >= lease ||
	    now - start >= lease || (p->active &&
	    (sequence <= p->sequence || start <= p->frame_ns || now < p->last_ns)) ||
	    start > maximum - swap_delay || start > maximum - reset_delay ||
	    now > maximum - lease)
		return -1;
	next = *p;
	next.frame_ns = start;
	next.sequence = sequence;
	next.last_ns = now;
	next.swap_at_ns = start + swap_delay;
	/* Original code creates the reset timer only when reset > swap. */
	next.reset_at_ns = reset_delay > swap_delay ? start + reset_delay : 0;
	next.expires_ns = now + lease;
	next.active = 1;
	next.swapped = 0;
	*p = next;
	return KTM_PIPELINE_BASE;
}

/* The kernel adapter runs this from serialized work, never migrates tasks
 * from an hrtimer callback. Delayed/coalesced work gives reset precedence,
 * matching req_boost's precedence in the OEM work callback.
 */
static inline int ktm_pipeline_clock_poll(struct ktm_pipeline_clock *p,
					 unsigned long long now)
{
	if (!p)
		return -1;
	if (!p->active)
		return KTM_PIPELINE_NONE;
	if (!now || now < p->last_ns || now >= p->expires_ns) {
		ktm_pipeline_clock_clear(p);
		return KTM_PIPELINE_RELEASE;
	}
	p->last_ns = now;
	if (p->reset_at_ns && now >= p->reset_at_ns) {
		p->reset_at_ns = p->swap_at_ns = 0;
		p->swapped = 0;
		return KTM_PIPELINE_BASE;
	}
	if (p->swap_at_ns && now >= p->swap_at_ns) {
		p->swap_at_ns = 0;
		p->swapped = 1;
		return KTM_PIPELINE_SWAP;
	}
	return KTM_PIPELINE_NONE;
}

static inline unsigned long long ktm_pipeline_clock_deadline(
					const struct ktm_pipeline_clock *p)
{
	unsigned long long deadline;
	if (!p || !p->active)
		return 0;
	deadline = p->expires_ns;
	if (p->swap_at_ns && p->swap_at_ns < deadline)
		deadline = p->swap_at_ns;
	if (p->reset_at_ns && p->reset_at_ns < deadline)
		deadline = p->reset_at_ns;
	return deadline;
}
#endif
