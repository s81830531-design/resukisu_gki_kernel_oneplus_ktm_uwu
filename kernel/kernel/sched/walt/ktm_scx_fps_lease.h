/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KTM_SCX_FPS_LEASE_H
#define KTM_SCX_FPS_LEASE_H
#include <linux/cpufreq.h>
#include <linux/pm_qos.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>
#include <linux/ktime.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/sysfs.h>
#include <linux/errno.h>
#include <linux/string.h>

/* KTM transport for the recovered OEM CPU min/max vector. A governor-owned
 * QoS pair, not a write to another controller's scaling_min/max or soft limits.
 * Every request expires independently of producer events and process cleanup.
 */
struct ktm_scx_fps_lease {
    struct mutex lock;
    struct delayed_work expiry;
    struct freq_qos_request minimum, maximum;
    struct cpufreq_policy *policy;
    u64 owner, sequence, deadline_ns, requests, releases, expirations, errors;
    u32 min_khz, max_khz;
    bool ready, started;
};

/* Caller holds lease->lock, never the governor's raw spinlock. */
static int ktm_scx_fps_bounds(struct ktm_scx_fps_lease *lease, u32 min, u32 max)
{
    int ret;
    /* Remove the old minimum before lowering the maximum. Core policy limits
     * and other owners remain in force throughout the update. */
    ret = freq_qos_update_request(&lease->minimum, FREQ_QOS_MIN_DEFAULT_VALUE);
    if (ret < 0)
        goto failed;
    ret = freq_qos_update_request(&lease->maximum,
                                 max ? max : FREQ_QOS_MAX_DEFAULT_VALUE);
    if (ret < 0)
        goto failed;
    ret = freq_qos_update_request(&lease->minimum,
                                 min ? min : FREQ_QOS_MIN_DEFAULT_VALUE);
    if (ret >= 0) {
        lease->min_khz = min;
        lease->max_khz = max;
        return 0;
    }
failed:
    lease->errors++;
    /* A failed partial transaction must not retain this owner's restriction. */
    freq_qos_update_request(&lease->minimum, FREQ_QOS_MIN_DEFAULT_VALUE);
    freq_qos_update_request(&lease->maximum, FREQ_QOS_MAX_DEFAULT_VALUE);
    lease->min_khz = lease->max_khz = 0;
    lease->deadline_ns = 0;
    return ret;
}

static void ktm_scx_fps_expiry(struct work_struct *work)
{
    struct ktm_scx_fps_lease *lease = container_of(to_delayed_work(work),
                                                 struct ktm_scx_fps_lease, expiry);
    u64 now;
    mutex_lock(&lease->lock);
    now = ktime_get_boottime_ns();
    if (lease->started && lease->deadline_ns) {
        if (now < lease->deadline_ns) {
            mod_delayed_work(system_wq, &lease->expiry,
                             nsecs_to_jiffies(lease->deadline_ns - now) + 1);
        } else {
            lease->expirations++;
            ktm_scx_fps_bounds(lease, 0, 0);
            lease->deadline_ns = 0;
        }
    }
    mutex_unlock(&lease->lock);
}

static int ktm_scx_fps_init(struct ktm_scx_fps_lease *lease,
                            struct cpufreq_policy *policy)
{
    int ret;
    lease->policy = policy;
    mutex_init(&lease->lock);
    INIT_DELAYED_WORK(&lease->expiry, ktm_scx_fps_expiry);
    ret = freq_qos_add_request(&policy->constraints, &lease->minimum,
                              FREQ_QOS_MIN, FREQ_QOS_MIN_DEFAULT_VALUE);
    if (ret < 0)
        goto failed;
    ret = freq_qos_add_request(&policy->constraints, &lease->maximum,
                              FREQ_QOS_MAX, FREQ_QOS_MAX_DEFAULT_VALUE);
    if (ret < 0) {
        freq_qos_remove_request(&lease->minimum);
        goto failed;
    }
    lease->ready = true;
    return 0;
failed:
    mutex_destroy(&lease->lock);
    return ret;
}

static void ktm_scx_fps_start(struct ktm_scx_fps_lease *lease)
{
    mutex_lock(&lease->lock);
    lease->owner = lease->sequence = lease->deadline_ns = 0;
    lease->started = true;
    mutex_unlock(&lease->lock);
}

static void ktm_scx_fps_stop(struct ktm_scx_fps_lease *lease)
{
    if (!lease->ready)
        return;
    mutex_lock(&lease->lock);
    /* Refuse new writes before draining work; a racing writer cannot rearm it. */
    lease->started = false;
    ktm_scx_fps_bounds(lease, 0, 0);
    lease->deadline_ns = lease->owner = lease->sequence = 0;
    mutex_unlock(&lease->lock);
    cancel_delayed_work_sync(&lease->expiry);
}

static void ktm_scx_fps_destroy(struct ktm_scx_fps_lease *lease)
{
    if (!lease->ready)
        return;
    ktm_scx_fps_stop(lease);
    freq_qos_remove_request(&lease->minimum);
    freq_qos_remove_request(&lease->maximum);
    lease->ready = false;
    mutex_destroy(&lease->lock);
}

static ssize_t ktm_scx_fps_show(struct ktm_scx_fps_lease *lease, char *buf)
{
    ssize_t n;
    u64 now, remaining;
    mutex_lock(&lease->lock);
    now = ktime_get_boottime_ns();
    remaining = lease->deadline_ns > now ?
                DIV_ROUND_UP_ULL(lease->deadline_ns - now, 1000000ULL) : 0;
    n = sysfs_emit(buf, "KTM_CPU_FPS_QOS_V1 owner=%llu sequence=%llu min_khz=%u max_khz=%u remaining_ms=%llu requests=%llu releases=%llu expirations=%llu errors=%llu ready=%u\n",
                   (unsigned long long)lease->owner,
                   (unsigned long long)lease->sequence, lease->min_khz, lease->max_khz,
                   (unsigned long long)remaining,
                   (unsigned long long)lease->requests,
                   (unsigned long long)lease->releases,
                   (unsigned long long)lease->expirations,
                   (unsigned long long)lease->errors, (unsigned int)lease->started);
    mutex_unlock(&lease->lock);
    return n;
}

static ssize_t ktm_scx_fps_store(struct ktm_scx_fps_lease *lease,
                                const char *buf, size_t count)
{
    unsigned long long owner, sequence;
    unsigned int min = 0, max = 0, ttl = 0;
    bool release = false;
    char extra;
    u64 now;
    int ret;
    if (memchr(buf, '-', count) || memchr(buf, '+', count))
        return -EINVAL;
    if (sscanf(buf, "lease %llu %llu %u %u %u %c", &owner, &sequence,
               &min, &max, &ttl, &extra) != 5) {
        if (sscanf(buf, "release %llu %llu %c", &owner, &sequence, &extra) != 2)
            return -EINVAL;
        release = true;
    }
    if (!owner || !sequence || (!release &&
        (ttl < 10 || ttl > 250 || min < lease->policy->cpuinfo.min_freq ||
         min > lease->policy->cpuinfo.max_freq || max < lease->policy->cpuinfo.min_freq ||
         max > lease->policy->cpuinfo.max_freq)))
        return -EINVAL;
    mutex_lock(&lease->lock);
    now = ktime_get_boottime_ns();
    if (!lease->started) {
        ret = -ESHUTDOWN;
        goto out;
    }
    if ((release && owner != lease->owner) ||
        (lease->owner && owner != lease->owner && lease->deadline_ns > now)) {
        ret = -EBUSY;
        goto out;
    }
    if (owner == lease->owner && sequence <= lease->sequence) {
        ret = -ESTALE;
        goto out;
    }
    ret = ktm_scx_fps_bounds(lease, min, max);
    if (ret < 0)
        goto out;
    lease->owner = owner;
    lease->sequence = sequence;
    if (release) {
        lease->releases++;
        lease->deadline_ns = 0;
        cancel_delayed_work(&lease->expiry);
    } else {
        lease->requests++;
        lease->deadline_ns = now + (u64)ttl * 1000000ULL;
        mod_delayed_work(system_wq, &lease->expiry, msecs_to_jiffies(ttl));
    }
    ret = count;
out:
    mutex_unlock(&lease->lock);
    return ret;
}
#endif
