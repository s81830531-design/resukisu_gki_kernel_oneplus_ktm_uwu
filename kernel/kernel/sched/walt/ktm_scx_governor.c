// SPDX-License-Identifier: GPL-2.0-only
/*
 * Experimental KTM governor: recovered stock OGKI base-load arithmetic.
 * This is not the complete OPLUS SCX/MEMA/ES4G policy stack.
 * Lifecycle follows the existing WALT/schedutil governor conventions.
 * Default governor and scheduler selection are not changed here.
 */
#define pr_fmt(fmt) "ktm_scx: " fmt
#include <linux/cpufreq.h>
#include <linux/topology.h>
#include <linux/notifier.h>
#include <linux/ktm_hmbird_cpufreq.h>
#include <linux/atomic.h>
#include <linux/irq_work.h>
#include <linux/kthread.h>
#include <linux/kobject.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>
#include <linux/sched/cpufreq.h>
#include <linux/sched/hmbird.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include "walt.h"
#include "ktm_scx_math.h"
#include "ktm_scx_max_lease.h"
#include <linux/workqueue.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/bitops.h>
#include "ktm_scx_mema_lease.h"
#include "ktm_scx_fps_lease.h"

struct ktm_scx_policy {
	struct kobject kobj;
	struct cpufreq_policy *policy;
	raw_spinlock_t lock;
	struct mutex work_lock;
	struct mutex core_ctl_lock;
	bool core_ctl_held;
	int core_ctl_cluster;
	struct irq_work irq;
	struct kthread_worker worker;
	struct kthread_work work;
	struct task_struct *thread;
	u64 last_load;
	u32 target_loads;
	s32 soft_min;
	s32 soft_max;
	u32 boost_floor;
	u32 next_freq;
	u32 drive_freq;
	u32 applied_freq;
	bool started;
	struct delayed_work mema_expiry;
	struct delayed_work tick_expiry;
	struct delayed_work max_expiry;
	struct delayed_work gc_expiry;
	u64 stock_gc_deadline_ns;
	struct ktm_scx_max_lease max_lease;
	u64 tick_deadline_ns;
	u64 tick_events, slim_events;
	u64 stock_boost_checks, stock_boost_requests, stock_boost_rejected;
	u32 stock_boost_enabled, stock_boost_bottom, stock_boost_weight;
	u32 slim_mix_pct, slim_last_util;
	u32 tick_floor_khz, tick_floor_pct;
	struct ktm_scx_mema_lease mema_lease;
	struct ktm_scx_fps_lease fps_lease;
};

struct ktm_scx_cpu {
	struct waltgov_callback cb;
	struct update_util_data hmbird_hook;
	struct ktm_scx_policy *state;
};

static DEFINE_PER_CPU(struct ktm_scx_cpu, ktm_scx_cpus);
/* OEM tick boost protects only the most recent CPU's next WALT window.
 * Atomic ownership preserves that rule without a cross-policy data race. */
static atomic_t ktm_scx_stock_protect_cpu = ATOMIC_INIT(-1);

/* Caller holds state->lock. Driver policy limits remain the final clamp. */
static void ktm_scx_fast_locked(struct ktm_scx_policy *state)
{
	u32 result, frequency;

	if (!state->started)
		return;
	frequency = cpufreq_driver_resolve_freq(state->policy, state->drive_freq);
	result = cpufreq_driver_fast_switch(state->policy, frequency);
	state->applied_freq = result;
}

static void ktm_scx_work(struct kthread_work *work)
{
	struct ktm_scx_policy *state = container_of(work, struct ktm_scx_policy, work);
	unsigned long flags;
	u32 frequency;
	bool started;
	int ret;

	mutex_lock(&state->work_lock);
	raw_spin_lock_irqsave(&state->lock, flags);
	frequency = state->drive_freq;
	started = state->started;
	raw_spin_unlock_irqrestore(&state->lock, flags);
	if (started) {
		ret = __cpufreq_driver_target(state->policy, frequency, CPUFREQ_RELATION_L);
		raw_spin_lock_irqsave(&state->lock, flags);
		state->applied_freq = ret ? 0 : state->policy->cur;
		raw_spin_unlock_irqrestore(&state->lock, flags);
	}
	mutex_unlock(&state->work_lock);
}

static void ktm_scx_irq(struct irq_work *irq)
{
	struct ktm_scx_policy *state = container_of(irq, struct ktm_scx_policy, irq);
	unsigned long flags;

	if (!state->policy->fast_switch_enabled) {
		kthread_queue_work(&state->worker, &state->work);
		return;
	}
	raw_spin_lock_irqsave(&state->lock, flags);
	if (cpufreq_this_cpu_can_update(state->policy))
		ktm_scx_fast_locked(state);
	raw_spin_unlock_irqrestore(&state->lock, flags);
}

static void ktm_scx_drive_locked(struct ktm_scx_policy *state,
				  u32 frequency, bool force)
{
	unsigned int cpu;

	if (!state->started)
		return;
	frequency = cpufreq_driver_resolve_freq(state->policy, frequency);
	if (!force && frequency == state->drive_freq && frequency == state->applied_freq)
		return;
	state->drive_freq = frequency;
	if (!state->policy->fast_switch_enabled) {
		irq_work_queue(&state->irq);
	} else if (cpufreq_this_cpu_can_update(state->policy)) {
		ktm_scx_fast_locked(state);
	} else {
		/* A global WALT rollover may run on a different policy's CPU. */
		cpu = cpumask_any_and(state->policy->cpus, cpu_online_mask);
		if (cpu < nr_cpu_ids)
			irq_work_queue_on(&state->irq, cpu);
	}
}

/* Original GC max request lasts 40ms; manual leases remain independent. */
static u32 ktm_scx_all_max_floor(struct ktm_scx_policy *state, u64 now)
{
	u32 floor = ktm_scx_max_target(&state->max_lease, now);
	if (state->stock_gc_deadline_ns && now < state->stock_gc_deadline_ns)
		floor = state->policy->cpuinfo.max_freq;
	return floor;
}

/* OEM maximum/reset actuator does not overwrite the ordinary next target.
 * Window/MEMA/tick decisions still update that target through commit_locked.
 */
static void ktm_scx_commit_locked(struct ktm_scx_policy *state, u32 frequency, bool force)
{
    if (!state->started)
        return;
    frequency = cpufreq_driver_resolve_freq(state->policy, frequency);
    state->next_freq = frequency;
    /* OEM max/reset must never replace the ordinary decision history. */
    {
        u32 max_floor=ktm_scx_all_max_floor(state,ktime_get_boottime_ns());
        if(max_floor>frequency)frequency=max_floor;
    }
    ktm_scx_drive_locked(state, frequency, force);
}

static void ktm_scx_recompute_locked(struct ktm_scx_policy *state)
{
	struct cpufreq_policy *policy = state->policy;
	u32 frequency, floor;

	frequency = ktm_scx_load_to_freq(state->last_load, READ_ONCE(sched_ravg_window),
		arch_scale_cpu_capacity(policy->cpu), policy->cpuinfo.max_freq,
		state->target_loads);

	/* KTM_MEMA_PRESENT_FLOOR_V1: without a measured render span, do not
	 * let sampled MEMA demand suppress the independent base demand.
	 * Complete measured-cost requests retain their existing semantics. */
	if (ktm_scx_mema_target(&state->mema_lease, ktime_get_boottime_ns())) {
		if (!state->mema_lease.floor_only || state->mema_lease.khz > frequency)
			frequency = state->mema_lease.khz;
	}
    /* Native opt-in use of live HMBIRD slim prev-window demand. This is NOT
     * the unverified original OEM governor mapping. MIX=0 disables it.
     * Candidate only lifts the target, final platform limits still apply. */
#ifdef CONFIG_HMBIRD_SCHED
    if (state->slim_mix_pct) {
        u32 peak = 0;
        int cpu;
        for_each_cpu(cpu, policy->cpus) {
            u32 util = ktm_hmbird_slim_util(cpu);
            if (util > peak) peak = util;
        }
        state->slim_last_util = peak;
        if (peak) {
            u64 slim_khz = (u64)policy->cpuinfo.max_freq * peak *
                           state->slim_mix_pct / (1024ULL * 100);
            if (slim_khz > frequency)
                frequency = (u32)slim_khz;
        }
    } else {
        state->slim_last_util = 0;
    }
#endif

	/* A transient, bounded native policy is separate from the permanent
     * user boost floor and must expire even if no more HMBIRD ticks arrive. */
    floor = state->boost_floor;
    if (state->tick_floor_khz &&
        ktime_get_boottime_ns() < state->tick_deadline_ns &&
        state->tick_floor_khz > floor)
        floor = state->tick_floor_khz;
    frequency = ktm_scx_soft_clamp(frequency, state->soft_min,
        state->soft_max, floor);
	ktm_scx_commit_locked(state, frequency, false);
}

/* Lifetime is governor-owned: stop/exit synchronously drain this work before
 * policy state is released. Boottime makes suspend time count toward expiry. */
static void ktm_scx_mema_expiry(struct work_struct *work)
{
	struct ktm_scx_policy *state = container_of(to_delayed_work(work),
		struct ktm_scx_policy, mema_expiry);
	unsigned long flags;
	u64 now, remaining;

	raw_spin_lock_irqsave(&state->lock, flags);
	now = ktime_get_boottime_ns();
	if (state->started && state->mema_lease.khz) {
		if (now < state->mema_lease.deadline_ns) {
			remaining = state->mema_lease.deadline_ns - now;
			mod_delayed_work(system_wq, &state->mema_expiry,
				msecs_to_jiffies((unsigned int)(remaining / 1000000) + 1));
		} else {
			state->mema_lease.khz = 0;
			state->mema_lease.deadline_ns = 0;
			ktm_scx_recompute_locked(state);
		}
	}
	raw_spin_unlock_irqrestore(&state->lock, flags);
}

/* KTM_STAGE3_STOCK_BOOST_V1: consume the existing OEM boost_policy
 * callbacks. No guessed weight or implicit enable: core defaults remain OFF.
 * soft/driver/thermal limits still pass through the existing commit path. */
static bool ktm_scx_stock_boost_locked(struct ktm_scx_policy *state)
{
    struct hmbird_ops *ops = get_hmbird_ops(cpu_rq(smp_processor_id()));
    u32 bottom, weight, target, floor;
    int enabled;
    state->stock_boost_checks++;
    if (!ops || !ops->hmbird_get_boost_enable ||
        !ops->hmbird_get_boost_bottom_freq || !ops->hmbird_get_boost_weight)
        return false;
    enabled = ops->hmbird_get_boost_enable();
    bottom = ops->hmbird_get_boost_bottom_freq();
    weight = ops->hmbird_get_boost_weight();
    state->stock_boost_enabled = enabled;
    state->stock_boost_bottom = bottom;
    state->stock_boost_weight = weight;
    if (!enabled)
        return false;
    /* Existing OEM boost_policy parser bounds, checked again for races or
     * unexpected callback implementations. Do not invent replacement values. */
    if (enabled != 1 || bottom < 400000 || bottom > 2200000 ||
        weight < 50 || weight > 300) {
        state->stock_boost_rejected++;
        return true;
    }
    target = ktm_scx_stock_boost_target(state->next_freq, bottom, weight);
    floor = state->boost_floor;
    target = ktm_scx_soft_clamp(target, state->soft_min, state->soft_max,
                               floor);
    target = cpufreq_driver_resolve_freq(state->policy, target);
    if (target != state->next_freq) {
        state->stock_boost_requests++;
        ktm_scx_commit_locked(state, target, false);
        atomic_set(&ktm_scx_stock_protect_cpu, smp_processor_id());
    }
    return true;
}

/* cpufreq_update_util() publishes HMBIRD BIT29/BIT31 events, which are
 * distinct from WALT's waltgov_callback window flags.  Only ktm_scx may
 * install this handler; it must never overwrite an existing util hook.
 * OEM boost_policy callbacks take priority; the earlier native floor remains
 * an explicitly configured fallback when the OEM boost policy is disabled.
 */
#define KTM_HMBIRD_TICK_EVENT BIT(29)
#define KTM_HMBIRD_SLIM_EVENT BIT(31)
#define KTM_TICK_LEASE_MS 20
static void ktm_scx_hmbird_util(struct update_util_data *hook,
                                u64 time, unsigned int flags)
{
    struct ktm_scx_cpu *data = container_of(hook, struct ktm_scx_cpu, hmbird_hook);
    struct ktm_scx_policy *state = READ_ONCE(data->state);
    unsigned long irqflags;
    u64 now;
    (void)time;
    if (!(flags & (KTM_HMBIRD_TICK_EVENT | KTM_HMBIRD_SLIM_EVENT)) || !state)
        return;
    raw_spin_lock_irqsave(&state->lock, irqflags);
    if (state->started) {
        if (flags & KTM_HMBIRD_SLIM_EVENT)
            state->slim_events++;
        if (flags & KTM_HMBIRD_TICK_EVENT) {
            state->tick_events++;
            if (ktm_scx_stock_boost_locked(state)) {
                raw_spin_unlock_irqrestore(&state->lock, irqflags);
                return;
            }
            if (state->tick_floor_pct) {
                now = ktime_get_boottime_ns();
                state->tick_floor_khz = (u32)((u64)state->policy->cpuinfo.max_freq *
                    state->tick_floor_pct / 100);
                state->tick_deadline_ns = now + KTM_TICK_LEASE_MS * 1000000ULL;
                mod_delayed_work(system_wq, &state->tick_expiry,
                                 msecs_to_jiffies(KTM_TICK_LEASE_MS));
            }
        }
        /* BIT31 records slim events. A subsequent recomputation may consume
         * slim util only when the explicit slim_mix_pct setting is nonzero. */
        if ((flags & KTM_HMBIRD_TICK_EVENT) && state->tick_floor_pct)
            ktm_scx_recompute_locked(state);
    }
    raw_spin_unlock_irqrestore(&state->lock, irqflags);
}

static void ktm_scx_tick_expiry(struct work_struct *work)
{
    struct ktm_scx_policy *state = container_of(to_delayed_work(work),
        struct ktm_scx_policy, tick_expiry);
    unsigned long flags;
    u64 now;
    raw_spin_lock_irqsave(&state->lock, flags);
    now = ktime_get_boottime_ns();
    if (state->started && state->tick_floor_khz) {
        if (now < state->tick_deadline_ns)
            mod_delayed_work(system_wq, &state->tick_expiry,
                msecs_to_jiffies((u32)((state->tick_deadline_ns-now)/1000000ULL)+1));
        else {
            state->tick_floor_khz=0;
            state->tick_deadline_ns=0;
            ktm_scx_recompute_locked(state);
        }
    }
    raw_spin_unlock_irqrestore(&state->lock, flags);
}

static ssize_t tick_floor_pct_show(struct kobject *kobj, struct kobj_attribute *a, char *buf)
{
    struct ktm_scx_policy *state = container_of(kobj, struct ktm_scx_policy, kobj);
    return sysfs_emit(buf, "%u\n", READ_ONCE(state->tick_floor_pct));
}
static ssize_t tick_floor_pct_store(struct kobject *kobj, struct kobj_attribute *a,
                                    const char *buf, size_t count)
{
    struct ktm_scx_policy *state = container_of(kobj, struct ktm_scx_policy, kobj);
    unsigned long flags;
    u32 pct;
    if (kstrtou32(buf, 10, &pct) || pct > 100)
        return -EINVAL;
    raw_spin_lock_irqsave(&state->lock, flags);
    state->tick_floor_pct=pct;
    if (!pct) {
        state->tick_floor_khz=0;
        state->tick_deadline_ns=0;
    }
    ktm_scx_recompute_locked(state);
    raw_spin_unlock_irqrestore(&state->lock, flags);
    return count;
}
static ssize_t hmbird_events_show(struct kobject *kobj, struct kobj_attribute *a, char *buf)
{
    struct ktm_scx_policy *state = container_of(kobj, struct ktm_scx_policy, kobj);
    unsigned long flags;
    u64 tick,slim;
    raw_spin_lock_irqsave(&state->lock, flags);
    tick=state->tick_events;slim=state->slim_events;
    raw_spin_unlock_irqrestore(&state->lock, flags);
    return sysfs_emit(buf, "%llu %llu\n",
        (unsigned long long)tick, (unsigned long long)slim);
}

/* Immutable observation of the last actual tick callback, not a boost request. */
static ssize_t stock_path_trace_show(struct kobject *kobj,
        struct kobj_attribute *attr, char *buf)
{
    struct ktm_scx_policy *state = container_of(kobj, struct ktm_scx_policy, kobj);
    unsigned long flags;
    ssize_t length;
    (void)attr;
    raw_spin_lock_irqsave(&state->lock, flags);
    length = sysfs_emit(buf,
        "KTM_STOCK_PATH_V1 checks=%llu enabled=%u bottom_khz=%u weight=%u requests=%llu rejected=%llu tick=%llu slim=%llu slim_consumer=STOCK_NOTIFY_ONLY\n",
        (unsigned long long)state->stock_boost_checks,
        state->stock_boost_enabled, state->stock_boost_bottom, state->stock_boost_weight,
        (unsigned long long)state->stock_boost_requests,
        (unsigned long long)state->stock_boost_rejected,
        (unsigned long long)state->tick_events, (unsigned long long)state->slim_events);
    raw_spin_unlock_irqrestore(&state->lock, flags);
    return length;
}

static ssize_t mema_request_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct ktm_scx_policy *state = container_of(kobj, struct ktm_scx_policy, kobj);
	unsigned long flags;
	u64 sequence, remaining = 0, now;
	u32 target;

	raw_spin_lock_irqsave(&state->lock, flags);
	now = ktime_get_boottime_ns();
	sequence = state->mema_lease.sequence;
	target = state->started ? ktm_scx_mema_target(&state->mema_lease, now) : 0;
	if (target)
		remaining = state->mema_lease.deadline_ns - now;
	raw_spin_unlock_irqrestore(&state->lock, flags);
	return sysfs_emit(buf, "%llu %u %llu\n", (unsigned long long)sequence,
		target, (unsigned long long)(remaining / 1000000));
}

static ssize_t mema_request_store(struct kobject *kobj, struct kobj_attribute *attr,
				const char *buf, size_t count)
{
	struct ktm_scx_policy *state = container_of(kobj, struct ktm_scx_policy, kobj);
	struct ktm_scx_mema_request request;
	unsigned long flags;
	int ret = 0;

	if (!ktm_scx_mema_parse(buf, count, &request))
		return -EINVAL;
	raw_spin_lock_irqsave(&state->lock, flags);
	if (!state->started)
		ret = -EAGAIN;
	else if (!ktm_scx_mema_accept(&state->mema_lease, &request,
		ktime_get_boottime_ns(), state->policy->cpuinfo.max_freq))
		ret = -EINVAL;
	else {
		/* Queue while holding the same lock as stop; no new timer may be
		 * queued after stop clears started and begins draining work. */
		if (request.khz)
			mod_delayed_work(system_wq, &state->mema_expiry,
				msecs_to_jiffies(request.ttl_ms));
		ktm_scx_recompute_locked(state);
	}
	raw_spin_unlock_irqrestore(&state->lock, flags);
	if (ret)
		return ret;
	return count;
}

static void ktm_scx_window(struct waltgov_callback *cb, u64 time,
			   unsigned int flags)
{
	struct ktm_scx_cpu *data = container_of(cb, struct ktm_scx_cpu, cb);
	struct ktm_scx_policy *state = data->state;
	struct ktm_scx_load_acc acc = { 0 };
	unsigned long irqflags;
	int cpu;

	if (!ktm_scx_window_event(flags))
		return;
	for_each_cpu(cpu, state->policy->cpus) {
		struct hmbird_rq *hrq = get_hmbird_rq(cpu_rq(cpu));
		u64 load = READ_ONCE(per_cpu(walt_rq, cpu).prev_runnable_sum_fixed);

		ktm_scx_accumulate(&acc, load, hrq && READ_ONCE(hrq->exclusive));
	}
	raw_spin_lock_irqsave(&state->lock, irqflags);
    {
        int protected = atomic_read(&ktm_scx_stock_protect_cpu);
        if (protected >= 0 && protected < nr_cpu_ids &&
            cpumask_test_cpu(protected, state->policy->cpus) &&
            atomic_cmpxchg(&ktm_scx_stock_protect_cpu, protected, -1) == protected) {
            raw_spin_unlock_irqrestore(&state->lock, irqflags);
            return;
        }
    }
	state->last_load = ktm_scx_aggregate(&acc);
	ktm_scx_recompute_locked(state);
	raw_spin_unlock_irqrestore(&state->lock, irqflags);
}

static ssize_t target_loads_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct ktm_scx_policy *state = container_of(kobj, struct ktm_scx_policy, kobj);

	return sysfs_emit(buf, "%u\n", READ_ONCE(state->target_loads));
}

static ssize_t target_loads_store(struct kobject *kobj, struct kobj_attribute *attr,
				const char *buf, size_t count)
{
	struct ktm_scx_policy *state = container_of(kobj, struct ktm_scx_policy, kobj);
	unsigned long flags;
	u32 value;

	if (kstrtouint(buf, 10, &value) || !value || value > 100)
		return -EINVAL;
	raw_spin_lock_irqsave(&state->lock, flags);
	state->target_loads = value;
	ktm_scx_recompute_locked(state);
	raw_spin_unlock_irqrestore(&state->lock, flags);
	return count;
}

#define KTM_SCX_SOFT_ATTR(name, field) \
static ssize_t name##_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf) \
{ \
	struct ktm_scx_policy *state = container_of(kobj, struct ktm_scx_policy, kobj); \
	return sysfs_emit(buf, "%d\n", READ_ONCE(state->field)); \
} \
static ssize_t name##_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count) \
{ \
	struct ktm_scx_policy *state = container_of(kobj, struct ktm_scx_policy, kobj); \
	unsigned long flags; \
	int value; \
	if (kstrtoint(buf, 10, &value) || value < -1) \
		return -EINVAL; \
	raw_spin_lock_irqsave(&state->lock, flags); \
	state->field = value; \
	ktm_scx_recompute_locked(state); \
	raw_spin_unlock_irqrestore(&state->lock, flags); \
	return count; \
}
KTM_SCX_SOFT_ATTR(soft_freq_min, soft_min)
KTM_SCX_SOFT_ATTR(soft_freq_max, soft_max)

static ssize_t boost_floor_khz_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct ktm_scx_policy *state = container_of(kobj, struct ktm_scx_policy, kobj);

	return sysfs_emit(buf, "%u\n", READ_ONCE(state->boost_floor));
}

static ssize_t boost_floor_khz_store(struct kobject *kobj, struct kobj_attribute *attr,
				   const char *buf, size_t count)
{
	struct ktm_scx_policy *state = container_of(kobj, struct ktm_scx_policy, kobj);
	unsigned long flags;
	u32 value;

	if (kstrtouint(buf, 10, &value))
		return -EINVAL;
	raw_spin_lock_irqsave(&state->lock, flags);
	state->boost_floor = value;
	ktm_scx_recompute_locked(state);
	raw_spin_unlock_irqrestore(&state->lock, flags);
	return count;
}

/* Read-only decision provenance; does not alter the governor policy. */
static ssize_t decision_trace_show(struct kobject *kobj, struct kobj_attribute *attr,
                                  char *buf)
{
    struct ktm_scx_policy *state = container_of(kobj, struct ktm_scx_policy, kobj);
    unsigned long flags;
    u64 now, sequence, remaining = 0, load;
    u32 base, mema, target, drive, applied, window, capacity, max_khz, tl;
    bool started, floor_only;

    raw_spin_lock_irqsave(&state->lock, flags);
    now = ktime_get_boottime_ns();
    started = state->started;
    load = state->last_load;
    window = READ_ONCE(sched_ravg_window);
    capacity = arch_scale_cpu_capacity(state->policy->cpu);
    max_khz = state->policy->cpuinfo.max_freq;
    tl = state->target_loads;
    base = ktm_scx_load_to_freq(load, window, capacity, max_khz, tl);
    mema = started ? ktm_scx_mema_target(&state->mema_lease, now) : 0;
    sequence = state->mema_lease.sequence;
    floor_only = state->mema_lease.floor_only;
    if (mema)
        remaining = state->mema_lease.deadline_ns - now;
    target = state->next_freq;
    drive = state->drive_freq;
    applied = state->applied_freq;
    raw_spin_unlock_irqrestore(&state->lock, flags);
    return sysfs_emit(buf,
        "KTM_CPU_DECISION_V1 started=%u load=%llu window_ns=%u capacity=%u target_load=%u base_khz=%u mema_khz=%u mema_sequence=%llu floor_only=%u remaining_ms=%llu target_khz=%u drive_khz=%u applied_khz=%u\n",
        (unsigned int)started, (unsigned long long)load, window, capacity, tl,
        base, mema, (unsigned long long)sequence, (unsigned int)floor_only,
        (unsigned long long)(remaining / 1000000), target, drive, applied);
}

static ssize_t last_load_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct ktm_scx_policy *state = container_of(kobj, struct ktm_scx_policy, kobj);

	return sysfs_emit(buf, "%llu\n", (unsigned long long)READ_ONCE(state->last_load));
}

static ssize_t last_target_khz_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct ktm_scx_policy *state = container_of(kobj, struct ktm_scx_policy, kobj);

	return sysfs_emit(buf, "%u\n", READ_ONCE(state->next_freq));
}

static ssize_t slim_mix_pct_show(struct kobject *kobj,
                                 struct kobj_attribute *attr, char *buf)
{
    struct ktm_scx_policy *state = container_of(kobj, struct ktm_scx_policy, kobj);
    return sysfs_emit(buf, "%u\n", READ_ONCE(state->slim_mix_pct));
}
static ssize_t slim_mix_pct_store(struct kobject *kobj,
                                  struct kobj_attribute *attr,
                                  const char *buf, size_t count)
{
    struct ktm_scx_policy *state = container_of(kobj, struct ktm_scx_policy, kobj);
    unsigned long flags;
    u32 pct;
    if (kstrtou32(buf, 10, &pct) || pct > 100) return -EINVAL;
    raw_spin_lock_irqsave(&state->lock, flags);
    state->slim_mix_pct = pct;
    ktm_scx_recompute_locked(state);
    raw_spin_unlock_irqrestore(&state->lock, flags);
    return count;
}
static ssize_t slim_last_util_show(struct kobject *kobj,
                                    struct kobj_attribute *attr, char *buf)
{
    struct ktm_scx_policy *state = container_of(kobj, struct ktm_scx_policy, kobj);
    return sysfs_emit(buf, "%u\n", READ_ONCE(state->slim_last_util));
}
static void ktm_scx_max_reset_locked(struct ktm_scx_policy *state)
{
    u32 floor = state->boost_floor;
    if (state->tick_floor_khz && ktime_get_boottime_ns() < state->tick_deadline_ns &&
        state->tick_floor_khz > floor)
        floor = state->tick_floor_khz;
    u32 other_max = ktm_scx_all_max_floor(state, ktime_get_boottime_ns());
    if (other_max > floor)
        floor = other_max;
    /* Matches stock reset: remove this max floor, clamp ordinary saved target. */
    ktm_scx_drive_locked(state, ktm_scx_soft_clamp(state->next_freq,
        state->soft_min, state->soft_max, floor), true);
}
static void ktm_scx_max_expiry(struct work_struct *work)
{
    struct ktm_scx_policy *state = container_of(to_delayed_work(work), struct ktm_scx_policy, max_expiry);
    unsigned long flags;
    u64 now;
    raw_spin_lock_irqsave(&state->lock, flags);
    now = ktime_get_boottime_ns();
    if (state->started && state->max_lease.owner) {
        if (now < state->max_lease.deadline_ns) {
            u64 remaining = state->max_lease.deadline_ns - now;
            mod_delayed_work(system_wq, &state->max_expiry, nsecs_to_jiffies(remaining) + 1);
        } else {
            memset(&state->max_lease, 0, sizeof(state->max_lease));
            ktm_scx_max_reset_locked(state);
        }
    }
    raw_spin_unlock_irqrestore(&state->lock, flags);
}
static void ktm_scx_gc_expiry(struct work_struct *work)
{
	struct ktm_scx_policy *state = container_of(to_delayed_work(work), struct ktm_scx_policy, gc_expiry);
	unsigned long flags;
	u64 now;
	raw_spin_lock_irqsave(&state->lock, flags);
	now = ktime_get_boottime_ns();
	if (state->started && state->stock_gc_deadline_ns) {
		if (now < state->stock_gc_deadline_ns)
			mod_delayed_work(system_wq, &state->gc_expiry,
				nsecs_to_jiffies(state->stock_gc_deadline_ns-now)+1);
		else {
			state->stock_gc_deadline_ns=0;
			ktm_scx_max_reset_locked(state);
		}
	}
	raw_spin_unlock_irqrestore(&state->lock, flags);
}
static int ktm_scx_oem_boost_event(struct notifier_block *nb, unsigned long enabled, void *unused)
{
	int cpu;
	(void)nb;(void)unused;
	/* stop() unpublishes state and waits for RCU before releasing it. */
	rcu_read_lock();
	for_each_possible_cpu(cpu) {
		struct ktm_scx_policy *state=READ_ONCE(per_cpu(ktm_scx_cpus,cpu).state);
		unsigned long flags;
		u64 now;
		if (!state || (unsigned int)cpu != state->policy->cpu)
			continue;
		raw_spin_lock_irqsave(&state->lock, flags);
		if (state->started) {
			now=ktime_get_boottime_ns();
			if (enabled) {
				/* Repeated GC events do not extend an active OEM timer. */
				if (!state->stock_gc_deadline_ns || now >= state->stock_gc_deadline_ns) {
					state->stock_gc_deadline_ns=now+40000000ULL;
					mod_delayed_work(system_wq,&state->gc_expiry,msecs_to_jiffies(40));
				}
				ktm_scx_drive_locked(state,state->policy->cpuinfo.max_freq,true);
			} else if (state->stock_gc_deadline_ns) {
				state->stock_gc_deadline_ns=0;
				cancel_delayed_work(&state->gc_expiry);
				ktm_scx_max_reset_locked(state);
			}
		}
		raw_spin_unlock_irqrestore(&state->lock, flags);
	}
	rcu_read_unlock();
	return NOTIFY_OK;
}
static struct notifier_block ktm_scx_oem_boost_nb={.notifier_call=ktm_scx_oem_boost_event};

static ssize_t boost_max_lease_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
    struct ktm_scx_policy *state = container_of(kobj, struct ktm_scx_policy, kobj);
    unsigned long flags;
    u64 now, owner = 0, remaining = 0;
    raw_spin_lock_irqsave(&state->lock, flags);
    now = ktime_get_boottime_ns();
    if (ktm_scx_max_target(&state->max_lease, now)) {
        owner = state->max_lease.owner;
        remaining = DIV_ROUND_UP_ULL(state->max_lease.deadline_ns - now, 1000000ULL);
    }
    raw_spin_unlock_irqrestore(&state->lock, flags);
    return sysfs_emit(buf, "%llu %llu\n", (unsigned long long)owner, (unsigned long long)remaining);
}
static ssize_t boost_max_lease_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
    struct ktm_scx_policy *state = container_of(kobj, struct ktm_scx_policy, kobj);
    unsigned long flags;
    u64 owner;
    u32 ttl;
    int ret;
    if (count > 64 || ktm_scx_max_parse(buf, (unsigned int)count, &owner, &ttl))
        return -EINVAL;
    raw_spin_lock_irqsave(&state->lock, flags);
    if (!state->started) {
        raw_spin_unlock_irqrestore(&state->lock, flags);
        return -EINVAL;
    }
    ret = ktm_scx_max_request(&state->max_lease, owner, ttl, ktime_get_boottime_ns(), state->policy->cpuinfo.max_freq);
    if (!ret) {
        if (ttl) {
            ktm_scx_drive_locked(state, state->policy->cpuinfo.max_freq, true);
            mod_delayed_work(system_wq, &state->max_expiry, msecs_to_jiffies(ttl));
        } else {
            cancel_delayed_work(&state->max_expiry);
            ktm_scx_max_reset_locked(state);
        }
    }
    raw_spin_unlock_irqrestore(&state->lock, flags);
    if (ret)
        return ret == -2 ? -EBUSY : -EINVAL;
    return count;
}
static ssize_t fps_request_show(struct kobject *kobj,
        struct kobj_attribute *attr, char *buf)
{
    struct ktm_scx_policy *state = container_of(kobj, struct ktm_scx_policy, kobj);
    (void)attr;
    return ktm_scx_fps_show(&state->fps_lease, buf);
}
static ssize_t fps_request_store(struct kobject *kobj,
        struct kobj_attribute *attr, const char *buf, size_t count)
{
    struct ktm_scx_policy *state = container_of(kobj, struct ktm_scx_policy, kobj);
    (void)attr;
    return ktm_scx_fps_store(&state->fps_lease, buf, count);
}
static struct kobj_attribute ktm_scx_fps_request = __ATTR_RW(fps_request);
static struct kobj_attribute ktm_scx_boost_max_lease = __ATTR_RW(boost_max_lease);
static struct kobj_attribute ktm_scx_slim_mix_pct = __ATTR_RW(slim_mix_pct);
static struct kobj_attribute ktm_scx_slim_last_util = __ATTR_RO(slim_last_util);
static struct kobj_attribute ktm_scx_mema_request = __ATTR_RW(mema_request);
static struct kobj_attribute ktm_scx_target_loads = __ATTR_RW(target_loads);
static struct kobj_attribute ktm_scx_soft_freq_min = __ATTR_RW(soft_freq_min);
static struct kobj_attribute ktm_scx_soft_freq_max = __ATTR_RW(soft_freq_max);
static struct kobj_attribute ktm_scx_boost_floor_khz = __ATTR_RW(boost_floor_khz);
static struct kobj_attribute ktm_scx_decision_trace = __ATTR_RO(decision_trace);
static struct kobj_attribute ktm_scx_stock_path_trace = __ATTR_RO(stock_path_trace);
static struct kobj_attribute ktm_scx_last_load = __ATTR_RO(last_load);
static struct kobj_attribute ktm_scx_tick_floor_pct = __ATTR_RW(tick_floor_pct);
static struct kobj_attribute ktm_scx_hmbird_events = __ATTR_RO(hmbird_events);
static struct kobj_attribute ktm_scx_last_target_khz = __ATTR_RO(last_target_khz);
/* Caller serializes policy-owned references with core_ctl_lock.
 * Only ES4G supervisor writes this opt-in node; default remains OFF.
 */
static int ktm_scx_core_ctl_set(struct ktm_scx_policy *state, bool enabled)
{
	int ret, cluster;
	if (enabled && !READ_ONCE(state->started))
		return -ESHUTDOWN;
	if (state->core_ctl_held == enabled)
		return 0;
	cluster = enabled ? topology_cluster_id(state->policy->cpu) : state->core_ctl_cluster;
	if (cluster < 0)
		return -EINVAL;
	ret = core_ctl_set_cluster_boost(cluster, enabled);
	if (!ret) {
		state->core_ctl_cluster = cluster;
		WRITE_ONCE(state->core_ctl_held, enabled);
	}
	return ret;
}
static void ktm_scx_core_ctl_release(struct ktm_scx_policy *state)
{
	int ret;
	mutex_lock(&state->core_ctl_lock);
	ret = ktm_scx_core_ctl_set(state, false);
	mutex_unlock(&state->core_ctl_lock);
	if (ret)
		pr_warn("core_ctl reference release failed: %d\n", ret);
}
static ssize_t core_ctl_hold_show(struct kobject *kobj,
		struct kobj_attribute *attr, char *buf)
{
	struct ktm_scx_policy *state = container_of(kobj, struct ktm_scx_policy, kobj);
	(void)attr;
	return sysfs_emit(buf, "KTM_CORE_CTL_HOLD_V1 held=%u cluster=%d\n",
		(unsigned int)READ_ONCE(state->core_ctl_held), READ_ONCE(state->core_ctl_cluster));
}
static ssize_t core_ctl_hold_store(struct kobject *kobj,
		struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct ktm_scx_policy *state = container_of(kobj, struct ktm_scx_policy, kobj);
	unsigned int enabled;
	int ret;
	(void)attr;
	ret = kstrtouint(buf, 10, &enabled);
	if (ret || enabled > 1)
		return ret ? ret : -EINVAL;
	mutex_lock(&state->core_ctl_lock);
	ret = ktm_scx_core_ctl_set(state, enabled != 0);
	mutex_unlock(&state->core_ctl_lock);
	return ret ? ret : (ssize_t)count;
}
static struct kobj_attribute ktm_scx_core_ctl_hold = __ATTR_RW(core_ctl_hold);
static struct attribute *ktm_scx_attributes[] = {
	&ktm_scx_target_loads.attr, &ktm_scx_soft_freq_min.attr,
	&ktm_scx_soft_freq_max.attr, &ktm_scx_boost_floor_khz.attr,
	&ktm_scx_decision_trace.attr, &ktm_scx_stock_path_trace.attr,
	&ktm_scx_last_load.attr, &ktm_scx_last_target_khz.attr,
	&ktm_scx_boost_max_lease.attr,
	&ktm_scx_mema_request.attr, &ktm_scx_tick_floor_pct.attr,
	&ktm_scx_fps_request.attr,
	&ktm_scx_hmbird_events.attr, &ktm_scx_slim_mix_pct.attr,
	&ktm_scx_slim_last_util.attr, &ktm_scx_core_ctl_hold.attr, NULL,
};
static const struct attribute_group ktm_scx_group = {
	.attrs = ktm_scx_attributes,
};

static const struct attribute_group *ktm_scx_groups[] = {
	&ktm_scx_group, NULL,
};

static void ktm_scx_release(struct kobject *kobj)
{
	kfree(container_of(kobj, struct ktm_scx_policy, kobj));
}

/* Attribute callbacks do not take policy->rwsem. Governor teardown already
 * holds that semaphore; policy-type attributes would deadlock on removal.
 */
static const struct kobj_type ktm_scx_ktype = {
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = ktm_scx_groups,
	.release = ktm_scx_release,
};

static int ktm_scx_init(struct cpufreq_policy *policy)
{
	struct ktm_scx_policy *state;
	struct sched_param param = { .sched_priority = MAX_RT_PRIO / 2 };
	bool kobj_initialized = false;
	int ret;

	if (policy->governor_data || !policy->cpuinfo.max_freq)
		return -EINVAL;
	state = kzalloc(sizeof(*state), GFP_KERNEL);
	if (!state)
		return -ENOMEM;
	state->policy = policy;
	state->target_loads = 90;
	state->soft_min = -1;
	state->soft_max = -1;
	raw_spin_lock_init(&state->lock);
	mutex_init(&state->work_lock);
	mutex_init(&state->core_ctl_lock);
	init_irq_work(&state->irq, ktm_scx_irq);
	INIT_DELAYED_WORK(&state->mema_expiry, ktm_scx_mema_expiry);
	INIT_DELAYED_WORK(&state->tick_expiry, ktm_scx_tick_expiry);
	INIT_DELAYED_WORK(&state->max_expiry, ktm_scx_max_expiry);
	INIT_DELAYED_WORK(&state->gc_expiry, ktm_scx_gc_expiry);
	cpufreq_enable_fast_switch(policy);
	if (!policy->fast_switch_enabled) {
		kthread_init_worker(&state->worker);
		kthread_init_work(&state->work, ktm_scx_work);
		state->thread = kthread_create(kthread_worker_fn, &state->worker,
			"ktm-scx:%u", policy->cpu);
		if (IS_ERR(state->thread)) {
			ret = PTR_ERR(state->thread);
			goto fail;
		}
		ret = sched_setscheduler_nocheck(state->thread, SCHED_FIFO, &param);
		if (ret)
			goto stop_thread;
		kthread_bind_mask(state->thread, policy->related_cpus);
		wake_up_process(state->thread);
	}
	ret = ktm_scx_fps_init(&state->fps_lease, policy);
	if (ret)
		goto stop_thread;
	policy->governor_data = state;
	ret = kobject_init_and_add(&state->kobj, &ktm_scx_ktype,
				   &policy->kobj, "ktm_scx");
	kobj_initialized = true;
	if (!ret)
		return 0;
	kobject_del(&state->kobj);
	policy->governor_data = NULL;
stop_thread:
	ktm_scx_fps_destroy(&state->fps_lease);
	if (!policy->fast_switch_enabled)
		kthread_stop(state->thread);
fail:
	cpufreq_disable_fast_switch(policy);
	mutex_destroy(&state->core_ctl_lock);
	mutex_destroy(&state->work_lock);
	if (kobj_initialized)
		kobject_put(&state->kobj);
	else
		kfree(state);
	return ret;
}

static int ktm_scx_start(struct cpufreq_policy *policy)
{
	struct ktm_scx_policy *state = policy->governor_data;
	unsigned long flags;
	int cpu;

	for_each_cpu(cpu, policy->cpus) {
        /* schedutil or another governor may own the util hook.  It would
         * WARN and silently fail if overwritten.  Refuse start instead. */
		if (rcu_access_pointer(per_cpu(waltgov_cb_data, cpu)) ||
            rcu_access_pointer(per_cpu(cpufreq_update_util_data, cpu)))
			return -EBUSY;
	}
	for_each_cpu(cpu, policy->cpus)
		per_cpu(ktm_scx_cpus, cpu).state = state;
	raw_spin_lock_irqsave(&state->lock, flags);
	state->next_freq = 0;
	state->drive_freq = 0;
	memset(&state->max_lease, 0, sizeof(state->max_lease));
	state->stock_gc_deadline_ns=0;
	state->applied_freq = 0;
	state->last_load = 0;
	state->mema_lease.khz = 0;
	state->mema_lease.deadline_ns = 0;
	state->tick_floor_khz=0;
	state->tick_deadline_ns=0;
	state->tick_events=0;
	state->slim_events=0;
    state->stock_boost_checks=0;
    state->stock_boost_requests=0;
    state->stock_boost_rejected=0;
    state->stock_boost_enabled=0;
    state->stock_boost_bottom=0;
    state->stock_boost_weight=0;
    state->slim_mix_pct=0;
    state->slim_last_util=0;
	state->started = true;
	raw_spin_unlock_irqrestore(&state->lock, flags);
	ktm_scx_fps_start(&state->fps_lease);
	for_each_cpu(cpu, policy->cpus) {
		struct ktm_scx_cpu *data = &per_cpu(ktm_scx_cpus, cpu);

		waltgov_add_callback(cpu, &data->cb, ktm_scx_window);
        cpufreq_add_update_util_hook(cpu, &data->hmbird_hook, ktm_scx_hmbird_util);
	}
	return 0;
}

static void ktm_scx_stop(struct cpufreq_policy *policy)
{
	struct ktm_scx_policy *state = policy->governor_data;
	unsigned long flags;
	int cpu;

	raw_spin_lock_irqsave(&state->lock, flags);
	state->started = false;
	state->stock_gc_deadline_ns=0;
	memset(&state->max_lease, 0, sizeof(state->max_lease));
	state->mema_lease.khz = 0;
    state->mema_lease.deadline_ns = 0;
    state->tick_floor_khz=0;
    state->tick_deadline_ns=0;
    raw_spin_unlock_irqrestore(&state->lock, flags);
    ktm_scx_fps_stop(&state->fps_lease);
    for_each_cpu(cpu, policy->cpus)
        cpufreq_remove_update_util_hook(cpu);
    for_each_cpu(cpu, policy->cpus)
        waltgov_remove_callback(cpu);
    for_each_cpu(cpu, policy->cpus)
        WRITE_ONCE(per_cpu(ktm_scx_cpus, cpu).state, NULL);
    /* No utilization/rq callback can access state after this barrier. */
    synchronize_rcu();
    /* A stopped policy cannot protect a window in the next session. Do this
     * after callbacks quiesce so an in-flight callback cannot republish it. */
    {
        int protected = atomic_read(&ktm_scx_stock_protect_cpu);
        if (protected >= 0 && protected < nr_cpu_ids &&
                cpumask_test_cpu(protected, policy->related_cpus))
            atomic_cmpxchg(&ktm_scx_stock_protect_cpu, protected, -1);
    }
    cancel_delayed_work_sync(&state->mema_expiry);
    cancel_delayed_work_sync(&state->tick_expiry);
	cancel_delayed_work_sync(&state->max_expiry);
	cancel_delayed_work_sync(&state->gc_expiry);
	irq_work_sync(&state->irq);
	if (!policy->fast_switch_enabled)
		kthread_cancel_work_sync(&state->work);
	for_each_cpu(cpu, policy->cpus)
		per_cpu(ktm_scx_cpus, cpu).state = NULL;
	ktm_scx_core_ctl_release(state);
}

static void ktm_scx_exit(struct cpufreq_policy *policy)
{
	struct ktm_scx_policy *state = policy->governor_data;

	kobject_del(&state->kobj);
	if (READ_ONCE(state->started))
		ktm_scx_stop(policy);
	else
		ktm_scx_core_ctl_release(state);
	cancel_delayed_work_sync(&state->mema_expiry);
    cancel_delayed_work_sync(&state->tick_expiry);
	cancel_delayed_work_sync(&state->max_expiry);
	cancel_delayed_work_sync(&state->gc_expiry);
	irq_work_sync(&state->irq);
	if (!policy->fast_switch_enabled) {
		kthread_flush_worker(&state->worker);
		kthread_stop(state->thread);
	}
	policy->governor_data = NULL;
	ktm_scx_fps_destroy(&state->fps_lease);
	cpufreq_disable_fast_switch(policy);
	mutex_destroy(&state->core_ctl_lock);
	mutex_destroy(&state->work_lock);
	kobject_put(&state->kobj);
}

static void ktm_scx_limits(struct cpufreq_policy *policy)
{
	struct ktm_scx_policy *state = policy->governor_data;
	unsigned long flags;

	if (!policy->fast_switch_enabled) {
		mutex_lock(&state->work_lock);
		cpufreq_policy_apply_limits(policy);
		mutex_unlock(&state->work_lock);
	}
	raw_spin_lock_irqsave(&state->lock, flags);
	ktm_scx_recompute_locked(state);
	ktm_scx_commit_locked(state, state->next_freq ?: policy->cur, true);
	raw_spin_unlock_irqrestore(&state->lock, flags);
}

static struct cpufreq_governor ktm_scx_governor = {
	.name = "ktm_scx",
	.init = ktm_scx_init,
	.exit = ktm_scx_exit,
	.start = ktm_scx_start,
	.stop = ktm_scx_stop,
	.limits = ktm_scx_limits,
	.owner = THIS_MODULE,
};

int ktm_scx_governor_register(void)
{
	int ret = ktm_hmbird_register_boost(&ktm_scx_oem_boost_nb);
	if (ret)
		return ret;
	ret=cpufreq_register_governor(&ktm_scx_governor);
	if (ret)
		ktm_hmbird_unregister_boost(&ktm_scx_oem_boost_nb);

	if (!ret)
		pr_info("KTM_SCX_MEMA_LEASE_V1 KTM_STAGE3_STOCK_BOOST_V1 KTM_STOCK_MAX_RESET_V1 KTM_STOCK_GC_BOOST_V1: experimental base governor with expiring MEMA input; default unchanged\n");
	return ret;
}
