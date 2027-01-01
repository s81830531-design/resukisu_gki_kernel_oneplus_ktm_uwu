/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by ktm_pipeline.c; IRQ callbacks never take the control mutex. */
#include "ktm_pipeline_gc.h"
#define KTM_PIPE_BINDERS 64
#define KTM_PIPE_BINDER_BITS 0xffffffff80000000ULL
struct ktm_pipeline_binder {
 struct task_struct *task;
 int original_cpu, expected_cpu;
 u64 original_bits;
};
static u64 ktm_pipeline_binder_bits_restore(u64 value,u64 original)
{
 u64 owned=value&KTM_PIPE_BINDER_BITS;
 return (value&~owned)|(original&owned);
}
static struct ktm_pipeline_binder ktm_pipeline_binders[KTM_PIPE_BINDERS];
static struct task_struct *ktm_pipeline_primary, *ktm_pipeline_second;
static unsigned int ktm_pipeline_gc_opt, ktm_pipeline_binder_count;
static bool ktm_pipeline_gc_reset_pending;
static u64 ktm_pipeline_gc_deadline, ktm_pipeline_gc_events, ktm_pipeline_binder_overflow;
static struct hrtimer ktm_pipeline_gc_timer;
static void ktm_pipeline_binder_restore(struct ktm_pipeline_binder *entry)
{
 struct task_struct *p=entry->task;
 struct rq_flags rf;
 struct rq *rq;
 struct hmbird_entity *entity;
 if(!p)return;
 rq=task_rq_lock(p,&rf);entity=get_hmbird_ts(p);
 if(entity && !(p->flags&PF_EXITING) && !p->exit_state){
  if(entity->critical_affinity_cpu==entry->expected_cpu)
   entity->critical_affinity_cpu=entry->original_cpu;
  entity->top_task_prop=ktm_pipeline_binder_bits_restore(entity->top_task_prop,entry->original_bits);
 }
 task_rq_unlock(rq,p,&rf);put_task_struct(p);
}
static void ktm_pipeline_special_release(void)
{
 unsigned long flags;unsigned int i;
 raw_spin_lock_irqsave(&ktm_pipeline_run_lock,flags);
 ktm_pipeline_primary=ktm_pipeline_second=NULL;
 ktm_pipeline_gc_opt=0;ktm_pipeline_gc_reset_pending=false;ktm_pipeline_gc_deadline=0;
 raw_spin_unlock_irqrestore(&ktm_pipeline_run_lock,flags);
 hrtimer_cancel(&ktm_pipeline_gc_timer);
 ktm_hmbird_boost_notify(0);
 for(i=0;i<KTM_PIPE_BINDERS;i++){
  struct ktm_pipeline_binder entry;
  raw_spin_lock_irqsave(&ktm_pipeline_run_lock,flags);
  entry=ktm_pipeline_binders[i];
  if(entry.task){memset(&ktm_pipeline_binders[i],0,sizeof(entry));ktm_pipeline_binder_count--;}
  raw_spin_unlock_irqrestore(&ktm_pipeline_run_lock,flags);
  /* No run-lock is held while taking pi/rq locks. */
  ktm_pipeline_binder_restore(&entry);
 }
}
static void ktm_pipeline_special_keys(struct task_struct *a,struct task_struct *b,unsigned gc)
{
 unsigned long flags;
 raw_spin_lock_irqsave(&ktm_pipeline_run_lock,flags);
 ktm_pipeline_primary=a;ktm_pipeline_second=b;ktm_pipeline_gc_opt=gc;
 raw_spin_unlock_irqrestore(&ktm_pipeline_run_lock,flags);
}
static void ktm_pipeline_special_features(unsigned gc)
{
 unsigned long flags;
 raw_spin_lock_irqsave(&ktm_pipeline_run_lock,flags);
 ktm_pipeline_gc_opt=gc;
 if(!gc){ktm_pipeline_gc_reset_pending=false;ktm_pipeline_gc_deadline=0;}
 raw_spin_unlock_irqrestore(&ktm_pipeline_run_lock,flags);
 if(!gc){hrtimer_cancel(&ktm_pipeline_gc_timer);ktm_hmbird_boost_notify(0);}
}
static bool ktm_pipeline_special_take_reset(void)
{
 unsigned long flags;bool pending;
 raw_spin_lock_irqsave(&ktm_pipeline_run_lock,flags);
 pending=ktm_pipeline_gc_reset_pending;ktm_pipeline_gc_reset_pending=false;
 raw_spin_unlock_irqrestore(&ktm_pipeline_run_lock,flags);
 return pending;
}
static enum hrtimer_restart ktm_pipeline_gc_timer_fn(struct hrtimer *timer)
{
 unsigned long flags;(void)timer;
 raw_spin_lock_irqsave(&ktm_pipeline_run_lock,flags);
 /* An old callback must not cancel a newly started 40ms generation. */
 if(ktm_pipeline_gc_deadline && ktime_get_ns()>=ktm_pipeline_gc_deadline){
  ktm_pipeline_gc_deadline=0;ktm_hmbird_boost_notify(0);
 }
 raw_spin_unlock_irqrestore(&ktm_pipeline_run_lock,flags);
 return HRTIMER_NORESTART;
}
static void ktm_pipeline_special_switch(struct task_struct *prev,struct task_struct *next)
{
 unsigned long flags;unsigned int i;struct task_struct *released=NULL;
 if(prev==next || ((!READ_ONCE(ktm_pipeline_gc_opt)||!READ_ONCE(ktm_pipeline_second)) && !READ_ONCE(ktm_pipeline_binder_count)))return;
 raw_spin_lock_irqsave(&ktm_pipeline_run_lock,flags);
 /* sched_switch owns next's rq; do not recursively take its rq lock. */
 if(ktm_pipeline_binder_count)for(i=0;i<KTM_PIPE_BINDERS;i++)if(ktm_pipeline_binders[i].task==next){
  struct ktm_pipeline_binder *entry=&ktm_pipeline_binders[i];
  struct hmbird_entity *entity=get_hmbird_ts(next);
  if(entity){
   if(entity->critical_affinity_cpu==entry->expected_cpu)entity->critical_affinity_cpu=entry->original_cpu;
   entity->top_task_prop=ktm_pipeline_binder_bits_restore(entity->top_task_prop,entry->original_bits);
  }
  released=entry->task;memset(entry,0,sizeof(*entry));ktm_pipeline_binder_count--;break;
 }
 if(hmbird_enabled() && ktm_oem_gc_match(ktm_pipeline_gc_opt,ktm_pipeline_second!=NULL,
    ktm_pipeline_second?task_tgid_nr(ktm_pipeline_second):0,task_tgid_nr(next),next->comm)){
  u64 now=ktime_get_ns();
  ktm_hmbird_boost_notify(1);ktm_pipeline_gc_events++;
  if(!ktm_pipeline_gc_deadline || now>=ktm_pipeline_gc_deadline){
   ktm_pipeline_gc_deadline=now+40000000ULL;
   hrtimer_start(&ktm_pipeline_gc_timer,ns_to_ktime(ktm_pipeline_gc_deadline),HRTIMER_MODE_ABS);
  }
  ktm_pipeline_gc_reset_pending=true;queue_work(system_highpri_wq,&ktm_pipeline_work);
 }
 raw_spin_unlock_irqrestore(&ktm_pipeline_run_lock,flags);
 if(released)put_task_struct(released);
}
static void ktm_pipeline_special_waking(void *unused,struct task_struct *p)
{
 unsigned long flags;int cpu;unsigned int i;struct hmbird_entity *entity;(void)unused;
 if(!READ_ONCE(ktm_pipeline_primary)||strncmp(p->comm,"binder",6))return;
 /* sched_waking is invoked while try_to_wake_up owns p->pi_lock. */
 raw_spin_lock_irqsave(&ktm_pipeline_run_lock,flags);
 if(!hmbird_enabled() || current!=ktm_pipeline_primary || p==current ||
    (p->flags&PF_EXITING)||p->exit_state || p->sched_class!=&hmbird_sched_class)goto out;
 cpu=task_cpu(current);entity=get_hmbird_ts(p);
 if(!entity || !cpu_active(cpu) || !cpumask_test_cpu(cpu,p->cpus_ptr))goto out;
 for(i=0;i<KTM_PIPE_BINDERS;i++)if(ktm_pipeline_binders[i].task==p)break;
 if(i==KTM_PIPE_BINDERS){
  for(i=0;i<KTM_PIPE_BINDERS;i++)if(!ktm_pipeline_binders[i].task)break;
  if(i==KTM_PIPE_BINDERS){ktm_pipeline_binder_overflow++;goto out;}
  get_task_struct(p);ktm_pipeline_binder_count++;
  ktm_pipeline_binders[i]=(struct ktm_pipeline_binder){.task=p,
   .original_cpu=entity->critical_affinity_cpu,.original_bits=entity->top_task_prop&KTM_PIPE_BINDER_BITS};
 }
 ktm_pipeline_binders[i].expected_cpu=cpu;
 entity->critical_affinity_cpu=cpu;entity->top_task_prop|=KTM_PIPE_BINDER_BITS;
out:
 raw_spin_unlock_irqrestore(&ktm_pipeline_run_lock,flags);
}
