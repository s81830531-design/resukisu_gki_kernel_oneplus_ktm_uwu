/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KTM_SCX_MAX_LEASE_H
#define KTM_SCX_MAX_LEASE_H
/* Stock scx_gov_boost_max requests cpuinfo.max_freq and removes only its own
 * floor on reset. Token/expiry are KTM containment, not OEM boost policy.
 */
struct ktm_scx_max_lease { u64 owner, deadline_ns; u32 khz; };
static inline u32 ktm_scx_max_target(const struct ktm_scx_max_lease *lease, u64 now)
{
	return lease->owner && now < lease->deadline_ns ? lease->khz : 0;
}
static inline int ktm_scx_max_request(struct ktm_scx_max_lease *lease,
		u64 owner, u32 ttl_ms, u64 now, u32 maximum)
{
	struct ktm_scx_max_lease next = {0};
	u64 duration = (u64)ttl_ms * 1000000ULL;
	if (!lease || !owner || !now || !maximum || ttl_ms > 2000 ||
	    now > ~(u64)0 - duration)
		return -1;
	if (ktm_scx_max_target(lease, now) && lease->owner != owner)
		return -2;
	if (ttl_ms) {
		next.owner = owner;
		next.deadline_ns = now + duration;
		next.khz = maximum;
	}
	*lease = next;
	return 0;
}
static inline int ktm_scx_max_parse(const char *text, unsigned int length,
				   u64 *owner, u32 *ttl)
{
	u64 values[2] = {0};
	unsigned int at = 0, field;
	if (!text || !owner || !ttl || !length || length > 64)
		return -1;
	if (text[length-1] == '\n')
		length--;
	for (field = 0; field < 2; field++) {
		unsigned int digits = 0;
		while (at < length && text[at] >= '0' && text[at] <= '9') {
			unsigned int digit = (unsigned int)(text[at++] - '0');
			if (values[field] > (~(u64)0 - digit) / 10)
				return -1;
			values[field] = values[field] * 10 + digit;
			digits++;
		}
		if (!digits)
			return -1;
		if (!field && (at >= length || text[at++] != ' '))
			return -1;
	}
	if (at != length || !values[0] || values[1] > 2000)
		return -1;
	*owner = values[0];
	*ttl = (u32)values[1];
	return 0;
}
#endif
