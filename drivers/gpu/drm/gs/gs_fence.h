// SPDX-License-Identifier: GPL-2.0
/*
 * PlayStation 2 Graphics Synthesizer render fences
 *
 * Copyright (C) 2026 Fredrik Noring
 */

#ifndef GS_FENCE_H
#define GS_FENCE_H

#include <linux/dma-fence.h>
#include <linux/types.h>

struct gs_device;

int gs_fence_init(struct gs_device *gs);
void gs_fence_fini(struct gs_device *gs);

struct dma_fence *gs_fence_create(struct gs_device *gs, u32 sequence);
void gs_fence_abort(struct gs_device *gs, struct dma_fence *fence, int error);
void gs_fence_signal_up_to(struct gs_device *gs, u32 signal_id);

#endif /* GS_FENCE_H */
