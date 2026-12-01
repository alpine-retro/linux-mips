// SPDX-License-Identifier: GPL-2.0
/*
 * PlayStation 2 Graphics Synthesizer DRM device
 *
 * Copyright (C) 2020 Fredrik Noring
 */

#ifndef GS_DRM_H
#define GS_DRM_H

#include <drm/drm_device.h>
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_encoder.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_plane.h>
#include <linux/dma-fence.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/wait.h>

#include <uapi/asm/gif.h>

#include "gs_vram.h"

#define GIF_PACKAGE_TAG(package) ((package)++)->gif.tag = (struct gif_tag)
#define GIF_PACKAGE_REG(package) ((package)++)->gif.reg = (struct gif_data_reg)
#define GIF_PACKAGE_AD(package)  ((package)++)->gif.packed.ad = (struct gif_packed_ad)

union package {
	union gif_data gif;
};

/* Command slots that can be in flight at once. */
#define GS_SUBMIT_SLOTS		4
/* Outstanding DMA kicks tracked for completion. */
#define GS_SUBMIT_KICKS		16

/**
 * struct gs_submit_slot - DMA command buffer for asynchronous submission
 * @buffer: DMA-visible GIF packet buffer
 * @capacity: maximum number of 128-bit quadwords
 * @sequence: sequence of the DMA kick that last used the slot, 0 if free
 */
struct gs_submit_slot {
	union package *buffer;
	u32 capacity;
	u32 sequence;
};

/**
 * struct gs_fence - render completion fence
 * @base: DMA fence exposed through GEM reservations
 * @node: pending list linkage
 */
struct gs_fence {
	struct dma_fence base;
	struct list_head node;
};

/**
 * struct gs_device - driver specific structure
 * @dev: DRM device
 * @crtc: display CRTC
 * @plane: primary plane
 * @encoder: display encoder
 * @connector: display connector
 * @package: staging tags and data for synchronous operations
 * @package.capacity: maximum number of GIF packages in 16-byte units
 * @package.order: page order of the DMA package buffer
 * @package.buffer: DMA buffer for GIF packages
 * @ring: asynchronous submission slots
 * @ring.order: page order of each slot buffer
 * @ring.next: next slot to use
 * @vram: Graphics Synthesizer local memory allocator
 * @submit_lock: serialises command submission and VRAM binding
 * @sequence: last DMA kick sequence number
 * @completed: last DMA kick sequence number known to have completed
 * @submit_wq: waits for slot or sequence completion
 * @kick: FIFO of sequence numbers for the DMA kicks in flight
 * @kick.lock: protects the kick FIFO and @completed
 * @kick.stamp: submission time of each kick, for interrupt loss recovery
 * @kick.start: kicks the DMA engine has been given; because transfers are
 *	serialised, the started kicks are always a prefix of the FIFO
 * @scanout: framebuffer currently bound as FRAME by the driver
 */
struct gs_device {
	struct drm_device dev;

	struct drm_crtc crtc;
	struct drm_plane plane;
	struct drm_encoder encoder;
	struct drm_connector connector;

	struct {
		size_t capacity;
		unsigned int order;
		union package *buffer;
	} package;

	/* Separate DMA buffer for VIF1 local-to-host downloads.  It must not
	 * overlap the GIF packet buffer: VIF1 drains while GIF is still
	 * consuming the packet.
	 */
	struct {
		size_t capacity;
		unsigned int order;
		union package *buffer;
	} download;

	struct {
		struct gs_submit_slot slot[GS_SUBMIT_SLOTS];
		unsigned int order;
		unsigned int next;
	} ring;

	struct gs_vram vram;

	struct mutex submit_lock;
	u32 sequence;
	u32 completed;
	wait_queue_head_t submit_wq;

	struct {
		spinlock_t lock;
		u32 sequence[GS_SUBMIT_KICKS];
		unsigned long stamp[GS_SUBMIT_KICKS];
		u32 head;
		u32 start;
		u32 tail;
	} kick;

	struct {
		u64 context;
		u32 sequence;
		u32 completed;
		struct list_head pending;
		spinlock_t lock;
	} fence;

	struct drm_framebuffer *scanout;

	/* System-memory shadow handed to fbcon instead of the GEM vmap. */
	void *fbdev_shadow;
	unsigned long fbdev_shadow_size;
};

#endif /* GS_DRM_H */
