/* SPDX-License-Identifier: GPL-2.0-only */
/* KGSL compatibility input: actual successful command-submitting tasks only.
 * Root-owned leased observation. No claim of OEM render-ranking equivalence.
 */
#ifndef KTM_GPU_SUBMIT_HOST_TEST
#include <linux/cred.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/spinlock.h>
#endif
#include "ktm_gpu_submit_state.h"
static DEFINE_SPINLOCK(ktm_gpu_submit_lock);
static struct ktm_gpu_submit_state ktm_gpu_submits;

static void ktm_gpu_submit_success(void)
{
 unsigned long flags;
 if (!READ_ONCE(ktm_gpu_submits.token))
  return;
 spin_lock_irqsave(&ktm_gpu_submit_lock, flags);
 ktm_gpu_submit_record(&ktm_gpu_submits, task_tgid_nr(current),
  __kuid_val(current_uid()), task_pid_nr(current),
  nsec_to_clock_t(current->start_boottime), ktime_get_ns());
 spin_unlock_irqrestore(&ktm_gpu_submit_lock, flags);
}

static int ktm_gpu_submit_parse(const char *buf, size_t count,
 unsigned long long values[4])
{
 unsigned n=0,expected;size_t pos;
 if(!count || count>120 || memchr(buf,0,count))return -EINVAL;
 if(buf[count-1]=='\n')count--;
 if(count>8 && !memcmp(buf,"observe ",8)){pos=8;expected=4;}
 else if(count>8 && !memcmp(buf,"release ",8)){pos=8;expected=1;}
 else return -EINVAL;
 while(pos<count){
  unsigned long long value=0;size_t first=pos;
  if(n>=expected)return -EINVAL;
  while(pos<count && buf[pos]>='0' && buf[pos]<='9'){
   unsigned digit=buf[pos++]-'0';
   if(value>(~0ULL-digit)/10)return -ERANGE;
   value=value*10+digit;
  }
  if(pos==first)return -EINVAL;
  values[n++]=value;
  if(pos<count && (buf[pos++]!=' ' || pos==count))return -EINVAL;
 }
 if(n!=expected || !values[0])return -EINVAL;
 if(expected==4 && (values[1]>0x7fffffffULL || values[2]>0xffffffffULL ||
    values[3]>2000))return -ERANGE;
 return expected;
}

static ssize_t ktm_gpu_submitters_store(struct device *dev,
 struct device_attribute *attr, const char *buf, size_t count)
{
 unsigned long flags;unsigned long long v[4]={0};int n,ret;
 (void)dev;(void)attr;
 if(!uid_eq(current_euid(),GLOBAL_ROOT_UID))return -EPERM;
 n=ktm_gpu_submit_parse(buf,count,v);if(n<0)return n;
 spin_lock_irqsave(&ktm_gpu_submit_lock,flags);
 if(n==4)ret=ktm_gpu_submit_observe(&ktm_gpu_submits,v[0],v[1],v[2],v[3],ktime_get_ns());
 else ret=ktm_gpu_submit_release(&ktm_gpu_submits,v[0],ktime_get_ns());
 spin_unlock_irqrestore(&ktm_gpu_submit_lock,flags);
 if(ret)return -EBUSY;
 return count;
}
static ssize_t ktm_gpu_submitters_show(struct device *dev,
 struct device_attribute *attr,char *buf)
{
 struct ktm_gpu_submit_state snapshot;unsigned long flags;unsigned i;
 u64 now=ktime_get_ns();ssize_t length;
 (void)dev;(void)attr;
 spin_lock_irqsave(&ktm_gpu_submit_lock,flags);
 if(ktm_gpu_submits.token && now>=ktm_gpu_submits.expiry_ns)
  ktm_gpu_submit_clear(&ktm_gpu_submits);
 snapshot=ktm_gpu_submits;
 spin_unlock_irqrestore(&ktm_gpu_submit_lock,flags);
 length=scnprintf(buf,PAGE_SIZE,
  "KTM_GPU_SUBMIT_V1 token=%llu tgid=%u uid=%u remaining_ms=%llu overflow=%llu\n",
  snapshot.token,snapshot.tgid,snapshot.uid,
  snapshot.expiry_ns>now?div_u64(snapshot.expiry_ns-now,1000000):0,
  snapshot.overflow);
 for(i=0;i<KTM_GPU_SUBMIT_ROWS;i++){
  struct ktm_gpu_submit_row *r=&snapshot.row[i];
  if(!r->tid || now<r->last_ns || now-r->last_ns>=1000000000ULL)continue;
  length+=scnprintf(buf+length,PAGE_SIZE-length,"%u %llu %llu %llu\n",
   r->tid,r->birth,r->submits,r->last_ns);
 }
 return length;
}
static DEVICE_ATTR(ktm_gpu_submitters,0600,ktm_gpu_submitters_show,ktm_gpu_submitters_store);
static void ktm_gpu_submit_observer_init(struct kgsl_device *device)
{
 int ret=device_create_file(device->dev,&dev_attr_ktm_gpu_submitters);
 if(ret)dev_warn(device->dev,"KTM GPU submission observer unavailable: %d\n",ret);
}
static void ktm_gpu_submit_observer_remove(struct kgsl_device *device)
{
 unsigned long flags;
 device_remove_file(device->dev,&dev_attr_ktm_gpu_submitters);
 spin_lock_irqsave(&ktm_gpu_submit_lock,flags);
 ktm_gpu_submit_clear(&ktm_gpu_submits);
 spin_unlock_irqrestore(&ktm_gpu_submit_lock,flags);
}
