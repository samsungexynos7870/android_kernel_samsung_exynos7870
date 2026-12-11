/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Per-task CPU frequency accounting, adapted from Android Common
 * cpufreq_times.c (Copyright (C) 2018 Google, Inc.).
 */

#include <linux/cpufreq.h>
#include <linux/cpufreq_times.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/slab.h>

struct cpu_freqs {
	unsigned int first_cpu;
	unsigned int offset;
	unsigned int count;
	unsigned int current_index;
	unsigned int table[];
};

/* Keep frequency tables and their offsets for the lifetime of the system. */
static struct cpu_freqs *cpu_freqs[NR_CPUS];
static unsigned int next_offset;
static DEFINE_SPINLOCK(time_in_state_lock);

void cpufreq_task_times_init(struct task_struct *p)
{
	p->time_in_state = NULL;
	p->time_in_state_count = 0;
}

void cpufreq_task_times_free(struct task_struct *p)
{
	kfree(p->time_in_state);
}

static void set_frequency_index(struct cpu_freqs *freqs, unsigned int freq)
{
	unsigned int index;

	for (index = 0; index < freqs->count; index++)
		if (freqs->table[index] == freq)
			break;
	freqs->current_index = index;
}

void cpufreq_times_create_policy(struct cpufreq_policy *policy)
{
	struct cpufreq_frequency_table *pos;
	struct cpu_freqs *freqs;
	unsigned int count = 0, index = 0;
	unsigned long flags;
	int cpu;

	/* A returning cluster keeps its original offsets and counters. */
	if (READ_ONCE(cpu_freqs[policy->cpu])) {
		cpufreq_times_record_transition(policy, policy->cur);
		return;
	}
	if (!policy->freq_table)
		return;

	cpufreq_for_each_valid_entry(pos, policy->freq_table)
		count++;
	if (!count)
		return;

	freqs = kzalloc(sizeof(*freqs) + count * sizeof(freqs->table[0]),
			GFP_KERNEL);
	if (!freqs)
		return;

	freqs->first_cpu = cpumask_first(policy->related_cpus);
	freqs->count = count;
	cpufreq_for_each_valid_entry(pos, policy->freq_table)
		freqs->table[index++] = pos->frequency;

	spin_lock_irqsave(&time_in_state_lock, flags);
	if (cpu_freqs[policy->cpu]) {
		spin_unlock_irqrestore(&time_in_state_lock, flags);
		kfree(freqs);
		return;
	}
	set_frequency_index(freqs, policy->cur);
	freqs->offset = next_offset;
	next_offset += count;
	for_each_cpu(cpu, policy->related_cpus)
		WRITE_ONCE(cpu_freqs[cpu], freqs);
	spin_unlock_irqrestore(&time_in_state_lock, flags);
}

void cpufreq_times_record_transition(struct cpufreq_policy *policy,
				     unsigned int freq)
{
	struct cpu_freqs *freqs;
	unsigned long flags;

	spin_lock_irqsave(&time_in_state_lock, flags);
	freqs = cpu_freqs[policy->cpu];
	if (freqs)
		set_frequency_index(freqs, freq);
	spin_unlock_irqrestore(&time_in_state_lock, flags);
}

void cpufreq_acct_update_time(struct task_struct *p, cputime_t time)
{
	struct cpu_freqs *freqs;
	unsigned long flags;
	unsigned int state;
	u64 *times;

	if (!time || is_idle_task(p))
		return;

	spin_lock_irqsave(&time_in_state_lock, flags);
	freqs = cpu_freqs[task_cpu(p)];
	if (!freqs || freqs->current_index >= freqs->count)
		goto out;

	state = freqs->offset + freqs->current_index;
	if (state >= p->time_in_state_count) {
		times = krealloc(p->time_in_state, next_offset * sizeof(*times),
				 GFP_ATOMIC | __GFP_NOWARN);
		if (!times)
			goto out;
		memset(times + p->time_in_state_count, 0,
		       (next_offset - p->time_in_state_count) * sizeof(*times));
		p->time_in_state = times;
		p->time_in_state_count = next_offset;
	}
	p->time_in_state[state] += (__force u64)time;
out:
	spin_unlock_irqrestore(&time_in_state_lock, flags);
}

int proc_time_in_state_show(struct seq_file *m, struct pid_namespace *ns,
			    struct pid *pid, struct task_struct *p)
{
	const struct cpu_freqs *freqs;
	unsigned long flags;
	unsigned int cpu, i;

	spin_lock_irqsave(&time_in_state_lock, flags);
	for_each_possible_cpu(cpu) {
		freqs = cpu_freqs[cpu];
		if (!freqs || cpu != freqs->first_cpu)
			continue;

		seq_printf(m, "cpu%u\n", cpu);
		for (i = 0; i < freqs->count; i++) {
			unsigned int state = freqs->offset + i;
			u64 time = state < p->time_in_state_count ?
				p->time_in_state[state] : 0;

			seq_printf(m, "%u %llu\n", freqs->table[i],
				   (unsigned long long)cputime64_to_clock_t(time));
		}
	}
	spin_unlock_irqrestore(&time_in_state_lock, flags);
	return 0;
}
