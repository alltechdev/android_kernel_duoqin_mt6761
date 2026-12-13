// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 alltechdev */
/*
 * Original XGF record-ring implementation reconstructed from the stock event
 * ABI. Source evidence/module hash is recorded in the adjacent project README.
 * Serialize reservation and publication so consumers never copy partial records.
 * The original static32768*24-byte payload format and sequential cursor behavior
 * are preserved; the stock concurrent overshoot retry is unnecessary under lock.
 */
#include <linux/build_bug.h>
#include <linux/errno.h>
#include <linux/spinlock.h>
#include <linux/string.h>

#include "runtime.h"

static struct xgf_runtime_event event_ring[XGF_RUNTIME_RING_ENTRIES];
static DEFINE_RAW_SPINLOCK(event_ring_lock);
static bool have_events;
/* One bit per slot, protected by event_ring_lock just like its record. */
static u64 published[XGF_RUNTIME_RING_ENTRIES / 64];

static void mark_published(unsigned int slot)
{
	published[slot / 64] |= 1ULL << (slot % 64);
	have_events = true;
}

atomic_t *xgf_runtime_index;
atomic_t *xgf_runtime_enabled;
int *xgf_runtime_extra_sub;
int *xgf_runtime_spid_sub;

void xgf_runtime_record(int cpu, int event, int target, int source,
			u64 timestamp)
{
	struct xgf_runtime_event *record;
	unsigned long flags;
	unsigned int slot;
	int next;

	BUILD_BUG_ON(sizeof(struct xgf_runtime_event) != 24);
	if (!xgf_runtime_index || !xgf_runtime_enabled)
		return;
	raw_spin_lock_irqsave(&event_ring_lock, flags);
	if (!atomic_read(xgf_runtime_enabled))
		goto unlock;
	next = atomic_read(xgf_runtime_index);
	/* Recover an invalid external cursor without indexing outside the ring. */
	slot = next < 0 || next >= XGF_RUNTIME_RING_ENTRIES ? 0 : next;
	record = &event_ring[slot];
	record->timestamp = timestamp;
	record->event = event;
	record->cpu = cpu;
	record->source = source;
	switch (event) {
	case XGF_EVENT_SWITCH:
	case XGF_EVENT_WAKEUP:
	case XGF_EVENT_IPI_RAISE:
	case XGF_EVENT_IRQ_ENTRY:
	case XGF_EVENT_IRQ_EXIT:
	case XGF_EVENT_SOFTIRQ_ENTRY:
	case XGF_EVENT_SOFTIRQ_EXIT:
		record->target = target;
		break;
	default:
		record->target = 0;
		break;
	}
	mark_published(slot);
	atomic_set(xgf_runtime_index,
		   slot + 1 == XGF_RUNTIME_RING_ENTRIES ? 0 : slot + 1);
unlock:
	raw_spin_unlock_irqrestore(&event_ring_lock, flags);
}

int xgf_runtime_copy_event(unsigned int index, struct xgf_runtime_event *event)
{
	unsigned long flags;

	if (index >= XGF_RUNTIME_RING_ENTRIES || !event)
		return -EINVAL;
	raw_spin_lock_irqsave(&event_ring_lock, flags);
	if (published[index / 64] & (1ULL << (index % 64)))
		*event = event_ring[index];
	else
		*event = (struct xgf_runtime_event){ 0 };
	raw_spin_unlock_irqrestore(&event_ring_lock, flags);
	return 0;
}

int xgf_runtime_copy_cursor(unsigned int *index)
{
	unsigned long flags;
	int result = 0;

	if (!index || !xgf_runtime_index)
		return -EINVAL;
	raw_spin_lock_irqsave(&event_ring_lock, flags);
	if (!have_events) {
		result = -ENOENT;
	} else {
		int next = atomic_read(xgf_runtime_index);

		if (next < 0 || next >= XGF_RUNTIME_RING_ENTRIES)
			result = -ERANGE;
		else
			*index = next;
	}
	raw_spin_unlock_irqrestore(&event_ring_lock, flags);
	return result;
}

void xgf_runtime_reset_cursor(void)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&event_ring_lock, flags);
	if (xgf_runtime_index)
		atomic_set(xgf_runtime_index, 0);
	/*
	 * A delayed frame can search behind the first new event. Invalidate
	 * every old slot without clearing the 768 KiB payload under IRQ lock.
	 */
	memset(published, 0, sizeof(published));
	have_events = false;
	raw_spin_unlock_irqrestore(&event_ring_lock, flags);
}
