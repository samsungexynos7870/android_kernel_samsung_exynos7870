/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_CPUFREQ_TIMES_H
#define _LINUX_CPUFREQ_TIMES_H

#include <linux/types.h>
#include <asm/cputime.h>

struct cpufreq_policy;
struct pid;
struct pid_namespace;
struct seq_file;
struct task_struct;

#ifdef CONFIG_CPU_FREQ_TIMES
void cpufreq_task_times_init(struct task_struct *p);
void cpufreq_task_times_free(struct task_struct *p);
void cpufreq_remove_uid_times(uid_t first, uid_t last);
void cpufreq_acct_update_time(struct task_struct *p, cputime_t time);
void cpufreq_times_create_policy(struct cpufreq_policy *policy);
void cpufreq_times_record_transition(struct cpufreq_policy *policy,
				     unsigned int freq);
int proc_time_in_state_show(struct seq_file *m, struct pid_namespace *ns,
			    struct pid *pid, struct task_struct *p);
#else
static inline void cpufreq_task_times_init(struct task_struct *p) {}
static inline void cpufreq_task_times_free(struct task_struct *p) {}
static inline void cpufreq_remove_uid_times(uid_t first, uid_t last) {}
static inline void cpufreq_acct_update_time(struct task_struct *p,
					    cputime_t time) {}
static inline void cpufreq_times_create_policy(struct cpufreq_policy *policy) {}
static inline void cpufreq_times_record_transition(struct cpufreq_policy *policy,
						   unsigned int freq) {}
#endif
#endif
