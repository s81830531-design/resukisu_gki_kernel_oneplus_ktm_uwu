/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KTM_PIPELINE_DELAY_H
#define KTM_PIPELINE_DELAY_H
/* Original notify_pipeline_swap: compare the last key-task run interval,
 * clipped to frame receipt time; this is not accumulated runtime. */
static inline int ktm_pipeline_delay_ready(unsigned long long now,
 unsigned long long frame, unsigned long long *start, unsigned long long end)
{
 unsigned long long begin=*start;
 if (end < begin)
  end=now;
 if (frame > begin)
  begin=frame;
 *start=begin;
 return end >= begin && end-begin >= 1000001ULL;
}
#endif
