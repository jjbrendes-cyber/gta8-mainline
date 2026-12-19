#!/bin/bash
# Mainline tree: add gta8-irqtop = name an interrupt storm (test 77: CPU0 hammered by irqs after the DRM
# modeset, init never ran, nothing logged). From arch_initcall it queues a delayed work ON CPU1 (CPU0 may be
# the stormed one) that every gta8_irqtop.period seconds (default 5, first run at 5 s) prints the top 5 irqs
# by count delta since the previous sample, for gta8_irqtop.runs samples (default 6 = 30 s; 0 = off):
#   gta8-irqtop: #1 irq 17 hwirq 59 chip GICv3 name DPU count 123456 (+120000/5s)
# plus CPU0 per-softirq counts (+delta), CPU0's next hard/soft hrtimer callback, CPU0's current task, and,
# while init has not started: pid 1's stack once + an all-CPU backtrace once. gta8_irqtop.panic_secs=N panics
# if init hasn't started by N s (add panic=1 so the failsafe restart handler resets right away).
# Idempotent. Undo: cd ~/code/mainline && sed -i '/gta8-irqtop/d' drivers/misc/Makefile && rm drivers/misc/gta8-irqtop.c
set -e
ML=${ML:-$HOME/code/mainline}
cd "$ML"
cat > drivers/misc/gta8-irqtop.c <<'C'
// SPDX-License-Identifier: GPL-2.0
/* Galaxy Tab A8 mainline bring-up: periodic "top 5 irqs" log to name interrupt storms. */
#include <linux/cpumask.h>
#include <linux/hrtimer.h>
#include <linux/hrtimer_bases.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/nmi.h>
#include <linux/panic.h>
#include <linux/sched.h>
#include <linux/sched/debug.h>
#include <linux/sched/task.h>
#include <linux/sched/signal.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/irqnr.h>
#include <linux/kernel_stat.h>
#include <linux/moduleparam.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "gta8_irqtop."
static unsigned int runs = 6, period = 5, panic_secs;
module_param(runs, uint, 0444);
module_param(period, uint, 0444);
/* >0: if init has not started by then, panic (with panic=N the failsafe restart handler resets) */
module_param(panic_secs, uint, 0444);

/* kernel/time/tick-internal.h (not in include/); read-only, lockless: debug only */
DECLARE_PER_CPU(struct hrtimer_cpu_base, hrtimer_bases);
static unsigned int sprev[NR_SOFTIRQS];
static unsigned int nirq;	/* set at init (tentative definition, see below) */
static bool dumped;

/* CPU0 softirq counts (delta per sample) + CPU0's next hrtimers + boot progress */
static void irqtop_cpu0(void)
{
	struct hrtimer_cpu_base *cb = per_cpu_ptr(&hrtimer_bases, 0);
	struct hrtimer *ht, *st;
	char buf[256];
	int i, len = 0;
	s64 now = ktime_get_ns();

	for (i = 0; i < NR_SOFTIRQS; i++) {
		unsigned int c = kstat_softirqs_cpu(i, 0);

		len += scnprintf(buf + len, sizeof(buf) - len, " %s:%u(+%u)",
				 softirq_to_name[i], c, c - sprev[i]);
		sprev[i] = c;
	}
	pr_warn("gta8-irqtop: cpu0 softirq%s\n", buf);

	/* per-CPU local timer irqs: a CPU whose count stops while it has timers queued = lost wakeups */
	for (i = 0; i < nirq; i++) {
		struct irq_desc *desc = irq_to_desc(i);
		int cpu;

		if (!desc || !desc->action || !desc->action->name ||
		    strcmp(desc->action->name, "arch_timer"))
			continue;
		len = 0;
		for_each_online_cpu(cpu)
			len += scnprintf(buf + len, sizeof(buf) - len, " cpu%d:%u", cpu,
					 kstat_irqs_cpu(i, cpu));
		pr_warn("gta8-irqtop: arch_timer irq %d per cpu%s\n", i, buf);
	}

	/* per CPU: idle?, current task, IPIs received, local timer irqs */
	{
		int cpu;

		for_each_online_cpu(cpu) {
			unsigned int ipi = 0, tmr = 0;
			struct task_struct *c = cpu_curr_snapshot(cpu);

			for (i = 0; i < nirq; i++) {
				struct irq_desc *desc = irq_to_desc(i);

				if (!desc || !desc->action || !desc->action->name)
					continue;
				if (!strcmp(desc->action->name, "IPI"))
					ipi += kstat_irqs_cpu(i, cpu);
				else if (!strcmp(desc->action->name, "arch_timer"))
					tmr += kstat_irqs_cpu(i, cpu);
			}
			pr_warn("gta8-irqtop: cpu%d idle %d curr %s/%d ipi %u timer %u\n", cpu,
				idle_cpu(cpu), c->comm, task_pid_nr(c), ipi, tmr);
		}
	}
	/* cpuhp/N and ksoftirqd/N threads that are not plain sleeping */
	{
		struct task_struct *g, *t;

		rcu_read_lock();
		for_each_process_thread(g, t) {
			char st = task_state_to_char(t);

			if (st == 'S' || st == 'I')
				continue;
			if (strncmp(t->comm, "cpuhp/", 6) && strncmp(t->comm, "ksoftirqd/", 10) &&
			    strncmp(t->comm, "migration/", 10))
				continue;
			pr_warn("gta8-irqtop: %s/%d state %c on cpu%d\n", t->comm, task_pid_nr(t), st,
				task_cpu(t));
		}
		rcu_read_unlock();
	}

	ht = READ_ONCE(cb->next_timer);
	st = READ_ONCE(cb->softirq_next_timer);
	pr_warn("gta8-irqtop: cpu0 hrtimer next %ps in %lld us; soft next %ps in %lld us; cpu0 curr %s/%d\n",
		ht ? ht->function : NULL, (ktime_to_ns(cb->expires_next) - now) / 1000,
		st ? st->function : NULL, (ktime_to_ns(cb->softirq_expires_next) - now) / 1000,
		cpu_curr_snapshot(0)->comm, task_pid_nr(cpu_curr_snapshot(0)));

	if (system_state < SYSTEM_RUNNING) {
		struct task_struct *t = find_get_task_by_vpid(1);

		pr_warn("gta8-irqtop: boot NOT finished (system_state %d) at %lld s\n",
			system_state, now / NSEC_PER_SEC);
		if (t && !dumped) {
			pr_warn("gta8-irqtop: kernel_init (pid 1) stack:\n");
			sched_show_task(t);
		}
		if (t)
			put_task_struct(t);
		if (!dumped) {
			dumped = true;
			trigger_all_cpu_backtrace();
		}
		if (panic_secs && now / NSEC_PER_SEC >= panic_secs)
			panic("gta8-irqtop: boot stuck for %u s", panic_secs);
	}
}

#define TOP 5
static unsigned int *prev, nirq, done;
static struct delayed_work irqtop_work;

static void irqtop_fn(struct work_struct *w)
{
	unsigned int top_irq[TOP], top_d[TOP], i, j, k, n = 0;

	for (i = 0; i < nirq; i++) {
		unsigned int c, d;

		if (!irq_to_desc(i))
			continue;
		c = kstat_irqs_usr(i);
		d = c - prev[i];
		prev[i] = c;
		if (!c)
			continue;
		for (j = 0; j < n && top_d[j] >= d; j++)
			;
		if (j >= TOP)
			continue;
		for (k = (n < TOP ? n : TOP - 1); k > j; k--) {
			top_irq[k] = top_irq[k - 1];
			top_d[k] = top_d[k - 1];
		}
		top_irq[j] = i;
		top_d[j] = d;
		if (n < TOP)
			n++;
	}

	pr_warn("gta8-irqtop: sample %u/%u at cpu%d (%u irqs)\n", done + 1, runs,
		raw_smp_processor_id(), nirq);
	for (j = 0; j < n; j++) {
		struct irq_desc *desc = irq_to_desc(top_irq[j]);
		struct irq_data *d = desc ? irq_desc_get_irq_data(desc) : NULL;

		pr_warn("gta8-irqtop: #%u irq %u hwirq %lu chip %s name %s count %u (+%u/%us)\n",
			j + 1, top_irq[j], d ? d->hwirq : 0,
			d && d->chip && d->chip->name ? d->chip->name : "-",
			desc && desc->action && desc->action->name ? desc->action->name : "(no handler)",
			kstat_irqs_usr(top_irq[j]), top_d[j], done ? period : 5);
	}

	irqtop_cpu0();

	if (++done < runs)
		queue_delayed_work_on(cpu_online(1) ? 1 : 0, system_wq, &irqtop_work,
				      period * HZ);
}

static int __init gta8_irqtop_init(void)
{
	if (!runs)
		return 0;
	if (!period)
		period = 5;
	nirq = irq_get_nr_irqs();
	prev = kcalloc(nirq, sizeof(*prev), GFP_KERNEL);
	if (!prev)
		return -ENOMEM;
	INIT_DELAYED_WORK(&irqtop_work, irqtop_fn);
	/* CPU1 is usually online by arch_initcall (smp_init runs first); else whatever CPU */
	queue_delayed_work_on(cpu_online(1) ? 1 : 0, system_wq, &irqtop_work, 5 * HZ);
	pr_info("gta8-irqtop: armed, %u samples every %u s from 5 s, on cpu%d\n", runs, period,
		cpu_online(1) ? 1 : 0);
	return 0;
}
arch_initcall(gta8_irqtop_init);
C
grep -q gta8-irqtop drivers/misc/Makefile || echo 'obj-y += gta8-irqtop.o' >> drivers/misc/Makefile
echo IRQTOP_ADDED
