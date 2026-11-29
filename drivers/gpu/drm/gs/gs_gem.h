// SPDX-License-Identifier: GPL-2.0
/*
 * PlayStation 2 Graphics Synthesizer DRM resources
 *
 * Copyright (C) 2026 Fredrik Noring
 */

#ifndef GS_GEM_H
#define GS_GEM_H

#include <linux/iosys-map.h>
#include <linux/types.h>

#include <drm/drm_device.h>
#include <drm/drm_gem_shmem_helper.h>

#include <uapi/asm/gs.h>

#include "gs_vram.h"

struct drm_gem_object;

/**
 * struct gs_resource - user-space VRAM resource
 * @valid: resource has allocated GS local memory
 * @psm: pixel storage mode
 * @width: width in pixels
 * @height: height in pixels
 * @tbw: buffer width in 64-pixel units
 * @clut: optional GS local-memory block for the CLUT
 * @clut_psm: CLUT pixel storage mode
 * @clut_entries: number of CLUT entries
 */
struct gs_resource {
	bool valid;
	enum gs_psm psm;
	u32 width;
	u32 height;
	u32 tbw;
	struct gs_vram_block *clut;
	enum gs_psm clut_psm;
	u32 clut_entries;
};

/**
 * struct gs_gem_object - GEM buffer with an optional GS local-memory block
 * @base: shmem GEM object
 * @vram: GS local-memory block, one per bound buffer
 * @res: resource geometry and CLUT
 * @pitch: row stride in bytes of the bound buffer
 * @resident: GS local memory holds the authoritative contents, so plane
 *            updates must not upload the CPU mapping over it
 */
struct gs_gem_object {
	struct drm_gem_shmem_object base;
	struct gs_vram_block *vram;
	struct gs_resource res;
	u32 pitch;
	bool resident;
	struct iosys_map upload_map;	/* cached CPU mapping for uploads */
	bool upload_mapped;
};

static inline struct gs_gem_object *to_gs_gem_obj(struct drm_gem_object *obj)
{
	return container_of(obj, struct gs_gem_object, base.base);
}

/* Number of bytes per pixel for the pixel storage modes we can scan out. */
static inline u32 gs_psm_cpp(enum gs_psm psm)
{
	switch (psm) {
	case gs_psm_ct32:
	case gs_psm_ct24:
	case gs_psm_z32:
	case gs_psm_z24:
		return 4;
	case gs_psm_ct16:
	case gs_psm_ct16s:
	case gs_psm_z16:
	case gs_psm_z16s:
		return 2;
	default:
		return 0;
	}
}

/* Is this a pixel storage mode that FRAME can scan out or render into? */
static inline bool gs_psm_is_color(enum gs_psm psm)
{
	return psm == gs_psm_ct32 || psm == gs_psm_ct24 ||
	       psm == gs_psm_ct16 || psm == gs_psm_ct16s;
}

struct drm_gem_object *gs_gem_create_object(struct drm_device *dev, size_t size);

#endif /* GS_GEM_H */
