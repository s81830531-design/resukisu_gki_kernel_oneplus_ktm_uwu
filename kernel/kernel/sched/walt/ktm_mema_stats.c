// SPDX-License-Identifier: GPL-2.0-only
/* Native, opt-in frequency-weighted CPU load acquisition for local MEMA.
 * No scheduler selection, governor selection, frequency write or game policy.
 */
#define pr_fmt(fmt) "ktm_mema: " fmt
#ifdef KTM_MEMA_ADAPTER_HOST_TEST
#include "stats_mock_kernel.h"
#else
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/sched/topology.h>
#include <linux/cpuhotplug.h>
#include <linux/cpuidle.h>
#include <linux/ktime.h>
#include <linux/kobject.h>
#include <linux/mutex.h>
#include <linux/percpu.h>
#include <linux/smp.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>
#include <linux/sysfs.h>
#include <linux/tracepoint.h>
#include <trace/events/power.h>
#include <trace/hooks/cpuidle.h>
#endif
#include "ktm_mema_stat_math.h"

struct ktm_mema_cpu_stats {
	raw_spinlock_t lock;
	struct ktm_mema_counters counters;
	u64 epoch;
	bool frequency_observed;
};
static DEFINE_PER_CPU(struct ktm_mema_cpu_stats, ktm_mema_stats);
static DEFINE_MUTEX(ktm_mema_control);
static bool ktm_mema_enabled;
static bool ktm_mema_suspended;
static bool ktm_mema_available;
static struct kobject *ktm_mema_kobj;
static int ktm_mema_hp_state;

static u64 ktm_mema_now_us(void)
{
	/* CLOCK_MONOTONIC excludes the time spent suspended. */
	return ktime_to_us(ktime_get());
}

static void ktm_mema_idle_enter(void *unused, int *state,
				struct cpuidle_device *dev)
{
	struct ktm_mema_cpu_stats *s;
	unsigned long flags;

	if (!READ_ONCE(ktm_mema_enabled) || dev->cpu >= nr_cpu_ids)
		return;
	s = &per_cpu(ktm_mema_stats, dev->cpu);
	raw_spin_lock_irqsave(&s->lock, flags);
	if (!READ_ONCE(ktm_mema_suspended))
		ktm_mema_account(&s->counters, ktm_mema_now_us());
	s->counters.idle = true;
	raw_spin_unlock_irqrestore(&s->lock, flags);
}

static void ktm_mema_idle_exit(void *unused, int state,
				struct cpuidle_device *dev)
{
	struct ktm_mema_cpu_stats *s;
	unsigned long flags;

	if (!READ_ONCE(ktm_mema_enabled) || dev->cpu >= nr_cpu_ids)
		return;
	s = &per_cpu(ktm_mema_stats, dev->cpu);
	raw_spin_lock_irqsave(&s->lock, flags);
	if (!READ_ONCE(ktm_mema_suspended))
		ktm_mema_account(&s->counters, ktm_mema_now_us());
	s->counters.idle = false;
	raw_spin_unlock_irqrestore(&s->lock, flags);
}

static void ktm_mema_frequency(void *unused, unsigned int frequency,
				unsigned int cpu)
{
	struct ktm_mema_cpu_stats *s;
	unsigned long flags;

	if (!READ_ONCE(ktm_mema_enabled) || cpu >= nr_cpu_ids || !frequency)
		return;
	s = &per_cpu(ktm_mema_stats, cpu);
	raw_spin_lock_irqsave(&s->lock, flags);
	if (!READ_ONCE(ktm_mema_suspended))
		ktm_mema_account(&s->counters, ktm_mema_now_us());
	s->counters.frequency_khz = frequency;
	/* Bootstrap is not advertised as ready until an actual frequency event.
	 * In the slow path, policy->cur is updated after this tracepoint; a plain
	 * initial policy->cur read can therefore race an in-flight transition.
	 */
	if (!s->frequency_observed && s->counters.running) {
		bool idle = s->counters.idle;

		ktm_mema_reset(&s->counters, ktm_mema_now_us());
		s->counters.idle = idle;
		s->epoch++;
	}
	s->frequency_observed = true;
	raw_spin_unlock_irqrestore(&s->lock, flags);
}

/* Executed on the target CPU, so its initial state is known to be active.
 * This avoids guessing whether another CPU was already asleep at enable time.
 */
static void ktm_mema_restart_local(void *unused)
{
	struct ktm_mema_cpu_stats *s = this_cpu_ptr(&ktm_mema_stats);
	unsigned long flags;

	raw_spin_lock_irqsave(&s->lock, flags);
	ktm_mema_reset(&s->counters, ktm_mema_now_us());
	s->epoch++;
	if (!READ_ONCE(ktm_mema_enabled) || READ_ONCE(ktm_mema_suspended))
		s->counters.running = false;
	raw_spin_unlock_irqrestore(&s->lock, flags);
}

/* Sleepable context, with the CPU online and protected from hot-unplug. */
static int ktm_mema_restart_cpu(unsigned int cpu)
{
	struct ktm_mema_cpu_stats *s = &per_cpu(ktm_mema_stats, cpu);
	struct cpufreq_policy *policy;
	unsigned long flags;
	int ret;

	policy = cpufreq_cpu_get(cpu);
	if (!policy)
		return -ENODEV;
	raw_spin_lock_irqsave(&s->lock, flags);
	if (!s->frequency_observed)
		s->counters.frequency_khz = READ_ONCE(policy->cur);
	s->counters.maximum_khz = policy->cpuinfo.max_freq;
	ret = s->counters.frequency_khz && s->counters.maximum_khz ? 0 : -ENODEV;
	raw_spin_unlock_irqrestore(&s->lock, flags);
	cpufreq_cpu_put(policy);
	if (ret)
		return ret;
	ret = smp_call_function_single(cpu, ktm_mema_restart_local, NULL, 1);
	return ret;
}

static void ktm_mema_stop_cpu(unsigned int cpu)
{
	struct ktm_mema_cpu_stats *s = &per_cpu(ktm_mema_stats, cpu);
	unsigned long flags;

	raw_spin_lock_irqsave(&s->lock, flags);
	ktm_mema_account(&s->counters, ktm_mema_now_us());
	s->counters.running = false;
	s->frequency_observed = false;
	raw_spin_unlock_irqrestore(&s->lock, flags);
}

static int ktm_mema_online(unsigned int cpu)
{
	int ret;

	if (!READ_ONCE(ktm_mema_enabled))
		return 0;
	ret = ktm_mema_restart_cpu(cpu);
	if (ret) {
		ktm_mema_stop_cpu(cpu);
		pr_warn("CPU%u stats unavailable on online: %d\n", cpu, ret);
	}
	/* Telemetry failure must never prevent a CPU from coming online. */
	return 0;
}

static int ktm_mema_offline(unsigned int cpu)
{
	ktm_mema_stop_cpu(cpu);
	return 0;
}

static void ktm_mema_unregister_hooks(void)
{
	unregister_trace_cpu_frequency(ktm_mema_frequency, NULL);
	unregister_trace_android_vh_cpu_idle_exit(ktm_mema_idle_exit, NULL);
	unregister_trace_android_vh_cpu_idle_enter(ktm_mema_idle_enter, NULL);
	tracepoint_synchronize_unregister();
}

/* Caller holds control mutex. No hotplug callback takes that mutex. */
static int ktm_mema_set_enabled(bool enable)
{
	unsigned int cpu;
	int ret;

	if (enable == ktm_mema_enabled)
		return 0;
	if (!enable) {
		WRITE_ONCE(ktm_mema_enabled, false);
		ktm_mema_unregister_hooks();
		cpus_read_lock();
		for_each_possible_cpu(cpu)
			ktm_mema_stop_cpu(cpu);
		cpus_read_unlock();
		return 0;
	}
	if (ktm_mema_suspended)
		return -EBUSY;
	ret = register_trace_android_vh_cpu_idle_enter(ktm_mema_idle_enter, NULL);
	if (ret)
		return ret;
	ret = register_trace_android_vh_cpu_idle_exit(ktm_mema_idle_exit, NULL);
	if (ret)
		goto fail_exit;
	/* Observe successful actual-frequency events. Do not register a cpufreq
	 * transition notifier: that conflicts with fast switching on this tree.
	 */
	ret = register_trace_cpu_frequency(ktm_mema_frequency, NULL);
	if (ret)
		goto fail_frequency;
	cpus_read_lock();
	WRITE_ONCE(ktm_mema_enabled, true);
	for_each_online_cpu(cpu) {
		ret = ktm_mema_restart_cpu(cpu);
		if (ret)
			break;
	}
	cpus_read_unlock();
	if (!ret)
		return 0;
	ktm_mema_set_enabled(false);
	return ret;
fail_frequency:
	unregister_trace_android_vh_cpu_idle_exit(ktm_mema_idle_exit, NULL);
fail_exit:
	unregister_trace_android_vh_cpu_idle_enter(ktm_mema_idle_enter, NULL);
	tracepoint_synchronize_unregister();
	return ret;
}

static int ktm_mema_pm_event(struct notifier_block *nb,
				unsigned long event, void *unused)
{
	unsigned int cpu;

	mutex_lock(&ktm_mema_control);
	if (event == PM_SUSPEND_PREPARE || event == PM_HIBERNATION_PREPARE ||
	    event == PM_RESTORE_PREPARE) {
		cpus_read_lock();
		if (ktm_mema_enabled) {
			for_each_possible_cpu(cpu)
				ktm_mema_stop_cpu(cpu);
		}
		WRITE_ONCE(ktm_mema_suspended, true);
		cpus_read_unlock();
	} else if (event == PM_POST_SUSPEND || event == PM_POST_HIBERNATION ||
		   event == PM_POST_RESTORE) {
		WRITE_ONCE(ktm_mema_suspended, false);
		if (ktm_mema_enabled) {
			cpus_read_lock();
			for_each_online_cpu(cpu) {
				int ret = ktm_mema_restart_cpu(cpu);

				if (ret) {
					ktm_mema_stop_cpu(cpu);
					pr_warn("CPU%u stats unavailable after resume: %d\n", cpu, ret);
				}
			}
			cpus_read_unlock();
		}
	}
	mutex_unlock(&ktm_mema_control);
	return NOTIFY_OK;
}

/* These callbacks live as long as the existing non-unloadable WALT module.
 * Disabling samples unregisters the high-frequency probes, not this notifier.
 */
static struct notifier_block ktm_mema_pm_nb = {
	.notifier_call = ktm_mema_pm_event,
};

static ssize_t enabled_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(ktm_mema_enabled));
}

static ssize_t enabled_store(struct kobject *kobj, struct kobj_attribute *attr,
				const char *buf, size_t count)
{
	bool enable;
	int ret;

	if (kstrtobool(buf, &enable))
		return -EINVAL;
	mutex_lock(&ktm_mema_control);
	ret = READ_ONCE(ktm_mema_available) ? ktm_mema_set_enabled(enable) : -ENODEV;
	mutex_unlock(&ktm_mema_control);
	if (ret)
		return ret;
	return count;
}

static ssize_t snapshot_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	ssize_t len = 0;
	unsigned int cpu;

	mutex_lock(&ktm_mema_control);
	cpus_read_lock();
	len += sysfs_emit_at(buf, len, "KTM_MEMA_STATS_V1 enabled=%u suspended=%u\n",
		ktm_mema_enabled, ktm_mema_suspended);
	len += sysfs_emit_at(buf, len,
		"cpu online ready epoch total_us busy_us weighted_khz_us max_khz current_khz fault\n");
	for_each_possible_cpu(cpu) {
		struct ktm_mema_cpu_stats *s = &per_cpu(ktm_mema_stats, cpu);
		struct ktm_mema_counters c;
		unsigned long flags;
		u64 epoch;
		bool observed;

		if (len > PAGE_SIZE - 256)
			break;
		raw_spin_lock_irqsave(&s->lock, flags);
		if (ktm_mema_enabled && !ktm_mema_suspended)
			ktm_mema_account(&s->counters, ktm_mema_now_us());
		c = s->counters;
		epoch = s->epoch;
		observed = s->frequency_observed;
		raw_spin_unlock_irqrestore(&s->lock, flags);
		len += sysfs_emit_at(buf, len, "%u %u %u %llu %llu %llu %llu %u %u %u\n",
			cpu, !!cpu_online(cpu), c.running && !c.fault && observed,
			(unsigned long long)epoch, (unsigned long long)c.total_us,
			(unsigned long long)c.busy_us, (unsigned long long)c.weighted_khz_us,
			c.maximum_khz, c.frequency_khz, c.fault);
	}
	cpus_read_unlock();
	mutex_unlock(&ktm_mema_control);
	return len;
}


/* Read-only on-device frequency/capacity evidence.  Do not infer capacity
 * from CPU index or a nominal cluster.  A parser must reject unavailable,
 * incomplete or inconsistent tables instead of substituting a guess.
 * The cpufreq core owns the table; cpufreq_cpu_get keeps policy live.
 */
static ssize_t platform_show(struct kobject *kobj,
			     struct kobj_attribute *attr, char *buf)
{
	ssize_t len = 0;
	unsigned int cpu;
	int ret = 0;

	cpus_read_lock();
	len += sysfs_emit_at(buf, len, "KTM_MEMA_PLATFORM_V1\n");
	for_each_online_cpu(cpu) {
		struct cpufreq_frequency_table *entry;
		struct cpufreq_policy *policy = cpufreq_cpu_get(cpu);
		unsigned long cap;

		if (!policy) {
			ret = -ENODEV;
			goto out;
		}
		/* Emit exactly once for each active cpufreq policy. */
		if (cpumask_first(policy->cpus) != cpu) {
			cpufreq_cpu_put(policy);
			continue;
		}
		cap = arch_scale_cpu_capacity(cpu);
		if (!cap || !policy->cpuinfo.max_freq || !policy->freq_table) {
			cpufreq_cpu_put(policy);
			ret = -ENODATA;
			goto out;
		}
		if (len > PAGE_SIZE - 160) {
			cpufreq_cpu_put(policy);
			ret = -E2BIG;
			goto out;
		}
		len += sysfs_emit_at(buf, len, "policy %u cpu %u capacity %lu max_khz %u\n",
			policy->cpu, cpu, cap, policy->cpuinfo.max_freq);
		cpufreq_for_each_valid_entry(entry, policy->freq_table) {
			if (len > PAGE_SIZE - 160) {
				cpufreq_cpu_put(policy);
				ret = -E2BIG;
				goto out;
			}
			len += sysfs_emit_at(buf, len, "freq %u %u\n",
				policy->cpu, entry->frequency);
		}
		cpufreq_cpu_put(policy);
	}
out:
	cpus_read_unlock();
	return ret ? ret : len;
}

static struct kobj_attribute ktm_mema_enabled_attr = __ATTR(enabled, 0644, enabled_show, enabled_store);
static struct kobj_attribute ktm_mema_snapshot_attr = __ATTR(snapshot, 0444, snapshot_show, NULL);
static struct kobj_attribute ktm_mema_platform_attr = __ATTR(platform, 0444, platform_show, NULL);
static struct attribute *ktm_mema_attrs[] = {
	&ktm_mema_enabled_attr.attr, &ktm_mema_snapshot_attr.attr,
	&ktm_mema_platform_attr.attr, NULL,
};
static const struct attribute_group ktm_mema_group = { .attrs = ktm_mema_attrs };

int ktm_mema_stats_init(void)
{
	unsigned int cpu;
	int ret;

	for_each_possible_cpu(cpu)
		raw_spin_lock_init(&per_cpu(ktm_mema_stats, cpu).lock);
	ktm_mema_hp_state = cpuhp_setup_state_nocalls(CPUHP_AP_ONLINE_DYN,
		"sched/walt:ktm_mema", ktm_mema_online, ktm_mema_offline);
	if (ktm_mema_hp_state < 0)
		return ktm_mema_hp_state;
	ret = register_pm_notifier(&ktm_mema_pm_nb);
	if (ret)
		goto fail_pm;
	ktm_mema_kobj = kobject_create_and_add("ktm_mema", kernel_kobj);
	if (!ktm_mema_kobj) {
		ret = -ENOMEM;
		goto fail_kobject;
	}
	ret = sysfs_create_group(ktm_mema_kobj, &ktm_mema_group);
	if (ret) {
		kobject_put(ktm_mema_kobj);
		goto fail_kobject;
	}
	WRITE_ONCE(ktm_mema_available, true);
	pr_info("KTM_MEMA_STATS_V1: native acquisition registered; sampling disabled\n");
	return 0;
fail_kobject:
	unregister_pm_notifier(&ktm_mema_pm_nb);
fail_pm:
	cpuhp_remove_state_nocalls(ktm_mema_hp_state);
	return ret;
}
