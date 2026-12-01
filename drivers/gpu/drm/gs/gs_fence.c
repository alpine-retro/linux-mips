// SPDX-License-Identifier: GPL-2.0
/*
 * PlayStation 2 Graphics Synthesizer render fences
 *
 * Copyright (C) 2026 Fredrik Noring
 *
 * A render fence completes when the GS executes the SIGNAL register packet
 * that the submit path appends after FINISH.  FINISH drains the drawing
 * pipeline; SIGNAL writes its identifier to SIGLBLID so that a single
 * interrupt can retire every fence up to that identifier, even when the GS
 * coalesces several packets into one interrupt.
 */

#include <linux/dma-fence.h>
#include <linux/dma-resv.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#include "gs_drm.h"
#include "gs_fence.h"

static const char *gs_fence_get_driver_name(struct dma_fence *fence)
{
	return "gs";
}

static const char *gs_fence_get_timeline_name(struct dma_fence *fence)
{
	return "render";
}

static void gs_fence_release(struct dma_fence *fence)
{
	kfree(container_of(fence, struct gs_fence, base));
}

static const struct dma_fence_ops gs_fence_ops = {
	.get_driver_name = gs_fence_get_driver_name,
	.get_timeline_name = gs_fence_get_timeline_name,
	.release = gs_fence_release,
};

int gs_fence_init(struct gs_device *gs)
{
	INIT_LIST_HEAD(&gs->fence.pending);
	spin_lock_init(&gs->fence.lock);
	gs->fence.context = dma_fence_context_alloc(1);
	gs->fence.sequence = 0;
	gs->fence.completed = 0;

	return 0;
}

/**
 * gs_fence_create - allocate and publish a render fence
 * @gs: driver device
 * @sequence: submission sequence written to SIGLBLID
 *
 * The returned fence owns one reference for the pending list.  Callers may
 * add it to GEM reservations, which take their own references.
 *
 * Return: fence on success, %NULL on allocation failure
 */
struct dma_fence *gs_fence_create(struct gs_device *gs, u32 sequence)
{
	struct gs_fence *fence;
	unsigned long flags;

	fence = kzalloc(sizeof(*fence), GFP_KERNEL);
	if (!fence)
		return NULL;

	dma_fence_init(&fence->base, &gs_fence_ops, &gs->fence.lock,
		       gs->fence.context, sequence);

	spin_lock_irqsave(&gs->fence.lock, flags);
	list_add_tail(&fence->node, &gs->fence.pending);
	spin_unlock_irqrestore(&gs->fence.lock, flags);

	return &fence->base;
}

static void gs_fence_retire(struct list_head *done, int error)
{
	struct gs_fence *fence, *next;

	list_for_each_entry_safe(fence, next, done, node) {
		list_del_init(&fence->node);
		if (error)
			dma_fence_set_error(&fence->base, error);
		dma_fence_signal(&fence->base);
		dma_fence_put(&fence->base);
	}
}

void gs_fence_abort(struct gs_device *gs, struct dma_fence *fence, int error)
{
	struct gs_fence *gs_fence = container_of(fence, struct gs_fence, base);
	unsigned long flags;

	spin_lock_irqsave(&gs->fence.lock, flags);
	if (!list_empty(&gs_fence->node))
		list_del_init(&gs_fence->node);
	spin_unlock_irqrestore(&gs->fence.lock, flags);

	dma_fence_set_error(fence, error);
	dma_fence_signal(fence);
	dma_fence_put(fence);
}

/**
 * gs_fence_signal_up_to - retire fences completed by a SIGNAL packet
 * @gs: driver device
 * @signal_id: identifier read from SIGLBLID.sigid
 *
 * Called from the GS SIGNAL interrupt.  SIGNAL packets are ordered with the
 * drawing stream, so every fence whose sequence is not greater than
 * @signal_id has completed.
 */
void gs_fence_signal_up_to(struct gs_device *gs, u32 signal_id)
{
	struct gs_fence *fence, *next;
	LIST_HEAD(done);
	unsigned long flags;

	spin_lock_irqsave(&gs->fence.lock, flags);
	if ((s32)(signal_id - gs->fence.completed) > 0)
		gs->fence.completed = signal_id;
	list_for_each_entry_safe(fence, next, &gs->fence.pending, node) {
		if ((s32)(fence->base.seqno - signal_id) > 0)
			break;
		list_move_tail(&fence->node, &done);
	}
	spin_unlock_irqrestore(&gs->fence.lock, flags);

	gs_fence_retire(&done, 0);
}

void gs_fence_fini(struct gs_device *gs)
{
	struct gs_fence *fence, *next;
	LIST_HEAD(done);
	unsigned long flags;

	spin_lock_irqsave(&gs->fence.lock, flags);
	list_for_each_entry_safe(fence, next, &gs->fence.pending, node)
		list_move_tail(&fence->node, &done);
	spin_unlock_irqrestore(&gs->fence.lock, flags);

	gs_fence_retire(&done, -ENODEV);
}
