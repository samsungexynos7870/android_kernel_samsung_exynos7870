/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Per-task and per-UID CPU frequency accounting, adapted from Android Common
 * cpufreq_times.c (Copyright (C) 2018 Google, Inc.).
 */

#include <linux/cpufreq.h>
#include <linux/cpufreq_times.h>
#include <linux/cred.h>
#include <linux/hashtable.h>
#include <linux/init.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/slab.h>

struct cpu_freqs {
	unsigned int first_cpu;
	unsigned int cpu_offset;
	unsigned int cpu_count;
	cpumask_t related_cpus;
	unsigned int offset;
	unsigned int count;
	unsigned int current_index;
	unsigned int *uid_freq_order;
	unsigned int table[];
};

/* Keep frequency tables and their offsets for the lifetime of the system. */
static struct cpu_freqs *cpu_freqs[NR_CPUS];
static unsigned int next_offset;
static unsigned int next_cpu_offset;
static DEFINE_SPINLOCK(time_in_state_lock);

enum uid_cpu_stat {
	UID_CPU_FREQ,
	UID_CPU_ACTIVE,
	UID_CPU_POLICY,
};

struct uid_cpu_times {
	struct hlist_node node;
	kuid_t uid;
	unsigned int freq_count;
	u64 *freq;
	u64 active[NR_CPUS];
	u64 policy[NR_CPUS];
};

struct uid_cpu_seq {
	enum uid_cpu_stat stat;
	/* The same policies must define both the header and every data row. */
	const struct cpu_freqs *policies[NR_CPUS];
};

static DEFINE_HASHTABLE(uid_cpu_table, 8);

static void account_uid_time(kuid_t uid, const struct cpu_freqs *freqs,
			     unsigned int task_cpu, u64 time)
{
	struct uid_cpu_times *entry;
	unsigned int active = 1, policy = 1;
	unsigned int cpu, state;
	u64 *times;

	hash_for_each_possible(uid_cpu_table, entry, node, __kuid_val(uid))
		if (uid_eq(entry->uid, uid))
			goto found;

	entry = kzalloc(sizeof(*entry), GFP_ATOMIC | __GFP_NOWARN);
	if (!entry)
		return;
	entry->uid = uid;
	hash_add(uid_cpu_table, &entry->node, __kuid_val(uid));

found:
	if (freqs->current_index < freqs->count) {
		if (entry->freq_count < next_offset) {
			times = krealloc(entry->freq, next_offset * sizeof(*times),
					 GFP_ATOMIC | __GFP_NOWARN);
			if (times) {
				memset(times + entry->freq_count, 0,
				       (next_offset - entry->freq_count) *
				       sizeof(*times));
				entry->freq = times;
				entry->freq_count = next_offset;
			}
		}
		state = freqs->offset + freqs->current_index;
		if (state < entry->freq_count)
			entry->freq[state] += time;
	}

	for_each_online_cpu(cpu) {
		if (cpu == task_cpu || idle_cpu(cpu))
			continue;
		active++;
		if (cpumask_test_cpu(cpu, &freqs->related_cpus))
			policy++;
	}
	entry->active[active - 1] += time;
	entry->policy[freqs->cpu_offset + policy - 1] += time;
}

void cpufreq_remove_uid_times(uid_t first, uid_t last)
{
	struct user_namespace *ns = current_user_ns();
	struct uid_cpu_times *entry;
	struct hlist_node *tmp;
	unsigned long flags;
	unsigned int bucket;

	for (bucket = 0; bucket < HASH_SIZE(uid_cpu_table); bucket++) {
		spin_lock_irqsave(&time_in_state_lock, flags);
		hlist_for_each_entry_safe(entry, tmp, &uid_cpu_table[bucket], node) {
			uid_t uid = from_kuid(ns, entry->uid);

			if (uid != (uid_t)-1 && uid >= first && uid <= last) {
				hash_del(&entry->node);
				kfree(entry->freq);
				kfree(entry);
			}
		}
		spin_unlock_irqrestore(&time_in_state_lock, flags);
	}
}

static void *uid_cpu_seq_start(struct seq_file *m, loff_t *pos)
{
	if (!*pos)
		return SEQ_START_TOKEN;
	if (*pos > HASH_SIZE(uid_cpu_table))
		return NULL;
	return &uid_cpu_table[*pos - 1];
}

static void *uid_cpu_seq_next(struct seq_file *m, void *v, loff_t *pos)
{
	++*pos;
	return uid_cpu_seq_start(m, pos);
}

static void uid_cpu_seq_stop(struct seq_file *m, void *v)
{
}

static void uid_cpu_show_header(struct seq_file *m)
{
	const struct uid_cpu_seq *seq = m->private;
	const struct cpu_freqs *freqs;
	unsigned int cpu, i;
	const char *separator = "";

	if (seq->stat == UID_CPU_ACTIVE) {
		seq_printf(m, "cpus: %u\n", num_possible_cpus());
		return;
	}

	if (seq->stat == UID_CPU_FREQ)
		seq_puts(m, "uid:");
	for_each_possible_cpu(cpu) {
		freqs = seq->policies[cpu];
		if (!freqs)
			continue;
		if (seq->stat == UID_CPU_POLICY) {
			seq_printf(m, "%spolicy%u: %u", separator, cpu,
				   freqs->cpu_count);
			separator = " ";
			continue;
		}
		for (i = 0; i < freqs->count; i++)
			seq_put_decimal_ull(m, ' ',
					    freqs->table[freqs->uid_freq_order[i]]);
	}
	seq_putc(m, '\n');
}

static void uid_cpu_show_row(struct seq_file *m, const struct uid_cpu_times *entry)
{
	const struct uid_cpu_seq *seq = m->private;
	const struct cpu_freqs *freqs;
	uid_t uid = from_kuid(seq_user_ns(m), entry->uid);
	unsigned int cpu, i;

	if (uid == (uid_t)-1)
		return;

	seq_printf(m, "%u:", uid);
	if (seq->stat == UID_CPU_ACTIVE) {
		for (i = 0; i < num_possible_cpus(); i++)
			seq_put_decimal_ull(m, ' ', cputime64_to_clock_t(entry->active[i]));
	} else {
		for_each_possible_cpu(cpu) {
			freqs = seq->policies[cpu];
			if (!freqs)
				continue;
			if (seq->stat == UID_CPU_POLICY) {
				for (i = 0; i < freqs->cpu_count; i++) {
					u64 time = entry->policy[freqs->cpu_offset + i];

					seq_put_decimal_ull(m, ' ', cputime64_to_clock_t(time));
				}
			} else {
				for (i = 0; i < freqs->count; i++) {
					unsigned int state = freqs->offset +
							     freqs->uid_freq_order[i];
					u64 time = state < entry->freq_count ?
						   entry->freq[state] : 0;

					seq_put_decimal_ull(m, ' ', cputime64_to_clock_t(time));
				}
			}
		}
	}
	seq_putc(m, '\n');
}

static int uid_cpu_seq_show(struct seq_file *m, void *v)
{
	const struct uid_cpu_times *entry;
	struct hlist_head *bucket = v;
	unsigned long flags;

	if (v == SEQ_START_TOKEN) {
		uid_cpu_show_header(m);
		return 0;
	}

	spin_lock_irqsave(&time_in_state_lock, flags);
	hlist_for_each_entry(entry, bucket, node)
		uid_cpu_show_row(m, entry);
	spin_unlock_irqrestore(&time_in_state_lock, flags);
	return 0;
}

static const struct seq_operations uid_cpu_seq_ops = {
	.start = uid_cpu_seq_start,
	.next = uid_cpu_seq_next,
	.stop = uid_cpu_seq_stop,
	.show = uid_cpu_seq_show,
};

static int uid_cpu_open(struct inode *inode, struct file *file)
{
	struct uid_cpu_seq *seq;
	const struct cpu_freqs *freqs;
	unsigned long flags;
	unsigned int cpu;

	seq = __seq_open_private(file, &uid_cpu_seq_ops, sizeof(*seq));
	if (!seq)
		return -ENOMEM;

	seq->stat = (unsigned long)PDE_DATA(inode);
	spin_lock_irqsave(&time_in_state_lock, flags);
	for_each_possible_cpu(cpu) {
		freqs = cpu_freqs[cpu];
		if (freqs && freqs->first_cpu == cpu)
			seq->policies[cpu] = freqs;
	}
	spin_unlock_irqrestore(&time_in_state_lock, flags);
	return 0;
}

static const struct file_operations uid_cpu_fops = {
	.open = uid_cpu_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = seq_release_private,
};

static int __init cpufreq_uid_times_init(void)
{
	proc_create_data("uid_time_in_state", 0444, NULL, &uid_cpu_fops,
			 (void *)UID_CPU_FREQ);
	proc_create_data("uid_concurrent_active_time", 0444, NULL, &uid_cpu_fops,
			 (void *)UID_CPU_ACTIVE);
	proc_create_data("uid_concurrent_policy_time", 0444, NULL, &uid_cpu_fops,
			 (void *)UID_CPU_POLICY);
	return 0;
}
early_initcall(cpufreq_uid_times_init);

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
	unsigned int count = 0, index = 0, i, j;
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

	freqs = kzalloc(sizeof(*freqs) + 2 * count * sizeof(freqs->table[0]),
			GFP_KERNEL);
	if (!freqs)
		return;

	cpumask_and(&freqs->related_cpus, policy->related_cpus,
		    cpu_possible_mask);
	freqs->first_cpu = cpumask_first(&freqs->related_cpus);
	freqs->cpu_count = cpumask_weight(&freqs->related_cpus);
	freqs->count = count;
	cpufreq_for_each_valid_entry(pos, policy->freq_table)
		freqs->table[index++] = pos->frequency;

	/* Android legacy readers expect ascending frequencies within a policy. */
	freqs->uid_freq_order = freqs->table + count;
	for (i = 0; i < count; i++) {
		for (j = i; j && freqs->table[freqs->uid_freq_order[j - 1]] >
				 freqs->table[i]; j--)
			freqs->uid_freq_order[j] = freqs->uid_freq_order[j - 1];
		freqs->uid_freq_order[j] = i;
	}

	spin_lock_irqsave(&time_in_state_lock, flags);
	/* Registered policies retain their slots across hotplug. */
	if (!cpumask_test_cpu(policy->cpu, &freqs->related_cpus))
		goto reject;
	for_each_cpu(cpu, &freqs->related_cpus)
		if (cpu_freqs[cpu])
			goto reject;
	set_frequency_index(freqs, policy->cur);
	freqs->offset = next_offset;
	freqs->cpu_offset = next_cpu_offset;
	next_cpu_offset += freqs->cpu_count;
	next_offset += count;
	for_each_cpu(cpu, &freqs->related_cpus)
		WRITE_ONCE(cpu_freqs[cpu], freqs);
	spin_unlock_irqrestore(&time_in_state_lock, flags);
	return;

reject:
	spin_unlock_irqrestore(&time_in_state_lock, flags);
	kfree(freqs);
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
	unsigned int state, cpu;
	u64 *times;

	if (!time || is_idle_task(p))
		return;

	spin_lock_irqsave(&time_in_state_lock, flags);
	cpu = task_cpu(p);
	freqs = cpu_freqs[cpu];
	if (!freqs)
		goto out;

	account_uid_time(task_uid(p), freqs, cpu, (__force u64)time);
	if (freqs->current_index >= freqs->count)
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
