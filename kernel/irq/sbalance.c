// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2023-2024 Sultan Alsawaf <sultan@kerneltoast.com>.
 */

/**
 * DOC: SBalance description
 *
 * This is a simple IRQ balancer that polls every X number of milliseconds and
 * moves IRQs from the most interrupt-heavy CPU to the least interrupt-heavy
 * CPUs until the heaviest CPU is no longer the heaviest. IRQs are only moved
 * from one source CPU to any number of destination CPUs per balance run.
 * Balancing is skipped if the gap between the most interrupt-heavy CPU and the
 * least interrupt-heavy CPU is below the configured threshold of interrupts.
 *
 * The heaviest IRQs are targeted for migration in order to reduce the number of
 * IRQs to migrate. If moving an IRQ would reduce overall balance, then it won't
 * be migrated.
 *
 * The most interrupt-heavy CPU is calculated by scaling the number of new
 * interrupts on that CPU to the CPU's current capacity. This way, interrupt
 * heaviness takes into account factors such as thermal pressure and time spent
 * processing interrupts rather than just the sheer number of them. This also
 * makes SBalance aware of CPU asymmetry, where different CPUs can have
 * different performance capacities and be proportionally balanced.
 */

#define pr_fmt(fmt) "sbalance: " fmt

#include <linux/freezer.h>
#include <linux/irq.h>
#include <linux/list_sort.h>
#include <linux/moduleparam.h>
#include "../sched/sched.h"
#include "internals.h"

/* Perform IRQ balancing every POLL_MS milliseconds */
#define POLL_MS CONFIG_IRQ_SBALANCE_POLL_MSEC

/*
 * There needs to be a difference of at least this many new interrupts between
 * the heaviest and least-heavy CPUs during the last polling window in order for
 * balancing to occur. This is to avoid balancing when the system is quiet.
 *
 * This threshold is compared to the _scaled_ interrupt counts per CPU; i.e.,
 * the number of interrupts scaled to the CPU's capacity.
 */
#define IRQ_SCALED_THRESH CONFIG_IRQ_SBALANCE_THRESH

struct bal_irq {
	struct list_head node;
	struct list_head move_node;
	struct rcu_head rcu;
	struct irq_desc *desc;
	unsigned int delta_nr;
	unsigned int old_nr;
	int prev_cpu;
	int moved_cpu;	/* CPU we last pinned this IRQ to, -1 if none */
};

struct bal_domain {
	struct list_head movable_irqs;
	unsigned long old_total;
	unsigned int intrs;
	int cpu;
};

static LIST_HEAD(bal_irq_list);
static DEFINE_SPINLOCK(bal_irq_lock);
static DEFINE_PER_CPU(struct bal_domain, balance_data);
static DEFINE_PER_CPU(unsigned long, cpu_cap);
static cpumask_t cpu_exclude_mask __read_mostly;

/*
 * Runtime knobs, /sys/module/sbalance/parameters/ (or sbalance.<name>= on the
 * kernel command line). Defaults come from the Kconfig values.
 *   enabled  0/1: 0 stops moving IRQs (they stay where they were last put);
 *            counters keep running, so re-enabling starts from fresh data.
 *   poll_ms  balancing interval, clamped to >= 100 ms (applies next wakeup).
 *   thresh   minimum scaled interrupt gap between heaviest and lightest CPU.
 *   exclude  cpulist that never receives IRQs, e.g. "6-7" ("" = none). Active
 *            IRQs already on a newly excluded CPU are moved off it.
 *   ignore   IRQs never moved, by name or number, comma separated, e.g.
 *            "msm_drm,kgsl-3d0" ("" = none).
 * Turning enabled (or an IRQ's ignore entry) off hands every IRQ we pinned,
 * and nobody re-pinned since, back to the default affinity, so another
 * balancer such as msm_irqbalance starts from a clean state.
 */
static bool enabled = IS_ENABLED(CONFIG_IRQ_SBALANCE_BOOT_ENABLED);
module_param(enabled, bool, 0644);
static unsigned int poll_ms = POLL_MS;
module_param(poll_ms, uint, 0644);
static unsigned int thresh = IRQ_SCALED_THRESH;
module_param(thresh, uint, 0644);

static DEFINE_SPINLOCK(param_lock);
static bool exclude_set;

static int exclude_param_set(const char *val, const struct kernel_param *kp)
{
	cpumask_t mask;
	char buf[64];
	int ret;

	/* Strip the trailing newline that `echo` leaves */
	strlcpy(buf, val, sizeof(buf));
	strim(buf);
	ret = cpulist_parse(buf, &mask);
	if (ret)
		return ret;

	spin_lock(&param_lock);
	cpumask_copy(&cpu_exclude_mask, &mask);
	exclude_set = true;
	spin_unlock(&param_lock);
	return 0;
}

static int exclude_param_get(char *buffer, const struct kernel_param *kp)
{
	int ret;

	spin_lock(&param_lock);
	ret = scnprintf(buffer, PAGE_SIZE, "%*pbl\n",
			cpumask_pr_args(&cpu_exclude_mask));
	spin_unlock(&param_lock);
	return ret;
}

static const struct kernel_param_ops exclude_param_ops = {
	.set = exclude_param_set,
	.get = exclude_param_get,
};
module_param_cb(exclude, &exclude_param_ops, NULL, 0644);

#define IGNORE_LEN 256
static char ignore_list[IGNORE_LEN] = CONFIG_SBALANCE_IGNORE_IRQS;

static int ignore_param_set(const char *val, const struct kernel_param *kp)
{
	char buf[IGNORE_LEN];

	if (strlen(val) >= IGNORE_LEN)
		return -ENOSPC;

	strlcpy(buf, val, sizeof(buf));
	spin_lock(&param_lock);
	strlcpy(ignore_list, strim(buf), sizeof(ignore_list));
	spin_unlock(&param_lock);
	return 0;
}

static int ignore_param_get(char *buffer, const struct kernel_param *kp)
{
	int ret;

	spin_lock(&param_lock);
	ret = scnprintf(buffer, PAGE_SIZE, "%s\n", ignore_list);
	spin_unlock(&param_lock);
	return ret;
}

static const struct kernel_param_ops ignore_param_ops = {
	.set = ignore_param_set,
	.get = ignore_param_get,
};
module_param_cb(ignore, &ignore_param_ops, NULL, 0644);

/* Is this IRQ in the comma/space separated list of IRQ names or numbers? */
static bool irq_ignored(struct irq_desc *desc, const char *list)
{
	unsigned int irq = irq_desc_get_irq(desc), n;
	const char *p = list;
	char tok[32];
	size_t len;
	bool hit = false;

	while (!hit) {
		p += strspn(p, ", ");
		len = strcspn(p, ", ");
		if (!len)
			break;
		if (len < sizeof(tok)) {
			memcpy(tok, p, len);
			tok[len] = '\0';
			if (!kstrtouint(tok, 10, &n)) {
				hit = n == irq;
			} else {
				raw_spin_lock_irq(&desc->lock);
				hit = desc->action && desc->action->name &&
				      !strcmp(desc->action->name, tok);
				raw_spin_unlock_irq(&desc->lock);
			}
		}
		p += len;
	}
	return hit;
}

void sbalance_desc_add(struct irq_desc *desc)
{
	struct bal_irq *bi;

	bi = kmalloc(sizeof(*bi), GFP_KERNEL);
	if (WARN_ON(!bi))
		return;

	*bi = (typeof(*bi)){ .desc = desc, .moved_cpu = -1 };
	spin_lock(&bal_irq_lock);
	list_add_tail_rcu(&bi->node, &bal_irq_list);
	spin_unlock(&bal_irq_lock);
}

void sbalance_desc_del(struct irq_desc *desc)
{
	struct bal_irq *bi;

	spin_lock(&bal_irq_lock);
	list_for_each_entry(bi, &bal_irq_list, node) {
		if (bi->desc == desc) {
			list_del_rcu(&bi->node);
			kfree_rcu(bi, rcu);
			break;
		}
	}
	spin_unlock(&bal_irq_lock);
}

static int bal_irq_move_node_cmp(void *priv, struct list_head *lhs_p, struct list_head *rhs_p)
{
	const struct bal_irq *lhs = list_entry(lhs_p, typeof(*lhs), move_node);
	const struct bal_irq *rhs = list_entry(rhs_p, typeof(*rhs), move_node);

	return rhs->delta_nr - lhs->delta_nr;
}

/* Returns false if this IRQ should be totally ignored for this balancing run */
static bool update_irq_data(struct bal_irq *bi, int *cpu)
{
	struct irq_desc *desc = bi->desc;
	unsigned int nr;

	/*
	 * Get the CPU which currently has this IRQ affined. Due to hardware and
	 * irqchip driver quirks, a previously set affinity may not match the
	 * actual affinity of the IRQ. Therefore, we check the last CPU that the
	 * IRQ fired upon in order to determine its actual affinity.
	 */
	*cpu = READ_ONCE(desc->last_cpu);
	if (*cpu >= nr_cpu_ids)
		return false;

	/*
	 * Calculate the number of new interrupts from this IRQ. It is assumed
	 * that the IRQ has been running on the same CPU since the last
	 * balancing run. This might not hold true if the IRQ was moved by
	 * someone else since the last balancing run, or if the CPU this IRQ was
	 * previously running on has since gone offline.
	 */
	nr = *per_cpu_ptr(desc->kstat_irqs, *cpu);
	if (nr <= bi->old_nr) {
		bi->old_nr = nr;
		return false;
	}

	/* Calculate the number of new interrupts on this CPU from this IRQ */
	bi->delta_nr = nr - bi->old_nr;
	bi->old_nr = nr;
	return true;
}

static int move_irq_to_cpu(struct bal_irq *bi, int cpu)
{
	struct irq_desc *desc = bi->desc;
	int prev_cpu, ret;

	/* Set the affinity if it wasn't changed since we looked at it */
	raw_spin_lock_irq(&desc->lock);
	prev_cpu = cpumask_first(desc->irq_common_data.affinity);
	if (prev_cpu == bi->prev_cpu) {
		ret = irq_set_affinity_locked(&desc->irq_data, cpumask_of(cpu),
					      false);
	} else {
		bi->prev_cpu = prev_cpu;
		ret = -EINVAL;
	}
	raw_spin_unlock_irq(&desc->lock);

	if (!ret) {
		/* Update the old interrupt count using the new CPU */
		bi->old_nr = *per_cpu_ptr(desc->kstat_irqs, cpu);
		bi->moved_cpu = cpu;
		pr_debug("Moved IRQ%d (CPU%d -> CPU%d)\n",
			 irq_desc_get_irq(desc), prev_cpu, cpu);
	}
	return ret;
}

/* Hand an IRQ we pinned back to the default affinity, unless it was re-pinned */
static void restore_irq(struct bal_irq *bi)
{
	struct irq_desc *desc = bi->desc;

	raw_spin_lock_irq(&desc->lock);
	if (cpumask_equal(desc->irq_common_data.affinity,
			  cpumask_of(bi->moved_cpu)))
		irq_set_affinity_locked(&desc->irq_data, irq_default_affinity,
					false);
	raw_spin_unlock_irq(&desc->lock);
	bi->moved_cpu = -1;
}

static unsigned int scale_intrs(unsigned int intrs, int cpu)
{
	/* Scale the number of interrupts to this CPU's current capacity */
	return intrs * SCHED_CAPACITY_SCALE / per_cpu(cpu_cap, cpu);
}

/* Returns true if IRQ balancing should stop */
static bool find_min_bd(const cpumask_t *mask, const cpumask_t *excl,
			unsigned int max_intrs,
			struct bal_domain **min_bd)
{
	unsigned int intrs, min_intrs = UINT_MAX;
	struct bal_domain *bd;
	int cpu;

	for_each_cpu(cpu, mask) {
		bd = per_cpu_ptr(&balance_data, cpu);
		intrs = scale_intrs(bd->intrs, bd->cpu);

		/* Terminate when the formerly-max CPU isn't the max anymore */
		if (intrs > max_intrs)
			return true;

		/* Don't consider moving IRQs to this CPU if it's excluded */
		if (cpumask_test_cpu(cpu, excl))
			continue;

		/* Find the CPU with the lowest relative number of interrupts */
		if (intrs < min_intrs) {
			min_intrs = intrs;
			*min_bd = bd;
		}
	}

	/* No CPUs available to move IRQs onto */
	if (min_intrs == UINT_MAX)
		return true;

	/* Don't balance if IRQs are already balanced evenly enough */
	return max_intrs - min_intrs < READ_ONCE(thresh);
}

/* The least interrupt-heavy CPU in mask that isn't excluded, or NULL */
static struct bal_domain *least_bd(const cpumask_t *mask, const cpumask_t *excl)
{
	struct bal_domain *bd, *min_bd = NULL;
	unsigned int intrs, min_intrs = UINT_MAX;
	int cpu;

	for_each_cpu(cpu, mask) {
		if (cpumask_test_cpu(cpu, excl))
			continue;
		bd = per_cpu_ptr(&balance_data, cpu);
		intrs = scale_intrs(bd->intrs, bd->cpu);
		if (intrs < min_intrs) {
			min_intrs = intrs;
			min_bd = bd;
		}
	}
	return min_bd;
}

static void balance_irqs(bool on)
{
	static cpumask_t cpus, excl;
	static char ign[IGNORE_LEN];
	struct bal_irq *tmp;
	bool ignored;
	struct bal_domain *bd, *max_bd, *min_bd;
	unsigned int intrs, max_intrs;
	bool moved_irq = false;
	struct bal_irq *bi;
	int cpu;

	cpus_read_lock();
	rcu_read_lock();

	spin_lock(&param_lock);
	cpumask_copy(&excl, &cpu_exclude_mask);
	strlcpy(ign, ignore_list, sizeof(ign));
	spin_unlock(&param_lock);

	/* Find the available CPUs for balancing, if there are any */
	cpumask_copy(&cpus, cpu_active_mask);
	if (unlikely(cpumask_weight(&cpus) <= 1))
		goto unlock;

	for_each_cpu(cpu, &cpus) {
		/*
		 * Get the current capacity for each CPU. This is adjusted for
		 * time spent processing IRQs, RT-task time, and thermal
		 * pressure. We don't exclude time spent processing IRQs when
		 * balancing because balancing is only done using interrupt
		 * counts rather than time spent in interrupts. That way, time
		 * spent processing each interrupt is considered when balancing.
		 */
		per_cpu(cpu_cap, cpu) = cpu_rq(cpu)->cpu_capacity;

		/* Get the number of new interrupts on this CPU */
		bd = per_cpu_ptr(&balance_data, cpu);
		bd->intrs = kstat_cpu_irqs_sum(cpu) - bd->old_total;
		bd->old_total += bd->intrs;
	}

	list_for_each_entry_rcu(bi, &bal_irq_list, node) {
		/* Consider this IRQ for balancing if it's movable */
		if (!__irq_can_set_affinity(bi->desc))
			continue;

		ignored = ign[0] && irq_ignored(bi->desc, ign);

		/* Hand back what we pinned when disabled or now ignored */
		if ((!on || ignored) && bi->moved_cpu >= 0)
			restore_irq(bi);

		if (!update_irq_data(bi, &cpu) || ignored)
			continue;

		/* Ignore for this run if the IRQ isn't on the expected CPU */
		if (cpu != bi->prev_cpu) {
			bi->prev_cpu = cpu;
			continue;
		}

		/* Add this IRQ to its CPU's list of movable IRQs */
		bd = per_cpu_ptr(&balance_data, cpu);
		list_add_tail(&bi->move_node, &bd->movable_irqs);
	}

	/* Disabled: counters are now current, but don't move anything */
	if (!on)
		goto unlock;

	/* Move active IRQs off excluded CPUs (e.g. after exclude changed) */
	for_each_cpu_and(cpu, &cpus, &excl) {
		bd = per_cpu_ptr(&balance_data, cpu);
		list_for_each_entry_safe(bi, tmp, &bd->movable_irqs, move_node) {
			min_bd = least_bd(&cpus, &excl);
			if (!min_bd)
				break;
			if (move_irq_to_cpu(bi, min_bd->cpu))
				continue;
			list_del_init(&bi->move_node);
			min_bd->intrs += bi->delta_nr;
			bd->intrs -= min(bi->delta_nr, bd->intrs);
		}
	}

	/* Find the most interrupt-heavy CPU with movable IRQs */
	while (1) {
		max_intrs = 0;
		for_each_cpu(cpu, &cpus) {
			bd = per_cpu_ptr(&balance_data, cpu);
			intrs = scale_intrs(bd->intrs, bd->cpu);
			if (intrs > max_intrs) {
				max_intrs = intrs;
				max_bd = bd;
			}
		}

		/* No balancing to do if there aren't any movable IRQs */
		if (unlikely(!max_intrs))
			goto unlock;

		/* Ensure the heaviest CPU has IRQs which can be moved away */
		if (!list_empty(&max_bd->movable_irqs))
			break;

try_next_heaviest:
		/*
		 * If the heaviest CPU has no movable IRQs then it can neither
		 * receive IRQs nor give IRQs. Exclude it from balancing so the
		 * remaining CPUs can be balanced, if there are any.
		 */
		if (cpumask_weight(&cpus) == 2)
			goto unlock;

		__cpumask_clear_cpu(max_bd->cpu, &cpus);
	}

	/* Find the CPU with the lowest relative interrupt count */
	if (find_min_bd(&cpus, &excl, max_intrs, &min_bd))
		goto unlock;

	/* Sort movable IRQs in descending order of number of new interrupts */
	list_sort(NULL, &max_bd->movable_irqs, bal_irq_move_node_cmp);

	/* Push IRQs away from the heaviest CPU to the least-heavy CPUs */
	list_for_each_entry(bi, &max_bd->movable_irqs, move_node) {
		/* Skip this IRQ if it would just overload the target CPU */
		intrs = scale_intrs(min_bd->intrs + bi->delta_nr, min_bd->cpu);
		if (intrs >= max_intrs)
			continue;

		/* Try to migrate this IRQ, or skip it if migration fails */
		if (move_irq_to_cpu(bi, min_bd->cpu))
			continue;

		/* Keep track of whether or not any IRQs are moved */
		moved_irq = true;

		/*
		 * Update the counts and recalculate the max scaled count. The
		 * balance domain's delta interrupt count could be lower than
		 * the sum of new interrupts counted for each IRQ, since they're
		 * measured using different counters.
		 */
		min_bd->intrs += bi->delta_nr;
		max_bd->intrs -= min(bi->delta_nr, max_bd->intrs);
		max_intrs = scale_intrs(max_bd->intrs, max_bd->cpu);

		/* Recheck for the least-heavy CPU since it may have changed */
		if (find_min_bd(&cpus, &excl, max_intrs, &min_bd))
			break;
	}

	/*
	 * If the heaviest CPU has movable IRQs which can't actually be moved,
	 * then ignore it and try balancing the next heaviest CPU.
	 */
	if (!moved_irq)
		goto try_next_heaviest;
unlock:
	rcu_read_unlock();
	cpus_read_unlock();

	/* Reset each balance domain for the next run */
	for_each_possible_cpu(cpu) {
		bd = per_cpu_ptr(&balance_data, cpu);
		INIT_LIST_HEAD(&bd->movable_irqs);
		bd->intrs = 0;
	}
}

struct process_timer {
	struct timer_list timer;
	struct task_struct *task;
};

static void process_timeout(struct timer_list *t)
{
	struct process_timer *timeout = from_timer(timeout, t, timer);

	wake_up_process(timeout->task);
}

static void sbalance_wait(long poll_jiffies)
{
	struct process_timer timer;

	/*
	 * Open code freezable_schedule_timeout_interruptible() in order to
	 * make the timer deferrable, so that it doesn't kick CPUs out of idle.
	 */
	freezer_do_not_count();
	__set_current_state(TASK_IDLE);
	timer.task = current;
	timer_setup_on_stack(&timer.timer, process_timeout, TIMER_DEFERRABLE);
	timer.timer.expires = jiffies + poll_jiffies;
	add_timer(&timer.timer);
	schedule();
	del_singleshot_timer_sync(&timer.timer);
	destroy_timer_on_stack(&timer.timer);
	freezer_count();
}

static int __noreturn sbalance_thread(void *data)
{
	struct bal_domain *bd;
	int cpu;

	/* Parse the Kconfig list of CPUs to exclude, unless the cmdline set it */
	spin_lock(&param_lock);
	if (!exclude_set &&
	    cpulist_parse(CONFIG_SBALANCE_EXCLUDE_CPUS, &cpu_exclude_mask))
		cpu_exclude_mask = CPU_MASK_NONE;
	spin_unlock(&param_lock);

	/* Initialize the data used for balancing */
	for_each_possible_cpu(cpu) {
		bd = per_cpu_ptr(&balance_data, cpu);
		INIT_LIST_HEAD(&bd->movable_irqs);
		bd->cpu = cpu;
	}

	set_freezable();
	while (1) {
		sbalance_wait(msecs_to_jiffies(max(READ_ONCE(poll_ms), 100U)));
		balance_irqs(READ_ONCE(enabled));
	}
}

static int __init sbalance_init(void)
{
	BUG_ON(IS_ERR(kthread_run(sbalance_thread, NULL, "sbalanced")));
	return 0;
}
late_initcall(sbalance_init);
