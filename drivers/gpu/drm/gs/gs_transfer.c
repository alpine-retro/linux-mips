// SPDX-License-Identifier: GPL-2.0
/*
 * PlayStation 2 Graphics Synthesizer scanout uploads
 *
 * Copyright (C) 2026 Fredrik Noring
 */

#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/string.h>
#include <linux/types.h>

#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_print.h>

#include <asm/mach-ps2/gif.h>
#include <asm/mach-ps2/gs-registers.h>

#include <uapi/asm/gs.h>

#include "gs_cmd.h"
#include "gs_drm.h"
#include "gs_gem.h"
#include "gs_transfer.h"
#include "gs_vram.h"

#define GS_UPLOAD_MAX_QUADS 240

/**
 * gs_fourcc_to_psm - GS pixel storage mode for a DRM fourcc format
 * @fourcc: DRM fourcc format
 * @psm: resulting GS pixel storage mode
 *
 * Return: 0 on success, otherwise a negative error number
 */
int gs_fourcc_to_psm(u32 fourcc, enum gs_psm *psm)
{
	switch (fourcc) {
	case DRM_FORMAT_ABGR1555:
	case DRM_FORMAT_XBGR1555:
		*psm = gs_psm_ct16;
		return 0;
	case DRM_FORMAT_ABGR8888:
	case DRM_FORMAT_XBGR8888:
	case DRM_FORMAT_XRGB8888:	/* swizzled by gs_upload_fb() */
		*psm = gs_psm_ct32;
		return 0;
	default:
		return -EINVAL;
	}
}

static int gs_fb_psm(const struct drm_framebuffer *fb, enum gs_psm *psm)
{
	return gs_fourcc_to_psm(fb->format->format, psm);
}

static u32 gs_fb_bpp(const struct drm_framebuffer *fb)
{
	return fb->format->cpp[0] * 8;
}

/**
 * gs_fb_fbw - FRAME/DISPFB buffer width of a framebuffer
 * @fb: framebuffer
 * @psm: pixel storage mode
 *
 * GS measures the buffer width in 64-pixel units, independently of the pixel
 * size, so a 640-pixel CT16 buffer and a 640-pixel CT32 buffer have the same
 * FBW: the pitch divided by 64 pixels times the pixel size.
 *
 * Return: buffer width in 64-pixel units
 */
static u32 gs_fb_fbw(const struct drm_framebuffer *fb, enum gs_psm psm)
{
	const u32 cpp = gs_psm_cpp(psm);

	if (!cpp)
		return 0;

	return DIV_ROUND_UP(fb->pitches[0], GS_FB_PAGE_WIDTH * cpp);
}

/*
 * GS PSMCT32 stores A:B:G:R, which is DRM_FORMAT_ABGR8888. fbdev asks for
 * DRM_FORMAT_XRGB8888, so swap red and blue while uploading its console
 * buffer instead of exposing a BGR console.
 */
static bool gs_fb_swizzle_rb(const struct drm_framebuffer *fb)
{
	return fb->format->format == DRM_FORMAT_XRGB8888;
}

static void gs_swizzle_rb32(u8 *dst, const u8 *src, size_t len)
{
	size_t i;

	for (i = 0; i + 4 <= len; i += 4) {
		dst[i + 0] = src[i + 2];
		dst[i + 1] = src[i + 1];
		dst[i + 2] = src[i + 0];
		dst[i + 3] = 0xff;
	}
}

/**
 * gs_fb_width - TRXREG aligned upload width
 * @fb: framebuffer to upload
 * @psm: pixel storage mode
 *
 * TRXREG width must be a multiple of 2 for PSMCT32 and a multiple of 4 for
 * PSMCT16.
 *
 * Return: upload width in pixels
 */
static u32 gs_fb_width(const struct drm_framebuffer *fb, enum gs_psm psm)
{
	const u32 align = psm == gs_psm_ct16 ? 4 : 2;

	return fb->width & ~(align - 1);
}

/**
 * gs_fb_block - GS local-memory block for a framebuffer, optionally allocating
 * @gs: driver device
 * @fb: framebuffer
 * @psm: pixel storage mode
 * @alloc: allocate a block if the buffer has none yet
 *
 * A framebuffer is expected to have been bound with DRM_GS_RESOURCE_CREATE,
 * in which case its existing block is reused. Otherwise a block of the same
 * geometry is allocated on demand for scanout. Both cases leave exactly one
 * block per GEM object.
 *
 * Return: VRAM block, or %NULL if unavailable
 */
static struct gs_vram_block *gs_fb_block(struct gs_device *gs,
	struct drm_framebuffer *fb, enum gs_psm psm, bool alloc)
{
	struct gs_gem_object *obj = to_gs_gem_obj(fb->obj[0]);
	const u32 cpp = gs_psm_cpp(psm);
	const u32 fbw = gs_fb_fbw(fb, psm);
	const u32 width = fbw * GS_FB_PAGE_WIDTH;

	if (!cpp || !fbw)
		return NULL;

	if (obj->vram) {
		if (gs_vram_block_fits(obj->vram, psm, width, fb->height))
			return obj->vram;
		DRM_ERROR("VRAM block is too small for %ux%u PSM %u\n",
			  fb->width, fb->height, psm);
		return NULL;
	}

	if (!alloc)
		return NULL;

	obj->vram = gs_vram_alloc(&gs->vram, psm, width, fb->height);
	if (IS_ERR(obj->vram)) {
		struct gs_vram_block *block = obj->vram;

		obj->vram = NULL;
		DRM_ERROR("Failed to allocate %ux%u PSM %u VRAM\n",
			  fb->width, fb->height, psm);
		return ERR_CAST(block);
	}

	obj->pitch = fb->pitches[0];

	return obj->vram;
}

int gs_emit_upload(struct gs_device *gs,
	struct drm_framebuffer *fb, u32 y, u32 x, u32 width,
	const u8 *src, size_t len)
{
	union package *base = (union package *)gs->package.buffer;
	union package *package = base;
	struct gs_gem_object *obj = to_gs_gem_obj(fb->obj[0]);
	const u32 qwc = len / sizeof(base->gif);
	enum gs_psm psm;
	size_t i;

	if (gs_fb_psm(fb, &psm))
		return -EINVAL;

	if (!qwc || qwc > GS_UPLOAD_MAX_QUADS)
		return -EINVAL;

	GIF_PACKAGE_TAG(package) {
		.flg = gif_packed_mode,
		.reg0 = gif_reg_ad,
		.nreg = 1,
		.nloop = 4
	};
	GIF_PACKAGE_AD(package) {
		.addr = gs_addr_bitbltbuf,
		.data.bitbltbuf = {
			.dbp = gs_vram_block_block(obj->vram),
			.dbw = gs_fb_fbw(fb, psm),
			.dpsm = psm,
			.sbp = 0,
			.sbw = gs_fb_fbw(fb, psm),
			.spsm = psm
		}
	};
	GIF_PACKAGE_AD(package) {
		.addr = gs_addr_trxpos,
		.data.trxpos = {
			.dsax = x,
			.dsay = y
		}
	};
	GIF_PACKAGE_AD(package) {
		.addr = gs_addr_trxreg,
		.data.trxreg = {
			.rrw = width,
			.rrh = 1
		}
	};
	GIF_PACKAGE_AD(package) {
		.addr = gs_addr_trxdir,
		.data.trxdir = { .xdir = gs_trxdir_host_to_local }
	};

	GIF_PACKAGE_TAG(package) {
		.flg = gif_image_mode,
		.nloop = qwc,
		.eop = 1
	};

	for (i = 0; i < qwc; i++)
		memcpy(package[i].gif.image, src + i * sizeof(base->gif),
		       sizeof(base->gif));
	package += qwc;

	return gs_kick_buffer(gs, base, package - base, true, NULL);
}

/**
 * gs_upload_fb - upload a framebuffer's CPU mapping to GS local memory
 * @gs: driver device
 * @fb: framebuffer to upload
 *
 * Buffers marked %DRM_GS_BO_GPU_RESIDENT are skipped: their GS local-memory
 * contents are authoritative and uploading the CPU mapping would overwrite a
 * frame rendered by the Graphics Synthesizer.
 *
 * Return: 0 on success, otherwise a negative error number
 */


int gs_upload_fb(struct gs_device *gs, struct drm_framebuffer *fb,
		 const struct drm_rect *damage)
{
	struct gs_gem_object *obj;
	struct iosys_map map;
	const u8 *base = NULL;
	struct gs_vram_block *block;
	u32 width, height, bpp, rowbytes, x, y;
	u32 x0 = 0, x1, y0 = 0, y1;
	enum gs_psm psm;
	bool swizzle;
	u8 *tmp = NULL;
	int err;

	if (!gs || !fb || !fb->obj[0])
		return -EINVAL;

	err = gs_fb_psm(fb, &psm);
	if (err)
		return err;

	obj = to_gs_gem_obj(fb->obj[0]);

	if (obj->resident)
		return 0;

	block = gs_fb_block(gs, fb, psm, true);
	if (IS_ERR(block))
		return PTR_ERR(block);
	if (!block)
		return -EINVAL;

	bpp = gs_fb_bpp(fb);
	width = gs_fb_width(fb, psm);
	height = fb->height;
	rowbytes = width * bpp / 8;

	/*
	 * Keep the CPU mapping for the lifetime of the buffer: this port's
	 * kernel flushes the whole TLB on every vmap/vunmap, so mapping once
	 * per upload cripples the machine under fbcon traffic.
	 */
	if (!obj->upload_mapped) {
		err = drm_gem_vmap(&obj->base.base, &obj->upload_map);
		if (err)
			return err;
		obj->upload_mapped = true;
	}
	map = obj->upload_map;

	/*
	 * Prefer the direct-mapped pages over the vmap: vmalloc accesses from
	 * kernel threads are unreliable on this port, and fbcon traffic goes
	 * through this path.
	 */
	if (fb->obj[0]) {
		struct drm_gem_shmem_object *shmem =
			to_drm_gem_shmem_obj(fb->obj[0]);

		if (shmem->pages)
			base = page_address(shmem->pages[0]);
	}

	swizzle = gs_fb_swizzle_rb(fb);
	if (swizzle) {
		tmp = kmalloc(GS_UPLOAD_MAX_QUADS * 16, GFP_KERNEL);
		if (!tmp) {
			err = -ENOMEM;
			goto out_unmap;
		}
	}

	/* The GIF staging page is shared with validated submissions. */
	mutex_lock(&gs->submit_lock);

	x1 = rowbytes;
	y1 = height;

	/* Damage rectangles are in pixels; only the changed area is uploaded. */
	if (damage) {
		const int qword = 16 * bpp / 8;

		y0 = clamp_t(int, damage->y1, 0, height);
		y1 = clamp_t(int, damage->y2, 0, height);
		x0 = clamp_t(int, damage->x1, 0, width) * bpp / 8;
		x1 = clamp_t(int, damage->x2, 0, width) * bpp / 8;
		x0 &= ~(u32)(qword - 1);
		x1 &= ~(u32)(qword - 1);
	}

	for (y = y0; y < y1; y++) {
		const u8 *row = base + y * fb->pitches[0];

		for (x = x0; x < x1; x += GS_UPLOAD_MAX_QUADS * 16) {
			size_t len = min_t(size_t,
				GS_UPLOAD_MAX_QUADS * 16, x1 - x);

			/* Keep whole quadwords and whole pixels. */
			len &= ~(size_t)(16 * bpp / 8 - 1);
			if (!len)
				continue;

			if (swizzle) {
				gs_swizzle_rb32(tmp, row + x, len);
				err = gs_emit_upload(gs, fb, y, x * 8 / bpp,
						     len * 8 / bpp, tmp, len);
			} else {
				err = gs_emit_upload(gs, fb, y, x * 8 / bpp,
						     len * 8 / bpp, row + x, len);
			}
			if (err)
				goto out;
		}
	}

out:
	mutex_unlock(&gs->submit_lock);
out_unmap:
	kfree(tmp);
	return err;
}

/**
 * gs_fb_vram_info - VRAM geometry of a framebuffer for FRAME/DISPFB
 * @fb: framebuffer
 * @fbp: out, FRAME FBP page address
 * @fbw: out, FRAME FBW buffer width in 64-pixel units
 * @psm: out, FRAME PSM pixel storage mode
 *
 * Return: 0 on success, otherwise a negative error number
 */
int gs_fb_vram_info(struct drm_framebuffer *fb, u32 *fbp, u32 *fbw,
		    enum gs_psm *psm)
{
	struct gs_gem_object *obj;

	if (!fb || !fb->obj[0])
		return -EINVAL;

	obj = to_gs_gem_obj(fb->obj[0]);
	if (!obj->vram)
		return -EINVAL;

	if (gs_fb_psm(fb, psm))
		return -EINVAL;

	*fbp = gs_vram_block_page(obj->vram);
	*fbw = gs_fb_fbw(fb, *psm);

	return 0;
}



void gs_set_scanout(struct gs_device *gs, struct drm_framebuffer *fb)
{
	struct gs_gem_object *obj;
	enum gs_psm psm;
	u32 fbw;

	if (!gs || !fb || !fb->obj[0])
		return;

	if (gs_fb_psm(fb, &psm))
		return;

	obj = to_gs_gem_obj(fb->obj[0]);
	if (!obj->vram)
		return;

	fbw = gs_fb_fbw(fb, psm);


	/*
	 * Both display circuits are pointed at the same buffer: the loader
	 * leaves circuit 2 enabled in PMODE and that is the circuit which
	 * scans out reliably at this stage.
	 */
	GS_WRITE_DISPFB1(
		.fbp = gs_vram_block_page(obj->vram),
		.fbw = fbw,
		.psm = psm,
		.dbx = 0,
		.dby = 0
	);
	GS_WRITE_DISPFB2(
		.fbp = gs_vram_block_page(obj->vram),
		.fbw = fbw,
		.psm = psm,
		.dbx = 0,
		.dby = 0
	);
}
