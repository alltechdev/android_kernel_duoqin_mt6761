// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 alltechdev */
/*
 * Source XGF trace provider for the F21 reconstruction. Original implementation
 * from the recovered event/control ABI; no proprietary module code is embedded.
 *
 * Probe-held module references require explicit successful quiesce before
 * rmmod. Exit is not expected to release references that prevent entering it.
 */
#include <linux/bitops.h>
#include <linux/cpumask.h>
#include <linux/errno.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/tracepoint.h>

#include "runtime.h"

typedef int (*probe_operation)(void *probe, void *data);

struct event_context {
	u64 timestamp;
	int cpu;
	int pid;
};

struct runtime_probe {
	const char *register_name;
	const char *unregister_name;
	void *callback;
	probe_operation register_probe;
	probe_operation unregister_probe;
};

static DEFINE_MUTEX(transition_lock);
static unsigned long active_mask;
static int last_error;
static int rollback_error;
static int possible_cpus;

static struct event_context event_context(void)
{
	struct event_context context;
	struct task_struct *task;

	context.timestamp = xgf_get_time();
	task = current;
	context.cpu = xgf_get_task_wake_cpu(task);
	context.pid = xgf_get_task_pid(task);
	return context;
}

static void trace_irq_entry(void *data, int irq, struct irqaction *action)
{
	struct event_context context = event_context();

	xgf_runtime_record(context.cpu, XGF_EVENT_IRQ_ENTRY, irq, context.pid,
			   context.timestamp);
}

static void trace_irq_exit(void *data, int irq, struct irqaction *action, int result)
{
	struct event_context context = event_context();

	xgf_runtime_record(context.cpu, XGF_EVENT_IRQ_EXIT, irq, context.pid,
			   context.timestamp);
}

static void trace_softirq_entry(void *data, unsigned int vector)
{
	struct event_context context = event_context();

	xgf_runtime_record(context.cpu, XGF_EVENT_SOFTIRQ_ENTRY, vector,
			   context.pid, context.timestamp);
}

static void trace_softirq_exit(void *data, unsigned int vector)
{
	struct event_context context = event_context();

	xgf_runtime_record(context.cpu, XGF_EVENT_SOFTIRQ_EXIT, vector,
			   context.pid, context.timestamp);
}

static void trace_ipi_raise(void *data, const struct cpumask *mask,
		      const char *reason)
{
	struct event_context context = event_context();
	unsigned int cpu;
	int count = READ_ONCE(possible_cpus);

	if (count == 1) {
		xgf_runtime_record(context.cpu, XGF_EVENT_IPI_RAISE, 0,
				   context.pid, context.timestamp);
		return;
	}
	for (cpu = xgf_cpumask_next(-1, mask); cpu < count;
	     cpu = xgf_cpumask_next(cpu, mask))
		xgf_runtime_record(context.cpu, XGF_EVENT_IPI_RAISE, cpu,
				   context.pid, context.timestamp);
}

static void trace_ipi_entry(void *data, const char *reason)
{
	struct event_context context = event_context();

	xgf_runtime_record(context.cpu, XGF_EVENT_IPI_ENTRY, 0, context.pid,
			   context.timestamp);
}

static void trace_ipi_exit(void *data, const char *reason)
{
	struct event_context context = event_context();

	xgf_runtime_record(context.cpu, XGF_EVENT_IPI_EXIT, 0, context.pid,
			   context.timestamp);
}

static void trace_sched_wakeup(void *data, struct task_struct *task)
{
	struct event_context context = event_context();

	xgf_runtime_record(context.cpu, XGF_EVENT_WAKEUP,
			   xgf_get_task_pid(task), context.pid,
			   context.timestamp);
}

static void trace_sched_wakeup_new(void *data, struct task_struct *task)
{
	struct event_context context = event_context();

	xgf_runtime_record(context.cpu, XGF_EVENT_WAKEUP,
			   xgf_get_task_pid(task), context.pid,
			   context.timestamp);
}

static void trace_sched_switch(void *data, bool preempt, struct task_struct *previous,
			 struct task_struct *next)
{
	u64 timestamp = xgf_get_time();
	int cpu = xgf_get_task_wake_cpu(current);
	int pid = xgf_get_task_pid(previous);
	int runnable = ((xgf_get_task_state(previous) & 0xfff) == 0 || preempt);

	xgf_runtime_record(cpu, XGF_EVENT_SWITCH, pid, runnable, timestamp);
}

#define RUNTIME_PROBE(name, function)                                          \
	{                                                                      \
		.register_name = "x_reg_trace_" #name,                         \
		.unregister_name = "x_unreg_trace_" #name,                     \
		.callback = (void *)(function),                                \
	}

static struct runtime_probe probes[] = {
	RUNTIME_PROBE(irq_handler_entry, trace_irq_entry),
	RUNTIME_PROBE(irq_handler_exit, trace_irq_exit),
	RUNTIME_PROBE(softirq_entry, trace_softirq_entry),
	RUNTIME_PROBE(softirq_exit, trace_softirq_exit),
	RUNTIME_PROBE(ipi_raise, trace_ipi_raise),
	RUNTIME_PROBE(ipi_entry, trace_ipi_entry),
	RUNTIME_PROBE(ipi_exit, trace_ipi_exit),
	RUNTIME_PROBE(sched_wakeup, trace_sched_wakeup),
	RUNTIME_PROBE(sched_wakeup_new, trace_sched_wakeup_new),
	RUNTIME_PROBE(sched_switch, trace_sched_switch),
};

static int quiesce_locked(bool reverse)
{
	unsigned long removed = 0;
	unsigned int step, index;
	int error = 0, ret;

	atomic_set(xgf_runtime_enabled, 0);
	for (step = 0; step < ARRAY_SIZE(probes); step++) {
		index = reverse ? ARRAY_SIZE(probes) - step - 1 : step;
		if (!(active_mask & BIT(index)))
			continue;
		ret = probes[index].unregister_probe(probes[index].callback,
						     NULL);
		if (!ret) {
			active_mask &= ~BIT(index);
			removed |= BIT(index);
		} else if (!error) {
			error = ret < 0 ? ret : -EINVAL;
		}
	}
	if (removed) {
		/* References protect callbacks already running until synchronization. */
		tracepoint_synchronize_unregister();
		for (index = 0; index < ARRAY_SIZE(probes); index++)
			if (removed & BIT(index))
				module_put(THIS_MODULE);
	}
	if (!active_mask)
		xgf_runtime_reset_cursor();
	return error;
}

/* Core invokes this while holding its XGF mutex and a temporary owner ref. */
static int switch_state(int enable)
{
	unsigned int index;
	int ret = 0, cleanup;

	mutex_lock(&transition_lock);
	if (!enable) {
		ret = quiesce_locked(false);
		goto out;
	}
	if (active_mask == BIT(ARRAY_SIZE(probes)) - 1 &&
	    atomic_read(xgf_runtime_enabled)) {
		ret = 1;
		goto out;
	}
	ret = quiesce_locked(false);
	if (ret)
		goto out;
	possible_cpus = xgf_num_possible_cpus();
	if (possible_cpus <= 0) {
		ret = -EINVAL;
		goto out;
	}
	for (index = 0; index < ARRAY_SIZE(probes); index++) {
		ret = probes[index].register_probe(probes[index].callback,
						   NULL);
		if (ret) {
			ret = ret < 0 ? ret : -EINVAL;
			cleanup = quiesce_locked(true);
			rollback_error = cleanup;
			goto out;
		}
		/* The caller's temporary/init ref covers publish-before-self-pin. */
		__module_get(THIS_MODULE);
		active_mask |= BIT(index);
	}
	atomic_set(xgf_runtime_enabled, 1);
	rollback_error = 0;
	ret = 1;
out:
	last_error = ret < 0 ? ret : 0;
	mutex_unlock(&transition_lock);
	return ret;
}

static int collect_set(const char *value, const struct kernel_param *parameter)
{
	bool enable;
	int ret = kstrtobool(value, &enable);

	if (ret)
		return ret;
	ret = xgf_runtime_set_enabled(THIS_MODULE, enable);
	return ret < 0 ? ret : 0;
}

static int collect_get(char *buffer, const struct kernel_param *parameter)
{
	return scnprintf(
		buffer, PAGE_SIZE, "%d\n",
		xgf_runtime_enabled ? atomic_read(xgf_runtime_enabled) : 0);
}

static int mask_get(char *buffer, const struct kernel_param *parameter)
{
	return scnprintf(buffer, PAGE_SIZE, "%lu\n", READ_ONCE(active_mask));
}

static int error_get(char *buffer, const struct kernel_param *parameter)
{
	return scnprintf(buffer, PAGE_SIZE, "%d\n",
			 READ_ONCE(*(int *)parameter->arg));
}

static const struct kernel_param_ops collect_ops = {
	.set = collect_set,
	.get = collect_get,
};
static const struct kernel_param_ops mask_ops = {
	.get = mask_get,
};
static const struct kernel_param_ops error_ops = {
	.get = error_get,
};
module_param_cb(collect, &collect_ops, NULL, 0644);
MODULE_PARM_DESC(
	collect,
	"Machine control: write 0 to quiesce before rmmod; write 1 to enable/retry");
module_param_cb(active_probes, &mask_ops, NULL, 0444);
module_param_cb(last_error, &error_ops, &last_error, 0444);
module_param_cb(rollback_error, &error_ops, &rollback_error, 0444);

static int __init runtime_init(void)
{
	unsigned int index;

	xgf_runtime_index = xgf_atomic_val_assign(0);
	xgf_runtime_enabled = xgf_atomic_val_assign(1);
	xgf_runtime_extra_sub = xgf_extra_sub_assign();
	xgf_runtime_spid_sub = xgf_spid_sub_assign();
	if (!xgf_runtime_index || !xgf_runtime_enabled ||
	    !xgf_runtime_extra_sub || !xgf_runtime_spid_sub)
		return -ENODEV;
	for (index = 0; index < ARRAY_SIZE(probes); index++) {
		probes[index].register_probe = (probe_operation)xgf_lookup_name(
			probes[index].register_name);
		probes[index].unregister_probe =
			(probe_operation)xgf_lookup_name(
				probes[index].unregister_name);
		if (!probes[index].register_probe ||
		    !probes[index].unregister_probe)
			return -ENOENT;
	}
	/* No core atomic/state writes occur until exclusive attach succeeds. */
	return xgf_runtime_attach(THIS_MODULE, xgf_runtime_estimate,
				  switch_state);
}

static void __exit runtime_exit(void)
{
	/* Probe refs require prior successful collect=0, so active_mask is zero. */
	xgf_runtime_detach(THIS_MODULE);
}

module_init(runtime_init);
module_exit(runtime_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("alltechdev");
MODULE_DESCRIPTION("Source XGF runtime reconstructed for the F21 Pro");
