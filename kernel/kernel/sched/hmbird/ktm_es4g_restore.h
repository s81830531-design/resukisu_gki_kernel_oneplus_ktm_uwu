/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KTM_ES4G_RESTORE_H
#define KTM_ES4G_RESTORE_H
/* Task entity lifetime and assignment are serialized with both pi/rq locks.
 * Restoring only matching values preserves assignments made by other owners.
 */
static void ktm_es4g_restore_one(struct task_struct *p, int original, int expected)
{
	struct rq_flags rf;
	struct rq *rq;
	struct hmbird_entity *entity;
	if (!p)
		return;
	rq = task_rq_lock(p, &rf);
	entity = get_hmbird_ts(p);
	if (!(p->flags & PF_EXITING) && !p->exit_state && entity &&
	    entity->critical_affinity_cpu == expected)
		entity->critical_affinity_cpu = original;
	task_rq_unlock(rq, p, &rf);
}
#endif
