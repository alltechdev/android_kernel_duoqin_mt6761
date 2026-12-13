/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2026 alltechdev */
#ifndef F21_XGF_RUNTIME_H
#define F21_XGF_RUNTIME_H

#include <linux/atomic.h>
#include <linux/module.h>
#include <linux/types.h>

#include "../fbt/include/xgf.h"

#define XGF_RUNTIME_RING_ENTRIES 32768U

/* Recovered private record format; no proprietary event payload is embedded. */
struct xgf_runtime_event {
	u64 timestamp;
	s32 event;
	s32 cpu;
	s32 target;
	s32 source;
};

enum xgf_runtime_event_type {
	XGF_EVENT_SWITCH,
	XGF_EVENT_WAKEUP,
	XGF_EVENT_IPI_RAISE,
	XGF_EVENT_IPI_ENTRY,
	XGF_EVENT_IPI_EXIT,
	XGF_EVENT_IRQ_ENTRY,
	XGF_EVENT_IRQ_EXIT,
	XGF_EVENT_SOFTIRQ_ENTRY,
	XGF_EVENT_SOFTIRQ_EXIT,
};

extern atomic_t *xgf_runtime_index;
extern atomic_t *xgf_runtime_enabled;
extern int *xgf_runtime_extra_sub;
extern int *xgf_runtime_spid_sub;

void xgf_runtime_record(int cpu, int event, int target, int source,
			u64 timestamp);
int xgf_runtime_copy_event(unsigned int index, struct xgf_runtime_event *event);
int xgf_runtime_copy_cursor(unsigned int *index);
void xgf_runtime_reset_cursor(void);
int xgf_runtime_estimate(pid_t pid, struct xgf_render *render,
			 unsigned long long *runtime,
			 unsigned long long timestamp);

/*
 * Proposed parent-owned core lifecycle API. These are declarations, not stubs.
 * Core implementation/ownership review is required before module integration.
 */
int xgf_runtime_attach(struct module *owner,
		       int (*estimate)(pid_t, struct xgf_render *,
				       unsigned long long *,
				       unsigned long long),
		       int (*switch_state)(int));
int xgf_runtime_set_enabled(struct module *owner, bool enable);
void xgf_runtime_detach(struct module *owner);

#endif
