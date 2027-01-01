/* SPDX-License-Identifier: GPL-2.0-only */
/* Observation only. No frequency, priority, affinity or scheduler decisions. */
#ifndef KTM_GPU_SUBMIT_STATE_H
#define KTM_GPU_SUBMIT_STATE_H
#define KTM_GPU_SUBMIT_ROWS 32
typedef unsigned long long ktm_gpu_u64;
struct ktm_gpu_submit_row {
 unsigned tid;
 ktm_gpu_u64 birth, submits, last_ns;
};
struct ktm_gpu_submit_state {
 ktm_gpu_u64 token, expiry_ns, overflow;
 unsigned tgid, uid;
 struct ktm_gpu_submit_row row[KTM_GPU_SUBMIT_ROWS];
};
static inline void ktm_gpu_submit_clear(struct ktm_gpu_submit_state *s)
{
 unsigned i;
 s->token=s->expiry_ns=s->overflow=0;s->tgid=s->uid=0;
 for(i=0;i<KTM_GPU_SUBMIT_ROWS;i++)s->row[i]=(struct ktm_gpu_submit_row){0};
}
static inline int ktm_gpu_submit_observe(struct ktm_gpu_submit_state *s,
 ktm_gpu_u64 token,unsigned tgid,unsigned uid,unsigned ttl_ms,ktm_gpu_u64 now)
{
 ktm_gpu_u64 span=(ktm_gpu_u64)ttl_ms*1000000ULL;
 if(!token||!tgid||tgid>0x7fffffffU||!uid||ttl_ms<250||ttl_ms>2000||
    now>~0ULL-span)return -1;
 if(s->token&&now<s->expiry_ns&&
    (s->token!=token||s->tgid!=tgid||s->uid!=uid))return -1;
 if(!s->token||now>=s->expiry_ns)ktm_gpu_submit_clear(s);
 s->token=token;s->tgid=tgid;s->uid=uid;s->expiry_ns=now+span;return 0;
}
static inline int ktm_gpu_submit_release(struct ktm_gpu_submit_state *s,
 ktm_gpu_u64 token,ktm_gpu_u64 now)
{
 if(s->token&&now<s->expiry_ns&&s->token!=token)return -1;
 ktm_gpu_submit_clear(s);return 0;
}
static inline void ktm_gpu_submit_record(struct ktm_gpu_submit_state *s,
 unsigned tgid,unsigned uid,unsigned tid,ktm_gpu_u64 birth,ktm_gpu_u64 now)
{
 unsigned i,free_row=KTM_GPU_SUBMIT_ROWS;
 if(s->token&&now>=s->expiry_ns){ktm_gpu_submit_clear(s);return;}
 if(!s->token||tgid!=s->tgid||uid!=s->uid||!tid||!birth)return;
 for(i=0;i<KTM_GPU_SUBMIT_ROWS;i++){
  struct ktm_gpu_submit_row *r=&s->row[i];
  if(r->tid&&now>=r->last_ns&&now-r->last_ns>=1000000000ULL)
   *r=(struct ktm_gpu_submit_row){0};
  if(r->tid==tid&&r->birth!=birth)*r=(struct ktm_gpu_submit_row){0};
  if(r->tid==tid&&r->birth==birth){
   if(r->submits!=~0ULL)r->submits++;
   r->last_ns=now;return;
  }
  if(!r->tid&&free_row==KTM_GPU_SUBMIT_ROWS)free_row=i;
 }
 if(free_row==KTM_GPU_SUBMIT_ROWS){if(s->overflow!=~0ULL)s->overflow++;return;}
 s->row[free_row]=(struct ktm_gpu_submit_row){tid,birth,1,now};
}
#endif
