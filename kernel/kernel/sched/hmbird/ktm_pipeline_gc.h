/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KTM_PIPELINE_GC_H
#define KTM_PIPELINE_GC_H
/* OGKI sched_switch_handler: same group as key slot #2, prefix exactly GC. */
static inline int ktm_oem_gc_match(unsigned enabled,unsigned key_present,
 unsigned key_tgid,unsigned next_tgid,const char *comm){
 return enabled && key_present && key_tgid==next_tgid && comm && comm[0]=='G' && comm[1]=='C';
}
#endif
