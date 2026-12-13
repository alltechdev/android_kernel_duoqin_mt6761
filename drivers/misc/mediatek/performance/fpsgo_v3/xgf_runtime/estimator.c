// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 alltechdev */
/*
 * Original XGF estimator reconstructed from bounded stock execution and the
 * committed GPL core ABI. This is not OEM implementation source. See the
 * project's fpsgo-analysis/estimator evidence and differential model.
 *
 * Successful-frame sector/path, interval and dependency-history semantics are
 * preserved. Invalid windows, cyclic timestamp search, allocation failures and
 * arithmetic overflow return errors with bounded cleanup instead of relying
 * on the stock undefined-register, lost-stack or temporary-list leak paths.
 */
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/limits.h>
#include <linux/list.h>
#include <linux/overflow.h>

#include "runtime.h"

struct runtime_frame {
	struct xgf_render *render;
	pid_t pid;
	int count;
	int current_index;
	int extra_sub;
	int spid_sub;
	u64 current_ts;
};

static int record_at(struct runtime_frame *frame, int position,
		     struct xgf_runtime_event *event)
{
	int index;

	if (position < 0 || position > frame->count)
		return -ERANGE;
	index = frame->current_index - (frame->count - position);
	if (index < 0)
		index += XGF_RUNTIME_RING_ENTRIES;
	if (index < 0 || index >= XGF_RUNTIME_RING_ENTRIES)
		return -ERANGE;
	return xgf_runtime_copy_event(index, event);
}

static void free_irq_stack(struct xgf_irq_stack *stack)
{
	struct xgf_irq_stack *next;

	while (stack) {
		next = stack->next;
		xgf_free(stack);
		stack = next;
	}
}

static int push_irq(struct xgf_irq_stack **head, int position, int event)
{
	struct xgf_irq_stack *node = xgf_alloc(sizeof(*node));

	if (!node)
		return -ENOMEM;
	node->index = position;
	node->event = event;
	node->next = *head;
	*head = node;
	return 0;
}

static bool irq_exit_event(int event)
{
	return event == XGF_EVENT_IPI_EXIT || event == XGF_EVENT_IRQ_EXIT ||
	       event == XGF_EVENT_SOFTIRQ_EXIT;
}

static bool irq_entry_event(int event)
{
	return event == XGF_EVENT_IPI_ENTRY || event == XGF_EVENT_IRQ_ENTRY ||
	       event == XGF_EVENT_SOFTIRQ_ENTRY;
}

static void consume_irq_entry(struct xgf_irq_stack **head, int event)
{
	struct xgf_irq_stack *node = *head;

	if (node && node->event == event + 1) {
		*head = node->next;
		xgf_free(node);
	}
}

/* Walk an IPI raise to its origin CPU and its earlier interrupt/context edge. */
static int follow_ipi(struct runtime_frame *frame, int start, int cpu,
		      int fallback)
{
	struct xgf_runtime_event event, older;
	struct xgf_irq_stack *stack;
	int position, before, origin = -1, found, ret;

	for (position = start; position >= 0; position--) {
		ret = record_at(frame, position, &event);
		if (ret)
			return ret;
		if (event.event == XGF_EVENT_IPI_RAISE && event.target == cpu) {
			origin = event.cpu;
			stack = NULL;
			found = -1;
			for (before = position - 1; before >= 0; before--) {
				ret = record_at(frame, before, &older);
				if (ret)
					goto free_error;
				if (older.cpu != origin)
					continue;
				if (irq_exit_event(older.event)) {
					ret = push_irq(&stack, before,
						       older.event);
					if (ret)
						goto free_error;
				} else if (irq_entry_event(older.event)) {
					if (stack) {
						consume_irq_entry(&stack,
								  older.event);
					} else if (older.event !=
						   XGF_EVENT_IPI_ENTRY) {
						found = before ? before :
								 position;
						break;
					}
				} else if (older.event == XGF_EVENT_SWITCH) {
					break;
				}
			}
			free_irq_stack(stack);
			if (found >= 0)
				return found;
			if (event.source)
				return position;
			fallback = position;
		} else if (origin >= 0 && event.cpu == origin && event.source &&
			   (event.event == XGF_EVENT_IRQ_ENTRY ||
			    event.event == XGF_EVENT_SOFTIRQ_ENTRY)) {
			return position;
		}
	}
	return fallback;
free_error:
	free_irq_stack(stack);
	return ret;
}

static int find_cause(struct runtime_frame *frame, int position, int cpu,
		      int source)
{
	struct xgf_runtime_event event;
	struct xgf_irq_stack *stack = NULL;
	int before, ret, result = 0;

	for (before = position - 1; before >= 0; before--) {
		ret = record_at(frame, before, &event);
		if (ret)
			goto free_error;
		if (event.cpu != cpu)
			continue;
		if (irq_exit_event(event.event)) {
			ret = push_irq(&stack, before, event.event);
			if (ret)
				goto free_error;
		} else if (irq_entry_event(event.event)) {
			if (stack) {
				consume_irq_entry(&stack, event.event);
			} else if (event.event != XGF_EVENT_IPI_ENTRY) {
				result = before;
				break;
			} else {
				result = follow_ipi(frame, before - 1, cpu,
						    position);
				break;
			}
		} else if (event.event == XGF_EVENT_SWITCH) {
			result = source ? position :
					  follow_ipi(frame, position - 1, cpu,
						     position);
			break;
		}
	}
	free_irq_stack(stack);
	return result;
free_error:
	free_irq_stack(stack);
	return ret;
}

static int add_dependency(struct runtime_frame *frame, pid_t pid)
{
	return xgf_get_dep(pid, frame->render, INNER_DEPS, 1) ? 0 : -ENOMEM;
}

static int make_sector(struct runtime_frame *frame, pid_t pid,
		       const struct xgf_runtime_event *event, int position,
		       bool special, bool force_tail)
{
	struct xgf_render *render = frame->render;
	struct xgf_render_sector *sector;
	struct xgf_pid_rec *path;
	int ret;

	if (render->sector_nr < 0 ||
	    render->sector_nr >= 3 * XGF_RUNTIME_RING_ENTRIES)
		return -EOVERFLOW;
	sector = xgf_alloc(sizeof(*sector));
	if (!sector)
		return -ENOMEM;
	path = xgf_alloc(sizeof(*path));
	if (!path) {
		xgf_free(sector);
		return -ENOMEM;
	}
	if (!special || frame->spid_sub == 0) {
		ret = add_dependency(frame, pid);
		if (ret) {
			xgf_free(path);
			xgf_free(sector);
			return ret;
		}
	}
	sector->sector_id = render->sector_nr++;
	sector->counted = 1;
	path->pid = pid;
	INIT_HLIST_HEAD(&sector->path_head);
	hlist_add_head(&path->hlist, &sector->path_head);
	if (event->event == XGF_EVENT_WAKEUP && !force_tail) {
		sector->head_ts = event->timestamp;
		sector->tail_ts = frame->current_ts;
		sector->head_index = position;
		sector->raw_head_index = position;
		sector->tail_index = frame->count - 1;
		sector->raw_tail_index = frame->count - 1;
		sector->got_next_index = 1;
	} else {
		sector->tail_ts = event->timestamp;
		sector->tail_index = position;
		sector->raw_tail_index = position;
	}
	if (special)
		sector->special_rs = frame->spid_sub == 1 ? -1 : 1;
	hlist_add_head(&sector->hlist, &render->sector_head);
	return 0;
}

static int special_sector(struct runtime_frame *frame, pid_t pid,
			  const struct xgf_runtime_event *event, int position,
			  bool create, bool force_tail)
{
	struct xgf_render_sector *sector;
	int previous_tail = frame->count - 1;

	if (event->event == XGF_EVENT_WAKEUP && !force_tail &&
	    frame->render->sector_nr) {
		hlist_for_each_entry (sector, &frame->render->sector_head,
				      hlist) {
			if (!sector->special_rs)
				continue;
			if (!sector->raw_head_index ||
			    (previous_tail < position &&
			     position < sector->raw_head_index)) {
				sector->head_index = position;
				sector->raw_head_index = position;
				sector->head_ts = event->timestamp;
				sector->got_next_index = 1;
				if (sector->special_rs != -1)
					return 0;
			}
			previous_tail = sector->raw_tail_index;
		}
	}
	return create ? make_sector(frame, pid, event, position, true,
				    force_tail) :
			0;
}

static bool render_edge(const struct xgf_runtime_event *event, pid_t pid)
{
	return event->target == pid &&
	       (event->event == XGF_EVENT_WAKEUP ||
		(event->event == XGF_EVENT_SWITCH && !event->source));
}

static int generate_sectors(struct runtime_frame *frame)
{
	struct xgf_render *render = frame->render;
	struct xgf_render_sector *sector;
	struct xgf_pid_rec *head, *path;
	struct hlist_node *next;
	struct xgf_runtime_event event, cause_event, boundary;
	int position, previous_tail, cause, pid, ret;
	bool closed;

	for (position = frame->count; position >= 0; position--) {
		ret = record_at(frame, position, &event);
		if (ret)
			return ret;
		if (!position) {
			hlist_for_each_entry (sector, &render->sector_head,
					      hlist) {
				if (!sector->got_next_index &&
				    !sector->stop_at_irq) {
					sector->head_ts = event.timestamp;
					sector->head_index = 0;
					sector->got_next_index = 1;
				}
			}
			break;
		}
		if (render_edge(&event, frame->pid)) {
			closed = false;
			previous_tail = frame->count - 1;
			if (event.event == XGF_EVENT_WAKEUP &&
			    render->sector_nr) {
				hlist_for_each_entry (
					sector, &render->sector_head, hlist) {
					if (sector->special_rs == -1 ||
					    sector->special_rs == 1)
						continue;
					if (!sector->raw_head_index ||
					    (previous_tail < position &&
					     position <
						     sector->raw_head_index)) {
						sector->head_ts =
							event.timestamp;
						sector->head_index = position;
						sector->raw_head_index =
							position;
						sector->got_next_index = 1;
						closed = true;
						break;
					}
					previous_tail = sector->raw_tail_index;
				}
			}
			if (!closed) {
				ret = make_sector(frame, frame->pid, &event,
						  position, false, false);
				if (ret)
					return ret;
			}
		}
		if (render->spid && render_edge(&event, render->spid) &&
		    frame->spid_sub != 1) {
			ret = special_sector(frame, render->spid, &event,
					     position, true, false);
			if (ret)
				return ret;
		}
		if (event.event == XGF_EVENT_WAKEUP) {
			hlist_for_each_entry_safe (
				sector, next, &render->sector_head, hlist) {
				if (sector->special_rs == -1 ||
				    sector->special_rs == 1)
					continue;
				if (hlist_empty(&sector->path_head))
					return -EINVAL;
				head = hlist_entry(sector->path_head.first,
						   struct xgf_pid_rec, hlist);
				if (event.target != head->pid)
					continue;
				if (sector->head_index > position &&
				    !sector->got_next_index &&
				    !sector->stop_at_irq) {
					sector->head_index = position;
					sector->head_ts = event.timestamp;
					sector->got_next_index = 1;
				}
				if (sector->head_index != position ||
				    sector->stop_at_irq)
					continue;
				cause = find_cause(frame, position, event.cpu,
						   event.source);
				if (cause < 0)
					return cause;
				if (cause) {
					ret = record_at(frame, cause,
							&cause_event);
					if (ret)
						return ret;
					if (cause_event.event ==
						    XGF_EVENT_IRQ_ENTRY ||
					    cause_event.event ==
						    XGF_EVENT_SOFTIRQ_ENTRY) {
						sector->stop_at_irq = 1;
						continue;
					}
					pid = cause_event.source;
				} else {
					if (!event.source)
						continue;
					pid = event.source;
				}
				path = xgf_alloc(sizeof(*path));
				if (!path)
					return -ENOMEM;
				ret = add_dependency(frame, pid);
				if (ret) {
					xgf_free(path);
					return ret;
				}
				path->pid = pid;
				hlist_add_head(&path->hlist,
					       &sector->path_head);
				if (cause) {
					sector->got_next_index = 0;
				} else {
					ret = record_at(frame, 0, &boundary);
					if (ret)
						return ret;
					sector->head_index = position;
					sector->head_ts = boundary.timestamp;
					sector->got_next_index = 1;
				}
				if (frame->spid_sub == 1 &&
				    event.source == render->spid) {
					ret = special_sector(frame,
							     render->spid,
							     &event, position,
							     true, true);
					if (ret)
						return ret;
				}
			}
		}
		if (render->spid && render_edge(&event, render->spid) &&
		    frame->spid_sub == 1) {
			ret = special_sector(frame, render->spid, &event,
					     position, false, false);
			if (ret)
				return ret;
		}
	}
	return 0;
}

static void free_intervals(struct hlist_head *head)
{
	struct xgf_runtime_sect *interval;
	struct hlist_node *next;

	hlist_for_each_entry_safe (interval, next, head, hlist) {
		hlist_del(&interval->hlist);
		xgf_free(interval);
	}
}

static int merge_interval(struct hlist_head *head, u64 start, u64 end)
{
	struct xgf_runtime_sect *interval = xgf_alloc(sizeof(*interval));
	struct xgf_runtime_sect *old;

	if (!interval)
		return -ENOMEM;
	interval->start_ts = start;
	interval->end_ts = end;
	while (!hlist_empty(head)) {
		old = hlist_entry(head->first, struct xgf_runtime_sect, hlist);
		if (old->start_ts >= old->end_ts ||
		    interval->start_ts >= interval->end_ts ||
		    interval->start_ts >= old->end_ts ||
		    old->start_ts >= interval->end_ts)
			break;
		interval->start_ts = min(interval->start_ts, old->start_ts);
		interval->end_ts = max(interval->end_ts, old->end_ts);
		hlist_del(&old->hlist);
		xgf_free(old);
	}
	hlist_add_head(&interval->hlist, head);
	return 0;
}

static u64 consume_overlap(u64 head, u64 tail, u64 *start, u64 *end)
{
	u64 a = *start, b = *end;

	if (!a || head >= tail || tail <= a || head >= b)
		return 0;
	if (a < head) {
		a = head;
		b = min(b, tail);
		*end = head;
	} else if (b < tail) {
		*start = b;
	} else {
		b = tail;
		*start = tail;
	}
	return b > a ? b - a : 0;
}

static int calculate_runtime(struct runtime_frame *frame, u64 *runtime)
{
	struct xgf_render *render = frame->render;
	struct xgf_render_sector *sector;
	struct xgf_runtime_sect *interval, *sub;
	struct hlist_head intervals, subtraction;
	u64 total = 0, dequeue = 0, queue = 0, special = 0, value, extra;
	unsigned int normal = 0, positive = 0;
	int ret = 0;

	INIT_HLIST_HEAD(&intervals);
	INIT_HLIST_HEAD(&subtraction);
	hlist_for_each_entry (sector, &render->sector_head, hlist) {
		if (!sector->counted)
			continue;
		if (sector->special_rs == -1)
			continue;
		if (sector->special_rs == 1)
			positive++;
		else
			normal++;
		ret = merge_interval(&intervals, sector->head_ts,
				     sector->tail_ts);
		if (ret)
			goto cleanup;
	}
	hlist_for_each_entry (sector, &render->sector_head, hlist) {
		if (sector->counted && sector->special_rs == -1) {
			ret = merge_interval(&subtraction, sector->head_ts,
					     sector->tail_ts);
			if (ret)
				goto cleanup;
		}
	}
	hlist_for_each_entry (interval, &intervals, hlist) {
		if (interval->end_ts <= interval->start_ts)
			continue;
		value = interval->end_ts - interval->start_ts;
		if (check_add_overflow(total, value, &total)) {
			ret = -EOVERFLOW;
			goto cleanup;
		}
		if (frame->extra_sub == 1) {
			value = consume_overlap(interval->start_ts,
						interval->end_ts,
						&render->deque.start_ts,
						&render->deque.end_ts);
			if (check_add_overflow(dequeue, value, &dequeue)) {
				ret = -EOVERFLOW;
				goto cleanup;
			}
			value = consume_overlap(interval->start_ts,
						interval->end_ts,
						&render->queue.start_ts,
						&render->queue.end_ts);
			if (check_add_overflow(queue, value, &queue)) {
				ret = -EOVERFLOW;
				goto cleanup;
			}
		}
		if (frame->spid_sub == 1) {
			hlist_for_each_entry (sub, &subtraction, hlist) {
				value = consume_overlap(interval->start_ts,
							interval->end_ts,
							&sub->start_ts,
							&sub->end_ts);
				if (check_add_overflow(special, value,
						       &special)) {
					ret = -EOVERFLOW;
					goto cleanup;
				}
			}
		}
	}
	if (!normal || (!positive && render->spid && frame->spid_sub != 1 &&
			xgf_get_dep(render->spid, render, INNER_DEPS, 0))) {
		total = frame->current_ts > render->prev_ts ?
				frame->current_ts - render->prev_ts :
				0;
		dequeue =
			render->deque.end_ts > render->deque.start_ts ?
				render->deque.end_ts - render->deque.start_ts :
				0;
		queue = render->queue.end_ts > render->queue.start_ts ?
				render->queue.end_ts - render->queue.start_ts :
				0;
	}
	if (check_add_overflow(dequeue, queue, &extra)) {
		ret = -EOVERFLOW;
		goto cleanup;
	}
	if (frame->extra_sub == 1 && total > extra)
		total -= extra;
	if (frame->spid_sub == 1)
		total = total >= special ? total - special : 0;
	*runtime = total;
cleanup:
	free_intervals(&intervals);
	free_intervals(&subtraction);
	return ret;
}

static int select_window(struct runtime_frame *frame, u64 timestamp)
{
	struct xgf_runtime_event event, candidate;
	struct xgf_render *render = frame->render;
	unsigned int next, searched = 0;
	int index, selected, ret;
	u64 latest;

	ret = xgf_runtime_copy_cursor(&next);
	if (ret == -ENOENT) {
		render->event_count = 0;
		return XGF_BUFFER_ZERO;
	}
	if (ret || next >= XGF_RUNTIME_RING_ENTRIES)
		return XGF_BUFFER_ERR;
	index = next ? next - 1 : XGF_RUNTIME_RING_ENTRIES - 1;
	ret = xgf_runtime_copy_event(index, &event);
	if (ret)
		return XGF_BUFFER_ERR;
	render->curr_index = index;
	render->curr_ts = event.timestamp;
	latest = event.timestamp;
	selected = index;
	if (latest >= timestamp && latest - timestamp >= 500001) {
		while (event.timestamp > timestamp) {
			if (++searched > XGF_RUNTIME_RING_ENTRIES / 4)
				return XGF_BUFFER_ERR;
			selected = index;
			index = index >= 4 ? (index - 4) & ~3 :
					     XGF_RUNTIME_RING_ENTRIES - 4;
			ret = xgf_runtime_copy_event(index, &candidate);
			if (ret)
				return XGF_BUFFER_ERR;
			if (candidate.timestamp > latest ||
			    candidate.timestamp <= timestamp ||
			    latest - candidate.timestamp >= 100000001)
				break;
			event = candidate;
		}
		ret = xgf_runtime_copy_event(selected, &event);
		if (ret)
			return XGF_BUFFER_ERR;
		render->curr_index = selected;
		render->curr_ts = event.timestamp;
	}
	frame->current_index = render->curr_index;
	frame->current_ts = render->curr_ts;
	if (render->prev_index < 0 ||
	    render->prev_index >= XGF_RUNTIME_RING_ENTRIES ||
	    xgf_runtime_copy_event(render->prev_index, &event) ||
	    event.timestamp != render->prev_ts)
		return XGF_BUFFER_ERR;
	if (render->curr_index == render->prev_index) {
		render->event_count = 0;
		return XGF_BUFFER_ZERO;
	}
	frame->count = (render->curr_index - render->prev_index +
			XGF_RUNTIME_RING_ENTRIES) %
			       XGF_RUNTIME_RING_ENTRIES +
		       1;
	render->event_count = frame->count;
	return 0;
}

static int rotate_dependencies(struct xgf_render *render)
{
	struct xgf_dep *dependency, *previous;
	struct rb_node *node, *next;
	int frame = xgf_dep_frames_mod(render, PREVI_DEPS);

	for (node = rb_first(&render->prev_deps_list); node; node = next) {
		next = rb_next(node);
		dependency = rb_entry(node, struct xgf_dep, rb_node);
		if (dependency->frame_idx == frame) {
			rb_erase(node, &render->prev_deps_list);
			xgf_free(dependency);
		}
	}
	for (node = rb_first(&render->out_deps_list); node;
	     node = rb_next(node)) {
		dependency = rb_entry(node, struct xgf_dep, rb_node);
		previous = xgf_get_dep(dependency->tid, render, PREVI_DEPS, 0);
		if (previous)
			previous->frame_idx = frame;
		else if (!xgf_get_dep(dependency->tid, render, PREVI_DEPS, 1))
			return -ENOMEM;
	}
	xgf_clean_deps_list(render, OUTER_DEPS);
	for (node = rb_first(&render->deps_list); node; node = rb_next(node)) {
		dependency = rb_entry(node, struct xgf_dep, rb_node);
		if (!xgf_get_dep(dependency->tid, render, OUTER_DEPS, 1))
			return -ENOMEM;
	}
	return 0;
}

int xgf_runtime_estimate(pid_t pid, struct xgf_render *render,
			 unsigned long long *runtime,
			 unsigned long long timestamp)
{
	struct runtime_frame frame;
	struct xgf_runtime_event previous;
	u64 value;
	int result;

	if (!render || !runtime || pid <= 0 || !timestamp)
		return XGF_PARAM_ERR;
	if (render->render && render->render != pid)
		return -EAGAIN;
	if (render->dep_frames < XGF_DEP_FRAMES_MIN ||
	    render->dep_frames > XGF_DEP_FRAMES_MAX)
		return XGF_DEP_LIST_ERR;
	memset(&frame, 0, sizeof(frame));
	frame.render = render;
	frame.pid = pid;
	frame.extra_sub =
		xgf_runtime_extra_sub ? READ_ONCE(*xgf_runtime_extra_sub) : 0;
	frame.spid_sub =
		xgf_runtime_spid_sub ? READ_ONCE(*xgf_runtime_spid_sub) : 0;
	result = select_window(&frame, timestamp);
	if (result)
		goto finish;
	xgf_clean_deps_list(render, INNER_DEPS);
	if (generate_sectors(&frame) || calculate_runtime(&frame, &value)) {
		result = XGF_DEP_LIST_ERR;
		goto finish;
	}
	/* Existing core classifies HW events; its return is not runtime subtraction. */
	xgf_hw_events_update(pid, render);
	if (xgf_runtime_copy_event(render->prev_index, &previous) ||
	    previous.timestamp != render->prev_ts) {
		result = XGF_BUFFER_OW;
		goto finish;
	}
	if (rotate_dependencies(render)) {
		result = XGF_DEP_LIST_ERR;
		goto finish;
	}
	*runtime = value;
	result = XGF_SLPTIME_OK;
finish:
	render->prev_index = render->curr_index;
	render->prev_ts = render->curr_ts;
	render->frame_count =
		render->frame_count == INT_MAX ? 0 : render->frame_count + 1;
	return result;
}
