// SPDX-License-Identifier: GPL-2.0
/*
 * PlayStation 2 Graphics Synthesizer two-dimensional acceleration
 *
 * Copyright (C) 2026 Fredrik Noring
 *
 * The Graphics Synthesizer cannot be mapped by the CPU, so every pixel that
 * user space draws is transported over the GIF (host to local) or the VIF1
 * (local to host).  This file implements the small set of operations an EXA
 * driver needs: solid fills, overlapping copies, uploads and downloads.
 */

#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/string.h>
#include <linux/types.h>

#include <drm/drm_device.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_shmem_helper.h>

#include <asm/mach-ps2/gif.h>
#include <asm/mach-ps2/gs-registers.h>

#include <uapi/asm/gif.h>
#include <uapi/asm/gs.h>
#include <uapi/drm/gs_drm.h>

#include "gs_accel.h"
#include "gs_cmd.h"
#include "gs_drm.h"
#include "gs_gem.h"
#include "gs_vram.h"

#define GS_ALPHA_ONE		0x80
#define GS_MAX_COORD		2047

#define VIF1_STAT		0x10003c00
#define VIF1_STAT_FDR		(1u << 23)
#define VIF1_STAT_BUSY		0x1f000000

#define DMAC_VIF1_CHCR		0x10009000
#define DMAC_VIF1_MADR		0x10009010
#define DMAC_VIF1_QWC		0x10009020

#define DMAC_CHCR_STR		(1u << 8)

/**
 * struct gs_pkg - GIF packet builder
 * @base: first quadword of the packet buffer
 * @p: next free quadword
 *
 * The packet buffer is shared with the scanout upload path, so it is
 * protected by gs->submit_lock and the previous DMA transfer is drained
 * before the buffer is rewritten. All these operations are synchronous.
 */
struct gs_pkg {
	union package *base;
	union package *p;
};

static u32 gs_cpp(enum gs_psm psm)
{
	return psm == gs_psm_ct16 ? 2 : 4;
}

/* TRXREG width must be a multiple of 2 for CT32 and 4 for CT16. */
static u32 gs_trx_align(enum gs_psm psm)
{
	return psm == gs_psm_ct16 ? 4 : 2;
}

/* A row of host transfer data must fill whole 16-byte quadwords. */
static u32 gs_row_align(enum gs_psm psm)
{
	return psm == gs_psm_ct16 ? 8 : 4;
}

static u32 gs_fbw_px(const struct gs_gem_object *obj)
{
	return obj->res.tbw * 64;
}

static bool gs_bound(const struct gs_gem_object *obj)
{
	return obj && obj->vram && obj->res.valid;
}

static bool gs_rect_ok(const struct gs_gem_object *obj,
		       s32 x, s32 y, u32 width, u32 height)
{
	if (!gs_bound(obj) || !width || !height || x < 0 || y < 0)
		return false;
	if ((u32)x + width > obj->res.width ||
	    (u32)y + height > obj->res.height)
		return false;
	if ((u32)x + width > GS_MAX_COORD ||
	    (u32)y + height > GS_MAX_COORD)
		return false;
	return true;
}

static int gs_pkg_begin(struct gs_device *gs, struct gs_pkg *pkg)
{
	mutex_lock(&gs->submit_lock);

	/* Never rewrite the buffer while the GIF is still reading it. */
	if (!gif_wait()) {
		mutex_unlock(&gs->submit_lock);
		return -ETIMEDOUT;
	}

	pkg->base = gs->package.buffer;
	pkg->p = pkg->base;
	return 0;
}

static int gs_pkg_commit(struct gs_device *gs, struct gs_pkg *pkg)
{
	int err;

	err = gs_kick_buffer(gs, pkg->base, pkg->p - pkg->base, true, NULL);
	mutex_unlock(&gs->submit_lock);

	return err;
}

static void gs_emit_ad(struct gs_pkg *pkg, u8 addr, union gif_reg data)
{
	pkg->p->gif.packed.ad.data = data;
	pkg->p->gif.packed.ad.addr = addr;
	pkg->p++;
}

static void gs_emit_tag(struct gs_pkg *pkg, u32 nloop, u32 flg, u32 nreg,
			u32 eop)
{
	pkg->p->gif.tag = (struct gif_tag) {
		.nloop = nloop,
		.eop = eop,
		.flg = flg,
		.nreg = nreg,
		.reg0 = flg == gif_packed_mode ? gif_reg_ad : 0,
	};
	pkg->p++;
}

static union gif_reg gs_frame(const struct gs_gem_object *obj)
{
	return (union gif_reg) {
		.frame_1 = {
			.fbp = gs_vram_block_page(obj->vram),
			.fbw = obj->res.tbw,
			.psm = obj->res.psm,
		},
	};
}

static union gif_reg gs_test_pass(void)
{
	return (union gif_reg) {
		.test_1 = {
			.zte = 1,
			.ztst = 1,	/* ZTST_PASS */
			.ate = 0,
			.date = 0,
			.datm = 0,
		},
	};
}

static int gs_solid(struct gs_device *gs, struct gs_gem_object *obj,
		    s32 x, s32 y, u32 width, u32 height, u32 color)
{
	struct gs_pkg pkg;
	int err;

	if (!gs_rect_ok(obj, x, y, width, height))
		return -EINVAL;

	/*
	 * A triangle strip covers the rectangle with four vertices. FRAME and
	 * ZBUF are rebound as well: a preceding three-dimensional submission
	 * may have left its own depth buffer bound, which a fill must not
	 * update.
	 */
	err = gs_pkg_begin(gs, &pkg);
	if (err)
		return err;

	gs_emit_tag(&pkg, 14, gif_packed_mode, 1, 1);

	gs_emit_ad(&pkg, gs_addr_prmodecont,
		   (union gif_reg) { .prmodecont = { .ac = 1 } });
	gs_emit_ad(&pkg, gs_addr_prim,
		   (union gif_reg) { .prim = { .prim = gs_trianglestrip } });
	gs_emit_ad(&pkg, gs_addr_test_1, gs_test_pass());
	gs_emit_ad(&pkg, gs_addr_frame_1, gs_frame(obj));
	gs_emit_ad(&pkg, gs_addr_frame_2, (union gif_reg) {
		.frame_2 = gs_frame(obj).frame_1 });
	gs_emit_ad(&pkg, gs_addr_zbuf_1,
		   (union gif_reg) { .zbuf = { .zmsk = 1 } });
	gs_emit_ad(&pkg, gs_addr_zbuf_2,
		   (union gif_reg) { .zbuf = { .zmsk = 1 } });
	gs_emit_ad(&pkg, gs_addr_xyoffset_1,
		   (union gif_reg) { .xyoffset_1 = { .ofx = 0, .ofy = 0 } });
	gs_emit_ad(&pkg, gs_addr_scissor_1,
		   (union gif_reg) {
			.scissor_1 = {
				.scax0 = x,
				.scay0 = y,
				.scax1 = min_t(u32, x + width, GS_MAX_COORD),
				.scay1 = min_t(u32, y + height, GS_MAX_COORD),
			},
		   });
	gs_emit_ad(&pkg, gs_addr_rgbaq,
		   (union gif_reg) {
			.rgbaq = {
				.r = color & 0xff,
				.g = (color >> 8) & 0xff,
				.b = (color >> 16) & 0xff,
				.a = (color & 0xff000000) ?
					(color >> 24) & 0xff : GS_ALPHA_ONE,
			},
		   });

	gs_emit_ad(&pkg, gs_addr_xyz2,
		   (union gif_reg) { .xyz2 = {
			.x = x * 16, .y = y * 16, .z = 0 } });
	gs_emit_ad(&pkg, gs_addr_xyz2,
		   (union gif_reg) { .xyz2 = {
			.x = (x + width) * 16, .y = y * 16, .z = 0 } });
	gs_emit_ad(&pkg, gs_addr_xyz2,
		   (union gif_reg) { .xyz2 = {
			.x = x * 16, .y = (y + height) * 16, .z = 0 } });
	gs_emit_ad(&pkg, gs_addr_xyz2,
		   (union gif_reg) { .xyz2 = {
			.x = (x + width) * 16, .y = (y + height) * 16, .z = 0 } });

	return gs_pkg_commit(gs, &pkg);
}

/**
 * gs_bitblt - copy an aligned rectangle between two GS local-memory buffers
 * @width: width in pixels, already aligned to the TRXREG requirement
 */
static int gs_bitblt(struct gs_device *gs,
		     struct gs_gem_object *dst, struct gs_gem_object *src,
		     s32 dx, s32 dy, s32 sx, s32 sy,
		     u32 width, u32 height, u32 dir)
{
	struct gs_pkg pkg;
	int err;

	err = gs_pkg_begin(gs, &pkg);
	if (err)
		return err;

	gs_emit_tag(&pkg, 4, gif_packed_mode, 1, 1);

	gs_emit_ad(&pkg, gs_addr_bitbltbuf,
		   (union gif_reg) {
			.bitbltbuf = {
				.dbp = gs_vram_block_block(dst->vram),
				.dbw = dst->res.tbw,
				.dpsm = dst->res.psm,
				.sbp = gs_vram_block_block(src->vram),
				.sbw = src->res.tbw,
				.spsm = src->res.psm,
			},
		   });
	gs_emit_ad(&pkg, gs_addr_trxpos,
		   (union gif_reg) {
			.trxpos = {
				.dir = dir,
				.dsax = dx,
				.dsay = dy,
				.ssax = sx,
				.ssay = sy,
			},
		   });
	gs_emit_ad(&pkg, gs_addr_trxreg,
		   (union gif_reg) { .trxreg = {
			.rrw = width, .rrh = height } });
	gs_emit_ad(&pkg, gs_addr_trxdir,
		   (union gif_reg) { .trxdir = {
			.xdir = gs_trxdir_local_to_local } });

	return gs_pkg_commit(gs, &pkg);
}

/*
 * For an overlapping copy the transfer must start at the corner opposite the
 * destination offset, so that source pixels are read before the destination
 * overwrites them.  The result is the TRXPOS DIR field value.
 */
static u32 gs_copy_dir(s32 dx, s32 dy)
{
	return (dy > 0 ? DRM_GS_COPY_LL_UR : DRM_GS_COPY_UL_LR) +
	       (dx > 0 ? DRM_GS_COPY_UR_LL : 0);
}

static int gs_copy(struct gs_device *gs,
		   struct gs_gem_object *dst, struct gs_gem_object *src,
		   s32 x, s32 y, s32 sx, s32 sy, u32 width, u32 height)
{
	const u32 align = gs_trx_align(dst->res.psm);
	const u32 dfbw = gs_fbw_px(dst);
	const u32 sfbw = gs_fbw_px(src);
	const u32 dir = gs_copy_dir(x - sx, y - sy);

	if (!gs_bound(dst) || !gs_bound(src) || !width || !height)
		return -EINVAL;

	if (dst->res.psm != src->res.psm)
		return -EINVAL;

	/*
	 * TRXREG cannot express a width that is not a multiple of the pixel
	 * group, and repeating the last columns in a second transfer would
	 * read source pixels that the first overlapping transfer already
	 * overwrote.  Odd widths therefore fall back to software.
	 */
	if (width & (align - 1))
		return -EINVAL;

	if (x < 0 || y < 0 || sx < 0 || sy < 0)
		return -EINVAL;
	if ((u32)x + width > min(dfbw, dst->res.width) ||
	    (u32)sx + width > min(sfbw, src->res.width))
		return -EINVAL;
	if ((u32)y + height > dst->res.height ||
	    (u32)sy + height > src->res.height)
		return -EINVAL;
	if ((u32)x + width > GS_MAX_COORD ||
	    (u32)y + height > GS_MAX_COORD)
		return -EINVAL;

	return gs_bitblt(gs, dst, src, x, y, sx, sy, width, height, dir);
}

static int gs_upload(struct gs_device *gs, struct gs_gem_object *obj,
		     s32 x, s32 y, s32 sx, s32 sy,
		     u32 width, u32 height)
{
	struct drm_gem_shmem_object *shmem = &obj->base;
	struct iosys_map map;
	const u32 psm = obj->res.psm;
	const u32 cpp = gs_cpp(psm);
	const u32 fbw = gs_fbw_px(obj);
	const u32 padw = ALIGN(width, gs_row_align(psm));
	const u32 rowbytes = padw * cpp;
	const u32 qwords = rowbytes / 16;
	u32 rows_per, rows, r;
	int err;

	if (!gs_rect_ok(obj, x, y, width, height))
		return -EINVAL;
	if (sx < 0 || sy < 0)
		return -EINVAL;
	if ((u32)x + padw > fbw)
		return -EINVAL;
	if ((u32)sx + padw > obj->pitch / cpp ||
	    (u32)sy + height > obj->res.height)
		return -EINVAL;

	if (qwords + 6 > gs->package.capacity)
		return -EINVAL;

	rows_per = (gs->package.capacity - 2) / (qwords + 6);
	if (!rows_per)
		rows_per = 1;

	err = shmem->base.funcs->vmap(&shmem->base, &map);
	if (err)
		return err;

	for (r = 0; r < height; r += rows) {
		union package *end_tag;
		struct gs_pkg pkg;
		u32 i;

		rows = min_t(u32, height - r, rows_per);

		err = gs_pkg_begin(gs, &pkg);
		if (err)
			break;

		{
			for (i = 0; i < rows; i++) {
				const u8 *src_row = (const u8 *)map.vaddr +
					(sy + r + i) * obj->pitch + sx * cpp;

				gs_emit_tag(&pkg, 4, gif_packed_mode, 1, 0);
				gs_emit_ad(&pkg, gs_addr_bitbltbuf,
					   (union gif_reg) {
					.bitbltbuf = {
						.dbp = gs_vram_block_block(
							obj->vram),
						.dbw = obj->res.tbw,
						.dpsm = psm,
						.sbp = 0,
						.sbw = obj->res.tbw,
						.spsm = psm,
					},
					});
				gs_emit_ad(&pkg, gs_addr_trxpos,
					   (union gif_reg) {
					.trxpos = {
						.dsax = x,
						.dsay = y + r + i,
					},
					});
				gs_emit_ad(&pkg, gs_addr_trxreg,
					   (union gif_reg) { .trxreg = {
						.rrw = padw, .rrh = 1 } });
				gs_emit_ad(&pkg, gs_addr_trxdir,
					   (union gif_reg) { .trxdir = {
						.xdir =
						gs_trxdir_host_to_local } });

				end_tag = pkg.p;
				gs_emit_tag(&pkg, qwords, gif_image_mode, 0, 0);
				memcpy(pkg.p, src_row, rowbytes);
				pkg.p += qwords;
			}
			end_tag->gif.tag.eop = 1;

			err = gs_pkg_commit(gs, &pkg);
		}
		if (err)
			break;
	}

	shmem->base.funcs->vunmap(&shmem->base, &map);
	return err;
}

static bool gs_poll_finish(void)
{
	unsigned long timeout = jiffies + msecs_to_jiffies(500);

	while (time_before(jiffies, timeout)) {
		if (gs_read_csr().finish) {
			GS_WRITE_CSR(.finish = 1);
			return true;
		}
		cpu_relax();
	}

	return false;
}

static int gs_vif1_receive(void *buffer, size_t bytes)
{
	unsigned long timeout;
	u32 stat;

	if (bytes & 0xf)
		return -EINVAL;

	timeout = jiffies + msecs_to_jiffies(1000);
	while ((__raw_readl((void __iomem *)VIF1_STAT) & VIF1_STAT_BUSY) &&
	       time_before(jiffies, timeout))
		cpu_relax();
	if (__raw_readl((void __iomem *)VIF1_STAT) & VIF1_STAT_BUSY)
		return -ETIMEDOUT;

	if (__raw_readl((void __iomem *)DMAC_VIF1_CHCR) & DMAC_CHCR_STR)
		return -EBUSY;

	__raw_writel(VIF1_STAT_FDR, (void __iomem *)VIF1_STAT);
	GS_WRITE_BUSDIR(.dir = 1);

	dma_cache_wback_inv((unsigned long)buffer, bytes);

	__raw_writel(virt_to_phys(buffer), (void __iomem *)DMAC_VIF1_MADR);
	__raw_writel(bytes / 16, (void __iomem *)DMAC_VIF1_QWC);
	__raw_writel(DMAC_CHCR_STR, (void __iomem *)DMAC_VIF1_CHCR);

	timeout = jiffies + msecs_to_jiffies(1000);
	while ((__raw_readl((void __iomem *)DMAC_VIF1_CHCR) & DMAC_CHCR_STR) &&
	       time_before(jiffies, timeout))
		cpu_relax();

	stat = __raw_readl((void __iomem *)DMAC_VIF1_CHCR);
	__raw_writel(0, (void __iomem *)DMAC_VIF1_CHCR);
	__raw_writel(0, (void __iomem *)VIF1_STAT);
	GS_WRITE_BUSDIR(.dir = 0);

	if (stat & DMAC_CHCR_STR)
		return -ETIMEDOUT;

	dma_cache_inv((unsigned long)buffer, bytes);
	return 0;
}

static int gs_download(struct gs_device *gs, struct gs_gem_object *obj,
		       s32 x, s32 y, s32 dx, s32 dy,
		       u32 width, u32 height)
{
	struct drm_gem_shmem_object *shmem = &obj->base;
	struct iosys_map map;
	const u32 psm = obj->res.psm;
	const u32 cpp = gs_cpp(psm);
	const u32 rowbytes = gs_fbw_px(obj) * cpp;
	u32 rows_per, rows, r;
	int err;

	if (!gs_rect_ok(obj, x, y, width, height))
		return -EINVAL;
	if (dx < 0 || dy < 0 ||
	    (u32)dx + width > obj->res.width ||
	    (u32)dy + height > obj->res.height)
		return -EINVAL;

	rows_per = (gs->package.capacity * 16) / rowbytes;
	if (!rows_per)
		return -EINVAL;

	err = shmem->base.funcs->vmap(&shmem->base, &map);
	if (err)
		return err;

	for (r = 0; r < height; r += rows) {
		struct gs_pkg pkg;
		u32 i;

		rows = min_t(u32, height - r, rows_per);

		err = gs_pkg_begin(gs, &pkg);
		if (err)
			break;

		gs_emit_tag(&pkg, 4, gif_packed_mode, 1, 1);
		gs_emit_ad(&pkg, gs_addr_bitbltbuf,
			   (union gif_reg) {
				.bitbltbuf = {
					.sbp = gs_vram_block_block(obj->vram),
					.sbw = obj->res.tbw,
					.spsm = psm,
					.dbp = 0,
					.dbw = obj->res.tbw,
					.dpsm = psm,
				},
			   });
		gs_emit_ad(&pkg, gs_addr_trxpos,
			   (union gif_reg) {
				.trxpos = {
					.ssax = 0,
					.ssay = y + r,
				},
			   });
		gs_emit_ad(&pkg, gs_addr_trxreg,
			   (union gif_reg) { .trxreg = {
				.rrw = gs_fbw_px(obj), .rrh = rows } });
		gs_emit_ad(&pkg, gs_addr_trxdir,
			   (union gif_reg) { .trxdir = {
				.xdir = gs_trxdir_local_to_host } });

		/* Arm FINISH before the transfer starts. */
		GS_WRITE_CSR(.finish = 1);

		err = gs_pkg_commit(gs, &pkg);
		if (err)
			break;

		if (!gs_poll_finish()) {
			err = -ETIMEDOUT;
			break;
		}

		err = gs_vif1_receive(gs->package.buffer, rows * rowbytes);
		if (err)
			break;

		for (i = 0; i < rows; i++) {
			const u8 *src = (const u8 *)gs->package.buffer +
				i * rowbytes + x * cpp;

			memcpy((u8 *)map.vaddr + (dy + r + i) * obj->pitch +
			       dx * cpp, src, width * cpp);
		}
	}

	shmem->base.funcs->vunmap(&shmem->base, &map);
	return err;
}

int gs_accel_submit(struct gs_device *gs, struct gs_gem_object *obj,
		    struct gs_gem_object *src, const struct drm_gs_accel *args)
{
	if (!gs || !obj)
		return -EINVAL;

	switch (args->op) {
	case DRM_GS_OP_SOLID:
		return gs_solid(gs, obj, args->x, args->y,
				args->width, args->height, args->color);
	case DRM_GS_OP_COPY:
		if (!src)
			return -EINVAL;
		return gs_copy(gs, obj, src, args->x, args->y,
			       args->src_x, args->src_y,
			       args->width, args->height);
	case DRM_GS_OP_UPLOAD:
		return gs_upload(gs, obj, args->x, args->y,
				 args->src_x, args->src_y,
				 args->width, args->height);
	case DRM_GS_OP_DOWNLOAD:
		return gs_download(gs, obj, args->x, args->y,
				   args->src_x, args->src_y,
				   args->width, args->height);
	default:
		return -EINVAL;
	}
}
