/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by hmbird_sched_proc.c in the existing scheduler compilation unit.
 * Frame-consume events follow the original sync_ctrl_ioctl trigger. No guessed rendering cost,
 * scheduler selection, arbitrary task affinity or thermal-limit writes.
 */
#ifndef KTM_PIPELINE_HOST_TEST
#include <linux/hrtimer.h>
#include <linux/suspend.h>
#include <linux/cpu.h>
#include <linux/ktime.h>
#include <trace/events/sched.h>
#endif
#include "ktm_pipeline_clock.h"
#include "ktm_pipeline_delay.h"
#include "ktm_pipeline_command.h"
#include "ktm_es4g_masks.h"
#include "ktm_es4g_assignment.h"

/* Share ownership serialization with the legacy manual two-task lease. */
#define ktm_pipeline_lock ktm_es4g_ctl_lock
static bool ktm_pipeline_suspended;
static DEFINE_RAW_SPINLOCK(ktm_pipeline_run_lock);
static struct task_struct *ktm_pipeline_run_task;
static u64 ktm_pipeline_run_start, ktm_pipeline_run_end;
static void ktm_pipeline_track(struct task_struct *task)
{
 unsigned long flags;
 raw_spin_lock_irqsave(&ktm_pipeline_run_lock, flags);
 ktm_pipeline_run_task=task;
 ktm_pipeline_run_start=ktm_pipeline_run_end=0;
 raw_spin_unlock_irqrestore(&ktm_pipeline_run_lock, flags);
}
static void ktm_pipeline_special_switch(struct task_struct *prev,struct task_struct *next);
static void ktm_pipeline_sched_switch(void *unused, bool preempt,
 struct task_struct *prev, struct task_struct *next, unsigned int prev_state)
{
 unsigned long flags;
 (void)unused;(void)preempt;(void)prev_state;
 if(prev==next)return;
 ktm_pipeline_special_switch(prev,next);
 if (!READ_ONCE(ktm_pipeline_run_task))
  return;
 raw_spin_lock_irqsave(&ktm_pipeline_run_lock, flags);
 if (prev==ktm_pipeline_run_task)
  ktm_pipeline_run_end=ktime_get_ns();
 if (next==ktm_pipeline_run_task)
  ktm_pipeline_run_start=ktime_get_ns();
 raw_spin_unlock_irqrestore(&ktm_pipeline_run_lock, flags);
}
static struct {
	struct ktm_pipeline_clock clock;
	struct task_struct *a, *b;
	unsigned long long token;
	unsigned int swap_ms, reset_ms, lease_ms;
	int src, dst, original_a, original_b, expected_a, expected_b;
	int last_error;
	u64 frames, swaps, resets, retries;
	unsigned char mask_original[NR_CPUS], mask_expected[NR_CPUS];
	bool mask_owned[NR_CPUS];
    struct task_struct *slot[8];
    int slot_original[8], slot_expected[8];
    u64 slot_original_prop[8], slot_expected_prop[8];
    unsigned int slot_count;
	unsigned int delay_swap_enable;
	unsigned int task_isolate_mask;
	unsigned int mask_config[3]; /* fixed, conditional and period masks */
} ktm_pipeline_state;
static bool ktm_pipeline_busy_locked(void)
{
	return ktm_pipeline_state.token != 0;
}
static struct hrtimer ktm_pipeline_timer;
static void ktm_pipeline_work_fn(struct work_struct *work);
static DECLARE_WORK(ktm_pipeline_work, ktm_pipeline_work_fn);
static void ktm_pipeline_release_locked(void);
#include "ktm_pipeline_special.c"

static bool ktm_pipeline_constraints_valid_locked(void)
{
	unsigned int i;
	for (i = 0; i < 8; i++) {
		struct task_struct *p = ktm_pipeline_state.slot[i];
		struct rq_flags rf;
		struct rq *rq;
		struct hmbird_entity *entity;
		int cpu = ktm_pipeline_state.slot_expected[i];
		bool valid;
		if (!p)
			continue;
		rq = task_rq_lock(p, &rf);
		entity = get_hmbird_ts(p);
		valid = entity && !(p->flags & PF_EXITING) && !p->exit_state &&
			p->sched_class == &hmbird_sched_class &&
			entity->critical_affinity_cpu == cpu &&
			(cpu < 0 || (cpu_active(cpu) && cpumask_test_cpu(cpu, p->cpus_ptr)));
		task_rq_unlock(rq, p, &rf);
		if (!valid)
			return false;
	}
	return true;
}

static void ktm_pipeline_slot_props_locked(void)
{
	unsigned int i;
	for (i = 0; i < 8; i++) {
		struct task_struct *p = ktm_pipeline_state.slot[i];
		struct rq_flags rf;
		struct rq *rq;
		struct hmbird_entity *entity;
		int cpu = ktm_pipeline_state.slot_expected[i];
		unsigned long bits = cpu >= 0 ? 0x200UL : 0;
		if (!p)
			continue;
		if (cpu >= 0 && (ktm_pipeline_state.task_isolate_mask & (1U << cpu)))
			bits |= 0x20000UL;
		rq = task_rq_lock(p, &rf);
		entity = get_hmbird_ts(p);
		if (entity && !(p->flags & PF_EXITING) && !p->exit_state &&
		    entity->critical_affinity_cpu == cpu) {
			entity->top_task_prop = (entity->top_task_prop & ~0x20200UL) | bits;
			ktm_pipeline_state.slot_expected_prop[i] = entity->top_task_prop;
		}
		task_rq_unlock(rq, p, &rf);
	}
}

static unsigned char ktm_pipeline_rq_flags(struct hmbird_rq *hrq)
{
	return (hrq->pipeline ? 1 : 0) | (hrq->exclusive ? 2 : 0) |
		(hrq->period_disallow ? 4 : 0) | (hrq->nonperiod_disallow ? 8 : 0);
}
static void ktm_pipeline_set_rq_flags(struct hmbird_rq *hrq, unsigned char bits)
{
	hrq->pipeline = !!(bits & 1);
	hrq->exclusive = !!(bits & 2);
	hrq->period_disallow = !!(bits & 4);
	hrq->nonperiod_disallow = !!(bits & 8);
}

static void ktm_pipeline_masks_restore_locked(void)
{
	int cpu;
	cpus_read_lock();
	for_each_possible_cpu(cpu) {
		struct rq *rq;
		struct hmbird_rq *hrq;
		unsigned long flags;
		unsigned char field_value, owned;
		if (!ktm_pipeline_state.mask_owned[cpu])
			continue;
		rq = cpu_rq(cpu);
		local_irq_save(flags);
		raw_spin_rq_lock(rq);
		hrq = get_hmbird_rq(rq);
		if (hrq) {
			field_value = ktm_pipeline_rq_flags(hrq);
			/* Each unchanged field is still owned; preserve external changes. */
			owned = (unsigned char)(~(field_value ^ ktm_pipeline_state.mask_expected[cpu])) & 15;
			ktm_pipeline_set_rq_flags(hrq, (field_value & ~owned) |
				(ktm_pipeline_state.mask_original[cpu] & owned));
		}
		raw_spin_rq_unlock(rq);
		local_irq_restore(flags);
		ktm_pipeline_state.mask_owned[cpu] = false;
	}
	cpus_read_unlock();
}

static int ktm_pipeline_masks_apply_locked(const unsigned long long values[29])
{
	struct ktm_es4g_masks plan;
	unsigned int possible = 0, i;
	int cpu;
	if (!values[0] || values[0] != ktm_pipeline_state.token)
		return -EINVAL;
	if (!ktm_pipeline_constraints_valid_locked()) {
		ktm_pipeline_release_locked();
		return -EAGAIN;
	}
	for (i = 1; i <= 4; i++)
		if (values[i] > 0xffffffffULL)
			return -EINVAL;
	/* This original ABI is a 32-bit mask. Never silently truncate CPU IDs. */
	for_each_possible_cpu(cpu) {
		if (cpu >= 32)
			return -E2BIG;
		if (!get_hmbird_rq(cpu_rq(cpu)))
			return -ENODEV;
		possible |= 1U << cpu;
	}
	if (ktm_es4g_masks_build((unsigned int)values[1], (unsigned int)values[2],
		(unsigned int)values[3], (unsigned int)values[4], possible, &plan))
		return -EINVAL;
	cpus_read_lock();
	for_each_possible_cpu(cpu) {
		struct rq *rq = cpu_rq(cpu);
		struct hmbird_rq *hrq = get_hmbird_rq(rq);
		unsigned long flags;
		unsigned char next = 0;
		for (i = 0; i < 4; i++)
			if (plan.field[i] & (1U << cpu))
				next |= 1U << i;
		local_irq_save(flags);
		raw_spin_rq_lock(rq);
		if (!ktm_pipeline_state.mask_owned[cpu])
			ktm_pipeline_state.mask_original[cpu] = ktm_pipeline_rq_flags(hrq);
		ktm_pipeline_state.mask_owned[cpu] = true;
		ktm_pipeline_state.mask_expected[cpu] = next;
		ktm_pipeline_set_rq_flags(hrq, next);
		raw_spin_rq_unlock(rq);
		local_irq_restore(flags);
	}
	cpus_read_unlock();
	for (i = 0; i < 3; i++)
		ktm_pipeline_state.mask_config[i] = (unsigned int)values[i+2];
	ktm_pipeline_state.task_isolate_mask = (unsigned int)values[3];
	ktm_pipeline_slot_props_locked();
	return 0;
}

/* Callers serialize configuration and work with ktm_pipeline_lock. Restore
 * only a value still owned by this lease; never overwrite another controller.
 */
static void ktm_pipeline_release_locked(void)
{
	struct task_struct *a = ktm_pipeline_state.a;
	struct task_struct *b = ktm_pipeline_state.b;
	unsigned int i;
	ktm_pipeline_special_release();
	ktm_pipeline_track(NULL);
	ktm_pipeline_state.delay_swap_enable=0;
	ktm_pipeline_clock_clear(&ktm_pipeline_state.clock);
	ktm_pipeline_masks_restore_locked();
	if (a && !ktm_pipeline_state.slot_count)
		ktm_es4g_restore_one(a, ktm_pipeline_state.original_a,
				     ktm_pipeline_state.expected_a);
	if (b && !ktm_pipeline_state.slot_count)
		ktm_es4g_restore_one(b, ktm_pipeline_state.original_b,
				     ktm_pipeline_state.expected_b);
	for (i = 0; i < 8; i++) {
		struct task_struct *p = ktm_pipeline_state.slot[i];
		struct rq_flags rf;
		struct rq *rq;
		struct hmbird_entity *entity;
		u64 field_value, owned;
		if (!p)
			continue;
		rq = task_rq_lock(p, &rf);
		entity = get_hmbird_ts(p);
		if (entity && !(p->flags & PF_EXITING) && !p->exit_state) {
			if (entity->critical_affinity_cpu == ktm_pipeline_state.slot_expected[i])
				entity->critical_affinity_cpu = ktm_pipeline_state.slot_original[i];
			field_value = entity->top_task_prop;
			owned = ~(field_value ^ ktm_pipeline_state.slot_expected_prop[i]) & 0x20200UL;
			entity->top_task_prop = (field_value & ~owned) |
				(ktm_pipeline_state.slot_original_prop[i] & owned);
		}
		task_rq_unlock(rq, p, &rf);
		put_task_struct(p);
		ktm_pipeline_state.slot[i] = NULL;
	}
	ktm_pipeline_state.slot_count = 0;
	ktm_pipeline_state.task_isolate_mask = 0;
	ktm_pipeline_state.a = ktm_pipeline_state.b = NULL;
	ktm_pipeline_state.token = 0;
	if (a)
		put_task_struct(a);
	if (b)
		put_task_struct(b);
}

static int ktm_pipeline_apply_locked(int action)
{
	int ret, src = ktm_pipeline_state.src, dst = ktm_pipeline_state.dst;
	if (action == KTM_PIPELINE_NONE)
		return 0;
	if (action == KTM_PIPELINE_RELEASE) {
		ktm_pipeline_release_locked();
		return 0;
	}
	if (!ktm_pipeline_constraints_valid_locked()) {
		ktm_pipeline_state.last_error = -EAGAIN;
		ktm_pipeline_release_locked();
		return -EAGAIN;
	}
	if (!ktm_pipeline_state.a || !ktm_pipeline_state.b)
		return ktm_pipeline_state.slot_count ? 0 : -ESRCH;
	/* BASE keeps the first key task on select_cpu_list[0]; SWAP reverses
 * the two. The primitive rechecks live class, cpuset, migration-disabled,
 * task exit and CPU-active state under the scheduler's own locks.
 */
	if (action == KTM_PIPELINE_BASE) {
		int temporary = src;
		src = dst;
		dst = temporary;
	}
	ret = ktm_es4g_migrate_swap(ktm_pipeline_state.a,
		ktm_pipeline_state.b, src, dst);
	if (ret) {
		ktm_pipeline_state.last_error = ret;
		/* KTM_PIPELINE_RETRY_V2: a runnable/sleeping task may not yet
		 * reside on either target CPU. The swap primitive changes neither
		 * task on failure. Keep only the existing, frame-renewed lease
		 * while ownership and placement constraints still hold; a later
		 * real frame/timer action can retry. Never relax task affinity.
		 */
		if ((ret == -EAGAIN || ret == -EBUSY) &&
		    ktm_pipeline_constraints_valid_locked()) {
			ktm_pipeline_state.retries++;
			return 0;
		}
		ktm_pipeline_release_locked();
		return ret;
	}
	ktm_pipeline_state.last_error = 0;
	ktm_pipeline_state.expected_a = dst;
	ktm_pipeline_state.expected_b = src;
	{
		unsigned int i;
		for (i = 0; i < 8; i++) {
			if (ktm_pipeline_state.slot[i] == ktm_pipeline_state.a)
				ktm_pipeline_state.slot_expected[i] = dst;
			if (ktm_pipeline_state.slot[i] == ktm_pipeline_state.b)
				ktm_pipeline_state.slot_expected[i] = src;
		}
	}
	ktm_pipeline_slot_props_locked();
	if (action == KTM_PIPELINE_SWAP)
		ktm_pipeline_state.swaps++;
	else
		ktm_pipeline_state.resets++;
	return 0;
}

static void ktm_pipeline_rearm_locked(void)
{
	u64 deadline = ktm_pipeline_clock_deadline(&ktm_pipeline_state.clock);
	if (deadline)
		hrtimer_start(&ktm_pipeline_timer, ns_to_ktime(deadline), HRTIMER_MODE_ABS);
}

static void ktm_pipeline_work_fn(struct work_struct *work)
{
	int action;
	(void)work;
	mutex_lock(&ktm_pipeline_lock);
	if (!ktm_pipeline_constraints_valid_locked()) {
		ktm_pipeline_state.last_error = -EAGAIN;
		ktm_pipeline_release_locked();
	}
	{
		u64 now=ktime_get_ns();
		bool gc_reset=ktm_pipeline_special_take_reset();
		if(gc_reset && ktm_pipeline_state.clock.active && now>=ktm_pipeline_state.clock.last_ns && now<ktm_pipeline_state.clock.expires_ns){
			/* OEM req_boost takes precedence when work notifications coalesce. */
			ktm_pipeline_state.clock.last_ns=now;ktm_pipeline_state.clock.swapped=0;
			if(ktm_pipeline_state.clock.swap_at_ns<=now)ktm_pipeline_state.clock.swap_at_ns=0;
			if(ktm_pipeline_state.clock.reset_at_ns<=now)ktm_pipeline_state.clock.reset_at_ns=0;
			action=KTM_PIPELINE_BASE;
		}else action = ktm_pipeline_clock_poll(&ktm_pipeline_state.clock, now);
		if (action == KTM_PIPELINE_SWAP && ktm_pipeline_state.delay_swap_enable) {
			unsigned long flags;
			int ready;
			raw_spin_lock_irqsave(&ktm_pipeline_run_lock, flags);
			ready=ktm_pipeline_delay_ready(now,ktm_pipeline_state.clock.frame_ns,
				&ktm_pipeline_run_start,ktm_pipeline_run_end);
			raw_spin_unlock_irqrestore(&ktm_pipeline_run_lock, flags);
			if (!ready) {
				ktm_pipeline_state.clock.swapped=0;
				/* OEM hrtimer retry interval is exactly 500000 ns. */
				if (now <= ~0ULL-500000ULL)
					ktm_pipeline_state.clock.swap_at_ns=now+500000ULL;
				action=KTM_PIPELINE_NONE;
			}
		}
	}
	if (action >= 0)
		ktm_pipeline_apply_locked(action);
	ktm_pipeline_rearm_locked();
	mutex_unlock(&ktm_pipeline_lock);
}

static enum hrtimer_restart ktm_pipeline_timer_fn(struct hrtimer *timer)
{
	(void)timer;
	/* Migration may sleep and take rq locks: never perform it in this callback. */
	queue_work(system_highpri_wq, &ktm_pipeline_work);
	return HRTIMER_NORESTART;
}

static int ktm_pipeline_pm_event(struct notifier_block *nb,
				 unsigned long event, void *unused)
{
	(void)nb;
	(void)unused;
	if (event == PM_SUSPEND_PREPARE || event == PM_HIBERNATION_PREPARE) {
		mutex_lock(&ktm_pipeline_lock);
		ktm_pipeline_suspended = true;
		hrtimer_cancel(&ktm_pipeline_timer);
		ktm_pipeline_release_locked();
		mutex_unlock(&ktm_pipeline_lock);
	} else if (event == PM_POST_SUSPEND || event == PM_POST_HIBERNATION) {
		mutex_lock(&ktm_pipeline_lock);
		ktm_pipeline_suspended = false;
		mutex_unlock(&ktm_pipeline_lock);
	}
	return NOTIFY_OK;
}
static struct notifier_block ktm_pipeline_pm_nb = {
	.notifier_call = ktm_pipeline_pm_event,
};


/* group token tgid swap_ms reset_ms lease_ms cpu[8] (tid priority)[8]
 * CPU=255 encodes an unassigned rank. No application-name heuristics are
 * embedded here; the original stable prefix ranking is used unchanged.
 */
static int ktm_pipeline_group_locked(const unsigned long long value[29])
{
	struct task_struct *tasks[8] = {0};
	struct ktm_pipeline_clock clock = {0};
	int priority[8], cpus[8], assigned[8], original[8];
	u64 original_prop[8];
	unsigned int i, j, count = 0;
	unsigned int preserved_masks[3] = {0};
	unsigned int preserved_delay=0, preserved_gc=0;
	int ret = -EINVAL, first = -1, second = -1;
	u64 now = ktime_get_ns();
	if (!value[0] || !value[1] || value[1] > 0x7fffffffULL ||
	    value[2] > 20 || value[3] > 2000 || value[4] > 2000 ||
	    ktm_pipeline_clock_frame(&clock, now, now, 1,
		(unsigned int)value[2], (unsigned int)value[3], (unsigned int)value[4]) < 0)
		return -EINVAL;
	if (ktm_es4g_lease.a || (ktm_pipeline_state.token &&
	    ktm_pipeline_state.token != value[0]))
		return -EBUSY;
	for (i = 0; i < 8; i++) {
		if (value[5+i] != 255 && (value[5+i] >= 8 || value[5+i] >= (unsigned int)nr_cpu_ids))
			return -EINVAL;
		cpus[i] = value[5+i] == 255 ? -1 : (int)value[5+i];
		if (value[13+2*i] > 0x7fffffffULL || value[14+2*i] > 8 ||
		    (!!value[13+2*i] != !!value[14+2*i]))
			return -EINVAL;
		priority[i] = (int)value[14+2*i];
		for (j = 0; j < i; j++)
			if (priority[i] && value[13+2*i] == value[13+2*j])
				return -EINVAL;
	}
	if (ktm_es4g_assignment(priority, cpus, assigned))
		return -EINVAL;
	/* Acquire references and validate the entire transaction before release. */
	for (i = 0; i < 8; i++) {
		struct rq_flags rf;
		struct rq *rq;
		struct hmbird_entity *entity;
		if (!priority[i])
			continue;
		tasks[i] = ktm_es4g_task_get((int)value[13+2*i]);
		if (!tasks[i]) {
			ret = -ESRCH;
			goto out;
		}
		rq = task_rq_lock(tasks[i], &rf);
		entity = get_hmbird_ts(tasks[i]);
		ret = -ESRCH;
		if (task_tgid_nr(tasks[i]) != (int)value[1] ||
		    (tasks[i]->flags & PF_EXITING) || tasks[i]->exit_state) {
			task_rq_unlock(rq, tasks[i], &rf);
			goto out;
		}
		ret = -EINVAL;
		if (entity && tasks[i]->sched_class == &hmbird_sched_class &&
		    (assigned[i] < 0 || (cpu_active(assigned[i]) &&
		     cpumask_test_cpu(assigned[i], tasks[i]->cpus_ptr))))
			ret = 0;
		task_rq_unlock(rq, tasks[i], &rf);
		if (ret)
			goto out;
		count++;
	}
	if (!count) {
		ret = -EINVAL;
		goto out;
	}
	if (ktm_pipeline_state.token == value[0])
		preserved_gc=READ_ONCE(ktm_pipeline_gc_opt);
	if (ktm_pipeline_state.token == value[0])
		preserved_delay=ktm_pipeline_state.delay_swap_enable;
	if (ktm_pipeline_state.token == value[0])
		for (i = 0; i < 3; i++)
			preserved_masks[i] = ktm_pipeline_state.mask_config[i];
	hrtimer_cancel(&ktm_pipeline_timer);
	ktm_pipeline_release_locked();
	/* Recheck under the actual task/rq locks before every assignment. */
	for (i = 0; i < 8; i++) {
		struct rq_flags rf;
		struct rq *rq;
		struct hmbird_entity *entity;
		if (!tasks[i])
			continue;
		rq = task_rq_lock(tasks[i], &rf);
		entity = get_hmbird_ts(tasks[i]);
		if (!entity || (tasks[i]->flags & PF_EXITING) || tasks[i]->exit_state ||
		    tasks[i]->sched_class != &hmbird_sched_class ||
		    (assigned[i] >= 0 && (!cpu_active(assigned[i]) ||
		     !cpumask_test_cpu(assigned[i], tasks[i]->cpus_ptr)))) {
			task_rq_unlock(rq, tasks[i], &rf);
			ret = -EAGAIN;
			ktm_pipeline_release_locked();
			goto out;
		}
		original[i] = entity->critical_affinity_cpu;
		original_prop[i] = entity->top_task_prop;
		entity->critical_affinity_cpu = assigned[i];
		entity->top_task_prop = (entity->top_task_prop & ~0x20200UL) |
			(assigned[i] >= 0 ? 0x200UL : 0);
		ktm_pipeline_state.slot_original[i] = original[i];
		ktm_pipeline_state.slot_expected[i] = assigned[i];
		ktm_pipeline_state.slot_original_prop[i] = original_prop[i];
		ktm_pipeline_state.slot_expected_prop[i] = entity->top_task_prop;
		ktm_pipeline_state.slot[i] = tasks[i];
		ktm_pipeline_state.slot_count++;
		task_rq_unlock(rq, tasks[i], &rf);
		tasks[i] = NULL;
	}
	/* The first two ranked, assigned tasks are pipeline candidates. */
	for (i = 1; i <= 8; i++)
		for (j = 0; j < 8; j++)
			if (priority[j] == (int)i && assigned[j] >= 0) {
				if (first < 0)
					first = (int)j;
				else if (second < 0 && assigned[j] != assigned[first])
					second = (int)j;
			}
	if (first >= 0 && second >= 0) {
		ktm_pipeline_state.a = ktm_pipeline_state.slot[first];
		ktm_pipeline_state.b = ktm_pipeline_state.slot[second];
		get_task_struct(ktm_pipeline_state.a);
		get_task_struct(ktm_pipeline_state.b);
		ktm_pipeline_state.src = assigned[first];
		ktm_pipeline_state.dst = assigned[second];
	}
	ktm_pipeline_state.clock = clock;
	ktm_pipeline_state.clock.frame_ns = 0;
	ktm_pipeline_state.clock.sequence = 0;
	ktm_pipeline_state.clock.swap_at_ns = ktm_pipeline_state.clock.reset_at_ns = 0;
	ktm_pipeline_state.token = value[0];
	ktm_pipeline_state.delay_swap_enable=preserved_delay && ktm_pipeline_state.a;
	ktm_pipeline_track(ktm_pipeline_state.delay_swap_enable ? ktm_pipeline_state.a : NULL);
	ktm_pipeline_special_keys(ktm_pipeline_state.a,ktm_pipeline_state.b,preserved_gc);
	ktm_pipeline_state.swap_ms = (unsigned int)value[2];
	ktm_pipeline_state.reset_ms = (unsigned int)value[3];
	ktm_pipeline_state.lease_ms = (unsigned int)value[4];
	ktm_pipeline_state.last_error = 0;
    {
        unsigned long long masks[29] = {value[0],0,preserved_masks[0],preserved_masks[1],preserved_masks[2]};
        for (i = 0; i < 8; i++)
            if (priority[i] && assigned[i] >= 0)
                masks[1] |= 1ULL << assigned[i];
        ret = ktm_pipeline_masks_apply_locked(masks);
        if (ret) {
            ktm_pipeline_release_locked();
            goto out;
        }
    }
	ktm_pipeline_rearm_locked();
	ret = 0;
out:
	for (i = 0; i < 8; i++)
		if (tasks[i])
			put_task_struct(tasks[i]);
	return ret;
}

static ssize_t ktm_pipeline_write(struct file *file, const char __user *buffer,
				 size_t count, loff_t *position)
{
	char command[768];
	unsigned long long value[29];
	int operation;
	unsigned long long token, sequence;
	int ret = -EINVAL;
	(void)file;
	if (!capable(CAP_SYS_NICE))
		return -EPERM;
	if (!count || count >= sizeof(command) || *position)
		return -EINVAL;
	if (copy_from_user(command, buffer, count))
		return -EFAULT;
	if (memchr(command, '\0', count))
		return -EINVAL;
	command[count] = '\0';
	strim(command);
	operation = ktm_pipeline_parse(command, value);
	if (operation < 0)
		return -EINVAL;
	mutex_lock(&ktm_pipeline_lock);
	if (ktm_pipeline_suspended) {
		ret = -EBUSY;
		goto out;
	}
	if (ktm_pipeline_state.clock.active &&
	    ktime_get_ns() >= ktm_pipeline_state.clock.expires_ns) {
		hrtimer_cancel(&ktm_pipeline_timer);
		ktm_pipeline_release_locked();
	}
	if (operation == KTM_PIPE_RELEASE) {
		hrtimer_cancel(&ktm_pipeline_timer);
		ktm_pipeline_release_locked();
		ret = 0;
	} else if (operation == KTM_PIPE_GROUP) {
		ret = ktm_pipeline_group_locked(value);
	} else if (operation == KTM_PIPE_MASKS) {
		ret = ktm_pipeline_masks_apply_locked(value);
	} else if (operation == KTM_PIPE_FEATURES) {
		if(!value[0]||value[0]!=ktm_pipeline_state.token||value[1]>1)goto out;
		ktm_pipeline_special_features((unsigned int)value[1]);ret=0;
	} else if (operation == KTM_PIPE_DELAY) {
		if (!value[0] || value[0]!=ktm_pipeline_state.token || value[1]>1 ||
		    (value[1] && !ktm_pipeline_state.a))
			goto out;
		ktm_pipeline_state.delay_swap_enable=(unsigned int)value[1];
		ktm_pipeline_track(value[1] ? ktm_pipeline_state.a : NULL);
		ret=0;
	} else if (operation == KTM_PIPE_EVENT) {
        token = value[0]; sequence = value[1];
		if (!token || token != ktm_pipeline_state.token)
			goto out;
        u64 event_now = ktime_get_ns();
		ret = ktm_pipeline_clock_frame(&ktm_pipeline_state.clock,
			event_now, event_now, sequence, ktm_pipeline_state.swap_ms,
			ktm_pipeline_state.reset_ms, ktm_pipeline_state.lease_ms);
		if (ret < 0) {
			ret = -EINVAL;
			goto out;
		}
		hrtimer_cancel(&ktm_pipeline_timer);
		ktm_pipeline_state.frames++;
		ret = ktm_pipeline_apply_locked(KTM_PIPELINE_BASE);
		ktm_pipeline_rearm_locked();
	} else if (operation == KTM_PIPE_PAIR) {
        unsigned long long group[29] = {0};
        unsigned int i;
        for (i = 1; i < 9; i++)
            if (value[i] > 0x7fffffffULL)
                goto out;
        // Translate the two-task form into the same full registration path.
        group[0]=value[0]; group[1]=value[1];
        group[2]=value[6]; group[3]=value[7]; group[4]=value[8];
        group[5]=value[4]; group[6]=value[5];
        for (i=7;i<13;i++)group[i]=255;
        group[13]=value[2];group[14]=1;
        group[15]=value[3];group[16]=1;
        if (value[4] == value[5])goto out;
        ret = ktm_pipeline_group_locked(group);
    }

out:
	mutex_unlock(&ktm_pipeline_lock);
	return ret ? ret : (ssize_t)count;
}

static int ktm_pipeline_show(struct seq_file *m, void *unused)
{
	u64 swap_stats[KTM_ES4G_SWAP_STATS_COUNT];
	(void)unused;
	mutex_lock(&ktm_pipeline_lock);
	ktm_es4g_get_swap_stats(swap_stats);
	seq_printf(m, "KTM_PIPELINE_V1 token=%llu active=%u swapped=%u frames=%llu swaps=%llu resets=%llu error=%d delay=%u gc=%u binder_active=%u gc_events=%llu retries=%llu\n",
		ktm_pipeline_state.token, (unsigned int)(ktm_pipeline_state.clock.active &&
		ktime_get_ns() < ktm_pipeline_state.clock.expires_ns),
		ktm_pipeline_state.clock.swapped, ktm_pipeline_state.frames,
		ktm_pipeline_state.swaps, ktm_pipeline_state.resets,
		ktm_pipeline_state.last_error, ktm_pipeline_state.delay_swap_enable,
		READ_ONCE(ktm_pipeline_gc_opt),READ_ONCE(ktm_pipeline_binder_count),
		(unsigned long long)READ_ONCE(ktm_pipeline_gc_events), (unsigned long long)ktm_pipeline_state.retries);
	seq_printf(m, "KTM_ES4G_WAKE_V2 position_retry=%llu migration_disabled=%llu affinity_retry=%llu migrating_retry=%llu sleeping_updates=%llu commits=%llu\n",
		(unsigned long long)swap_stats[0], (unsigned long long)swap_stats[1],
		(unsigned long long)swap_stats[2], (unsigned long long)swap_stats[3],
		(unsigned long long)swap_stats[4], (unsigned long long)swap_stats[5]);
	mutex_unlock(&ktm_pipeline_lock);
	return 0;
}
static int ktm_pipeline_open(struct inode *inode, struct file *file)
{
	(void)inode;
	return single_open(file, ktm_pipeline_show, NULL);
}
HMBIRD_PROC_OPS(ktm_pipeline, ktm_pipeline_open, ktm_pipeline_write);

static int ktm_pipeline_register(struct proc_dir_entry *parent)
{
	int ret;
	hrtimer_init(&ktm_pipeline_timer, CLOCK_MONOTONIC, HRTIMER_MODE_ABS);
	ktm_pipeline_timer.function = ktm_pipeline_timer_fn;
	hrtimer_init(&ktm_pipeline_gc_timer,CLOCK_MONOTONIC,HRTIMER_MODE_ABS);
	ktm_pipeline_gc_timer.function=ktm_pipeline_gc_timer_fn;
	ret = register_pm_notifier(&ktm_pipeline_pm_nb);
	if (ret)
		return ret;
	ret=register_trace_sched_switch(ktm_pipeline_sched_switch,NULL);
	if (ret) {
		unregister_pm_notifier(&ktm_pipeline_pm_nb);
		return ret;
	}
	ret=register_trace_sched_waking(ktm_pipeline_special_waking,NULL);
	if(ret){
		unregister_trace_sched_switch(ktm_pipeline_sched_switch,NULL);
		tracepoint_synchronize_unregister();unregister_pm_notifier(&ktm_pipeline_pm_nb);return ret;
	}
	if (!proc_create("ktm_pipeline", 0600, parent, &ktm_pipeline_proc_ops)) {
		unregister_trace_sched_waking(ktm_pipeline_special_waking,NULL);
		unregister_trace_sched_switch(ktm_pipeline_sched_switch,NULL);
		tracepoint_synchronize_unregister();
		unregister_pm_notifier(&ktm_pipeline_pm_nb);
		return -ENOMEM;
	}
	return 0;
}
