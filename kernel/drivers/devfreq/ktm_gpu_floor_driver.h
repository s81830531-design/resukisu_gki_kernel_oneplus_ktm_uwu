/* SPDX-License-Identifier: GPL-2.0-only */
/* Included only by the existing msm-adreno-tz governor. No cooling or max cap writes. */
#include <linux/string.h>
#include <linux/slab.h>
#include "ktm_gpu_floor_state.h"
static DEFINE_SPINLOCK(ktm_fps_floor_lock);
static struct ktm_gpu_floor_state ktm_fps_floor;
static void ktm_fps_clear(void) {
    unsigned long flags;
    spin_lock_irqsave(&ktm_fps_floor_lock,flags);
    memset(&ktm_fps_floor,0,sizeof(ktm_fps_floor));
    spin_unlock_irqrestore(&ktm_fps_floor_lock,flags);
}
static unsigned long ktm_fps_hz(void) {
    unsigned long flags,value;
    spin_lock_irqsave(&ktm_fps_floor_lock,flags);
    value=ktm_gpu_floor_get(&ktm_fps_floor,ktime_to_ms(ktime_get_boottime()));
    spin_unlock_irqrestore(&ktm_fps_floor_lock,flags);
    return value;
}
static ssize_t ktm_fps_floor_store(struct device *dev,struct device_attribute *attr,
        const char *buf,size_t count) {
    struct devfreq *df=to_devfreq(dev);
    char input[128],**args;int argc,ret=-EINVAL;
    u64 token;unsigned int hz,ttl;unsigned long flags;
    if(!count || count>=sizeof(input) || memchr(buf,0,count))return -EINVAL;
    memcpy(input,buf,count);input[count]=0;
    args=argv_split(GFP_KERNEL,input,&argc);if(!args)return -ENOMEM;
    if(argc>=2 && !kstrtou64(args[1],10,&token) && token) {
        spin_lock_irqsave(&ktm_fps_floor_lock,flags);
        if(argc==2 && !strcmp(args[0],"release"))
            ret=ktm_gpu_floor_release(&ktm_fps_floor,token);
        else if(argc==4 && !strcmp(args[0],"lease") && !kstrtouint(args[2],10,&hz) &&
                !kstrtouint(args[3],10,&ttl) && df->profile->max_state &&
                df->profile->freq_table[0]<=U32_MAX)
            ret=ktm_gpu_floor_update(&ktm_fps_floor,token,ktime_to_ms(ktime_get_boottime()),
                    hz,ttl,df->profile->freq_table[0]);
        spin_unlock_irqrestore(&ktm_fps_floor_lock,flags);
    }
    argv_free(args);
    if(ret==-2)return -EBUSY;
    if(ret)return -EINVAL;
    /* Do not wait on the devfreq lock from an active kernfs store: governor
     * teardown may own that lock while removing this attribute. A normal busy
     * update is retriable; a failed request must not leave a lease behind. */
    if(!mutex_trylock(&df->lock))ret=-EBUSY;
    else {ret=update_devfreq(df);mutex_unlock(&df->lock);}
    if(ret) {
        spin_lock_irqsave(&ktm_fps_floor_lock,flags);
        (void)ktm_gpu_floor_release(&ktm_fps_floor,token);
        spin_unlock_irqrestore(&ktm_fps_floor_lock,flags);
        return ret;
    }
    return (ssize_t)count;
}
static ssize_t ktm_fps_floor_show(struct device *dev,struct device_attribute *attr,char *buf) {
    unsigned long flags;struct ktm_gpu_floor_state snapshot;u64 now;
    struct devfreq *df=to_devfreq(dev);
    unsigned long current_hz;
    if(!df->profile)return -EINVAL;
    /* Match devfreq.c:cur_freq_show. Query the driver's current clock, using
     * the existing previous_freq fallback when that callback is unavailable. */
    if(!df->profile->get_cur_freq ||
            df->profile->get_cur_freq(df->dev.parent,&current_hz))
        current_hz=READ_ONCE(df->previous_freq);
    spin_lock_irqsave(&ktm_fps_floor_lock,flags);snapshot=ktm_fps_floor;
    spin_unlock_irqrestore(&ktm_fps_floor_lock,flags);now=ktime_to_ms(ktime_get_boottime());
    return scnprintf(buf,PAGE_SIZE,"KTM_FPS_GPU_FLOOR_V2 token=%llu hz=%u remaining_ms=%llu current_hz=%lu\n",
        (unsigned long long)snapshot.token,ktm_gpu_floor_get(&snapshot,now),
        (unsigned long long)(now<snapshot.expires_ms ? snapshot.expires_ms-now : 0),current_hz);
}
static DEVICE_ATTR(ktm_fps_floor,0600,ktm_fps_floor_show,ktm_fps_floor_store);
