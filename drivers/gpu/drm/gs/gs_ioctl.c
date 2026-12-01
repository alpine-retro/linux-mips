// SPDX-License-Identifier: GPL-2.0
/*
 * PlayStation 2 Graphics Synthesizer DRM ioctls
 *
 * Copyright (C) 2026 Fredrik Noring
 */

#include <linux/errno.h>
#include <linux/jiffies.h>
#include <linux/types.h>

#include <drm/drm_device.h>
#include <drm/drm_file.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_gem.h>
#include <drm/drm_ioctl.h>

#include <uapi/asm/gs.h>
#include <uapi/drm/gs_drm.h>

#include "gs_accel.h"
#include "gs_cmd.h"
#include "gs_drm.h"
#include "gs_gem.h"
#include "gs_vram.h"

/* Bytes per pixel for pitch arithmetic; zero for 4-bit pixel modes. */
static u32 gs_psm_bytes(enum gs_psm psm)
{
	switch (psm) {
	case gs_psm_ct32:
	case gs_psm_ct24:
	case gs_psm_gpu24:
	case gs_psm_z32:
	case gs_psm_z24:
		return 4;
	case gs_psm_ct16:
	case gs_psm_ct16s:
	case gs_psm_z16:
	case gs_psm_z16s:
		return 2;
	case gs_psm_t8:
	case gs_psm_t8h:
		return 1;
	default:
		return 0;
	}
}

static int gs_get_param_ioctl(struct drm_device *dev, void *data,
			      struct drm_file *file_priv)
{
	struct gs_device *gs = dev->dev_private;
	struct drm_gs_get_param *args = data;

	switch (args->param) {
	case DRM_GS_PARAM_VRAM_SIZE:
		args->value = GS_MEMORY_SIZE;
		return 0;
	case DRM_GS_PARAM_VRAM_FREE:
		args->value = gs_vram_free_size(&gs->vram);
		return 0;
	case DRM_GS_PARAM_NUM_PORTS:
		args->value = 2;
		return 0;
	case DRM_GS_PARAM_SCANOUT_WIDTH:
		args->value = gs->scanout ? gs->scanout->width : 0;
		return 0;
	case DRM_GS_PARAM_SCANOUT_HEIGHT:
		args->value = gs->scanout ? gs->scanout->height : 0;
		return 0;
	case DRM_GS_PARAM_SCANOUT_FOURCC:
		args->value = gs->scanout ? gs->scanout->format->format : 0;
		return 0;
	case DRM_GS_PARAM_VU1:
		args->value = 0;	/* VU1 submission not implemented */
		return 0;
	case DRM_GS_PARAM_SEQUENCE:
		args->value = READ_ONCE(gs->completed);
		return 0;
	case DRM_GS_PARAM_RENDER_SEQUENCE:
		args->value = READ_ONCE(gs->fence.completed);
		return 0;
	default:
		return -EINVAL;
	}
}

static int gs_wait_bo_ioctl(struct drm_device *dev, void *data,
			    struct drm_file *file_priv)
{
	struct drm_gs_wait_bo *args = data;
	struct drm_gem_object *obj;
	long ret;

	obj = drm_gem_object_lookup(file_priv, args->handle);
	if (!obj)
		return -ENOENT;

	ret = dma_resv_wait_timeout(obj->resv, DMA_RESV_USAGE_WRITE, true,
				    nsecs_to_jiffies(args->timeout_ns));
	drm_gem_object_put(obj);

	return ret > 0 ? 0 : -ETIMEDOUT;
}

static int gs_wait_seq_ioctl(struct drm_device *dev, void *data,
			     struct drm_file *file_priv)
{
	struct gs_device *gs = dev->dev_private;
	struct drm_gs_wait_seq *args = data;

	return gs_wait_sequence(gs, args->sequence, args->timeout_ns);
}

static int gs_bo_mark_ioctl(struct drm_device *dev, void *data,
			    struct drm_file *file_priv)
{
	struct drm_gs_bo_mark *args = data;
	struct drm_gem_object *obj;
	struct gs_gem_object *gs_obj;
	int err = 0;

	if (!args->flags ||
	    (args->flags & ~(DRM_GS_BO_GPU_RESIDENT | DRM_GS_BO_CPU_DIRTY)) ||
	    args->flags == (DRM_GS_BO_GPU_RESIDENT | DRM_GS_BO_CPU_DIRTY))
		return -EINVAL;

	obj = drm_gem_object_lookup(file_priv, args->handle);
	if (!obj)
		return -ENOENT;

	gs_obj = to_gs_gem_obj(obj);

	if (args->flags & DRM_GS_BO_GPU_RESIDENT)
		gs_obj->resident = true;
	else
		gs_obj->resident = false;

	drm_gem_object_put(obj);

	return err;
}

static int gs_resource_create_ioctl(struct drm_device *dev, void *data,
				    struct drm_file *file_priv)
{
	struct gs_device *gs = dev->dev_private;
	struct drm_gs_resource_create *args = data;
	struct drm_gem_object *obj;
	struct gs_gem_object *gs_obj;
	struct gs_vram_block *vram, *clut = NULL;
	enum gs_psm psm = args->psm;
	const u32 bpp = gs_psm_bytes(psm);
	u32 pitch, tbw, alloc_width, clut_width = 0, clut_height = 0;
	int err;

	if (args->flags & ~DRM_GS_RESOURCE_SCANOUT)
		return -EINVAL;

	if (!args->width || !args->height ||
	    args->width > 2048 || args->height > 2048)
		return -EINVAL;

	if (!gs_vram_pages(psm, args->width, args->height))
		return -EINVAL;

	if (bpp) {
		pitch = args->pitch ? args->pitch : args->width * bpp;
		if (pitch < args->width * bpp)
			return -EINVAL;
		tbw = args->tbw ? args->tbw :
			DIV_ROUND_UP(pitch, 64 * bpp);
	} else {
		/* 4-bit texture modes count 64 pixels per TBW unit. */
		pitch = args->pitch ? args->pitch :
			DIV_ROUND_UP(args->width, 2);
		tbw = args->tbw ? args->tbw :
			DIV_ROUND_UP(args->width, 64);
	}

	if (!tbw || tbw > 63)
		return -EINVAL;

	alloc_width = bpp ? tbw * 64 : args->width;

	if (args->clut_entries) {
		if (args->clut_psm != gs_psm_ct32 &&
		    args->clut_psm != gs_psm_ct16)
			return -EINVAL;
		if (!gs_vram_pages(args->clut_psm, 64, 1))
			return -EINVAL;
		clut_width = 64;
		clut_height = DIV_ROUND_UP(args->clut_entries, 64);
	}

	obj = drm_gem_object_lookup(file_priv, args->bo_handle);
	if (!obj)
		return -ENOENT;

	gs_obj = to_gs_gem_obj(obj);

	mutex_lock(&gs->submit_lock);

	if (gs_obj->res.valid) {
		/* A second bind must describe the same geometry. */
		if (gs_obj->res.psm != psm ||
		    gs_obj->res.width != args->width ||
		    gs_obj->res.height != args->height ||
		    gs_obj->res.tbw != tbw) {
			err = -EBUSY;
			goto out;
		}

		gs_obj->resident = !!(args->flags & DRM_GS_RESOURCE_SCANOUT);
		args->vram_offset = gs_vram_block_offset(gs_obj->vram);
		args->vram_size = gs_vram_block_size(gs_obj->vram);
		err = 0;
		goto out;
	}

	vram = gs_vram_alloc(&gs->vram, psm, alloc_width, args->height);
	if (IS_ERR(vram)) {
		err = PTR_ERR(vram);
		goto out;
	}

	if (clut_height) {
		clut = gs_vram_alloc(&gs->vram, args->clut_psm,
				     clut_width, clut_height);
		if (IS_ERR(clut)) {
			err = PTR_ERR(clut);
			gs_vram_free(&gs->vram, vram);
			goto out;
		}
	}

	gs_obj->vram = vram;
	gs_obj->pitch = pitch;
	gs_obj->resident = !!(args->flags & DRM_GS_RESOURCE_SCANOUT);
	gs_obj->res.valid = true;
	gs_obj->res.psm = psm;
	gs_obj->res.width = args->width;
	gs_obj->res.height = args->height;
	gs_obj->res.tbw = tbw;
	gs_obj->res.clut = clut;
	gs_obj->res.clut_psm = args->clut_psm;
	gs_obj->res.clut_entries = args->clut_entries;

	args->vram_offset = gs_vram_block_offset(vram);
	args->vram_size = gs_vram_block_size(vram);
	err = 0;

out:
	mutex_unlock(&gs->submit_lock);
	drm_gem_object_put(obj);
	return err;
}

static int gs_resource_destroy_ioctl(struct drm_device *dev, void *data,
				     struct drm_file *file_priv)
{
	struct gs_device *gs = dev->dev_private;
	struct drm_gs_resource_create *args = data;
	struct drm_gem_object *obj;
	struct gs_gem_object *gs_obj;
	int err = 0;

	obj = drm_gem_object_lookup(file_priv, args->bo_handle);
	if (!obj)
		return -ENOENT;

	gs_obj = to_gs_gem_obj(obj);

	mutex_lock(&gs->submit_lock);

	if (!gs_obj->res.valid) {
		err = -EINVAL;
		goto out;
	}

	/* The display engine may still be scanning out this buffer. */
	if (gs->scanout && gs->scanout->obj[0] == &gs_obj->base.base) {
		err = -EBUSY;
		goto out;
	}

	/* A pending display list may still address this block. */
	gs_wait_sequence(gs, READ_ONCE(gs->sequence), 0);

	gs_vram_free(&gs->vram, gs_obj->vram);
	gs_obj->vram = NULL;

	if (gs_obj->res.clut)
		gs_vram_free(&gs->vram, gs_obj->res.clut);

	gs_obj->res.clut = NULL;
	gs_obj->res.valid = false;

out:
	mutex_unlock(&gs->submit_lock);
	drm_gem_object_put(obj);
	return err;
}

static int gs_submit_ioctl(struct drm_device *dev, void *data,
			   struct drm_file *file_priv)
{
	struct gs_device *gs = dev->dev_private;
	struct drm_gs_submit *args = data;
	u32 sequence = 0;
	int err;

	if (args->flags & ~(DRM_GS_SUBMIT_SYNC | DRM_GS_SUBMIT_FENCE))
		return -EINVAL;

	err = gs_submit_commands(gs, file_priv, args->cmd_handle,
				 args->cmd_offset, args->cmd_qwords,
				 args->res_count,
				 (const u32 __user *)(unsigned long)args->res_handles,
				 args->target_handle, args->zbuf_handle,
				 args->flags, &sequence);
	if (err)
		return err;

	args->sequence = sequence;
	return 0;
}

static int gs_accel_ioctl(struct drm_device *dev, void *data,
			  struct drm_file *file_priv)
{
	struct gs_device *gs = dev->dev_private;
	struct drm_gs_accel *args = data;
	struct drm_gem_object *obj_ref, *src_ref = NULL;
	struct gs_gem_object *obj, *src = NULL;
	int err;

	if (args->flags)
		return -EINVAL;

	obj_ref = drm_gem_object_lookup(file_priv, args->bo_handle);
	if (!obj_ref)
		return -ENOENT;

	obj = to_gs_gem_obj(obj_ref);

	if (args->op == DRM_GS_OP_COPY) {
		src_ref = drm_gem_object_lookup(file_priv, args->src_handle);
		if (!src_ref) {
			err = -ENOENT;
			goto out;
		}
		src = to_gs_gem_obj(src_ref);
	}

	err = gs_accel_submit(gs, obj, src, args);

out:
	if (src_ref)
		drm_gem_object_put(src_ref);
	drm_gem_object_put(obj_ref);
	return err;
}

const struct drm_ioctl_desc gs_ioctls[] = {
	DRM_IOCTL_DEF_DRV(GS_GET_PARAM, gs_get_param_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(GS_WAIT_BO, gs_wait_bo_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(GS_SUBMIT, gs_submit_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(GS_RESOURCE_CREATE, gs_resource_create_ioctl,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(GS_RESOURCE_DESTROY, gs_resource_destroy_ioctl,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(GS_ACCEL, gs_accel_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(GS_WAIT_SEQ, gs_wait_seq_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(GS_BO_MARK, gs_bo_mark_ioctl, DRM_RENDER_ALLOW),
};
