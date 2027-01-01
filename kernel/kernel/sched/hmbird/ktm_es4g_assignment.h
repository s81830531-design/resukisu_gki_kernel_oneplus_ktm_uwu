/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KTM_ES4G_ASSIGNMENT_H
#define KTM_ES4G_ASSIGNMENT_H
#define KTM_ES4G_SLOTS 8
/* Stable priority-prefix ranking recovered from OGKI update_key_thread_cpu.
 * priority=0 is an empty slot; -1 in the CPU map is an unassigned rank.
 * -99 denotes an empty output slot and must not be written into a task.
 */
static inline int ktm_es4g_assignment(const int priority[8], const int cpu[8],
				     int assigned[8])
{
	int next[9] = {0}, result[8], i, sum = 0;
	if (!priority || !cpu || !assigned)
		return -1;
	for (i = 0; i < 8; i++) {
		if (priority[i] < 0 || priority[i] > 8 || cpu[i] < -1 || cpu[i] > 7)
			return -1;
		if (priority[i])
			next[priority[i]]++;
	}
	for (i = 1; i <= 8; i++) {
		int count = next[i];
		next[i] = sum;
		sum += count;
	}
	for (i = 0; i < 8; i++)
		result[i] = priority[i] ? cpu[next[priority[i]]++] : -99;
	for (i = 0; i < 8; i++)
		assigned[i] = result[i];
	return 0;
}
#endif
