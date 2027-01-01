/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_KTM_HMBIRD_CPUFREQ_H
#define _LINUX_KTM_HMBIRD_CPUFREQ_H
#include <linux/types.h>
struct cpufreq_policy;
ssize_t ktm_hmbird_show_governor(struct cpufreq_policy *policy, char *buf);
ssize_t ktm_hmbird_store_governor(struct cpufreq_policy *policy,
			       const char *buf, size_t count);
/* ABI bridge only: original game-event max/reset decisions live in game_opt. */
struct notifier_block;
int ktm_hmbird_register_boost(struct notifier_block *nb);
int ktm_hmbird_unregister_boost(struct notifier_block *nb);
void ktm_hmbird_boost_notify(unsigned int enabled);
#endif
