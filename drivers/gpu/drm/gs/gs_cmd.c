// SPDX-License-Identifier: GPL-2.0
/*
 * PlayStation 2 Graphics Synthesizer validated command submission
 *
 * Copyright (C) 2026 Fredrik Noring
 *
 * User space may submit GIF display lists, but only display-list-safe GS
 * registers are accepted. FRAME/ZBUF and the PCRTC registers are driver
 * owned; resource addresses are patched in from kernel-private VRAM blocks.
 *
 * Submissions are pipelined: the display list is copied into one of a few
 * DMA command slots, handed to the GIF channel and reported by sequence
 * number, so that a client can build the next frame while the Graphics
 * Synthesizer still consumes the previous one.
 */

#include <linux/errno.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>
#include <linux/dma-resv.h>

#include <drm/drm_device.h>
#include <drm/drm_file.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_shmem_helper.h>

#include <asm/mach-ps2/gif.h>
#include <asm/mach-ps2/gs-registers.h>

#include <uapi/asm/gs.h>
#include <uapi/asm/gif.h>
#include <uapi/drm/gs_drm.h>

#include "gs_cmd.h"
#include "gs_drm.h"
#include "gs_fence.h"
#include "gs_gem.h"
#include "gs_transfer.h"
#include "gs_vram.h"

#define GS_ENV_QWORDS 5		/* one tag + FRAME_1, FRAME_2, ZBUF_1, ZBUF_2 */
#define GS_SUBMIT_SLOT_ORDER 6	/* 256 KiB per command slot */
#define GS_WAIT_POLL_MS 50	/* interrupt loss recovery poll interval */
#define GS_WAIT_TIMEOUT_MS 2000	/* default fence timeout */

struct gs_submit_ctx {
	struct gs_device *gs;
	struct gs_gem_object *res[GS_SUBMIT_MAX_RESOURCES];
	u32 res_count;

	struct gs_gem_object *target;
	struct gs_gem_object *zbuf;

	bool bitblt_valid;
	enum gs_psm dpsm;
	u32 dbw;
	bool trx_active;
	u32 trx_rrw;
	u32 trx_rrh;
	u32 trx_dsax;
	u32 trx_dsay;
	u32 trx_ssax;
	u32 trx_ssay;
	size_t trx_expected;
	size_t trx_sent;
	struct gs_gem_object *src_res;
	struct gs_gem_object *dst_res;
	bool dst_clut;
};

static u32 gs_psm_bpp(enum gs_psm psm)
{
	switch (psm) {
	case gs_psm_ct32:  return 32;
	case gs_psm_ct24:  return 24;
	case gs_psm_ct16:
	case gs_psm_ct16s: return 16;
	case gs_psm_t8:
	case gs_psm_t8h:   return 8;
	case gs_psm_t4:
	case gs_psm_t4hl:
	case gs_psm_t4hh:  return 4;
	default:           return 0;
	}
}

static bool gs_addr_allowed(u8 addr)
{
	if (addr >= gs_addr_prim && addr <= 0x0a)
		return true;
	if (addr >= 0x0c && addr <= 0x1c)
		return true;
	if (addr == 0x22)
		return true;
	if (addr >= 0x34 && addr <= 0x37)
		return true;
	if (addr == 0x3b || addr == 0x3d || addr == 0x3f)
		return true;
	if (addr >= 0x40 && addr <= 0x4b)
		return true;
	if (addr >= 0x50 && addr <= 0x54)
		return true;
	if (addr == 0x7f)	/* NOP */
		return true;

	/* FRAME_1/2 (0x4c-0x4d), ZBUF_1/2 (0x4e-0x4f) are driver owned. */
	return false;
}

static struct gs_gem_object *gs_slot(struct gs_submit_ctx *ctx, u32 slot)
{
	if (slot >= ctx->res_count)
		return NULL;
	return ctx->res[slot];
}

static int gs_patch_tex0(struct gs_submit_ctx *ctx, struct gs_tex0 *tex0)
{
	struct gs_gem_object *obj;
	u32 slot;

	if (!(tex0->tbp0 & GS_RES_MARK))
		return -EPERM;

	slot = tex0->tbp0 & GS_RES_SLOT_MASK;
	obj = gs_slot(ctx, slot);
	if (!obj || !obj->vram)
		return -EINVAL;

	if (!obj->res.valid)
		return -EINVAL;

	if (tex0->psm != obj->res.psm || tex0->tbw != obj->res.tbw)
		return -EINVAL;

	tex0->tbp0 = gs_vram_block_block(obj->vram);

	if (tex0->cbp & GS_RES_MARK_CLUT) {
		if (!obj->res.clut)
			return -EINVAL;
		if (tex0->cpsm != obj->res.clut_psm)
			return -EINVAL;
		tex0->cbp = gs_vram_block_block(obj->res.clut);
	} else if (tex0->cbp) {
		return -EPERM;
	}

	return 0;
}

static int gs_patch_bitbltbuf(struct gs_submit_ctx *ctx,
			      struct gs_bitbltbuf *b)
{
	ctx->src_res = NULL;
	ctx->dst_res = NULL;
	ctx->dst_clut = false;

	if (b->sbp & GS_RES_MARK) {
		u32 slot = b->sbp & GS_RES_SLOT_MASK;
		struct gs_gem_object *obj = gs_slot(ctx, slot);

		if (!obj || !obj->vram)
			return -EINVAL;
		if (b->spsm != obj->res.psm || b->sbw != obj->res.tbw)
			return -EINVAL;
		b->sbp = gs_vram_block_block(obj->vram);
		ctx->src_res = obj;
	} else if (b->sbp) {
		return -EPERM;
	}

	if (!gs_psm_bpp(b->dpsm) || !gs_psm_bpp(b->spsm))
		return -EINVAL;

	ctx->dpsm = b->dpsm;
	ctx->dbw = b->dbw;

	if (b->dbp & GS_RES_MARK) {
		u32 slot = b->dbp & GS_RES_SLOT_MASK;
		struct gs_gem_object *obj = gs_slot(ctx, slot);

		if (!obj || !obj->vram)
			return -EINVAL;
		if (!obj->res.valid)
			return -EINVAL;
		if (b->dpsm != obj->res.psm || b->dbw != obj->res.tbw)
			return -EINVAL;
		b->dbp = gs_vram_block_block(obj->vram);
		ctx->dst_res = obj;
	} else if (b->dbp & GS_RES_MARK_CLUT) {
		u32 slot = b->dbp & GS_RES_SLOT_MASK;
		struct gs_gem_object *obj = gs_slot(ctx, slot);

		if (!obj || !obj->res.clut)
			return -EINVAL;
		if (b->dpsm != obj->res.clut_psm)
			return -EINVAL;
		b->dbp = gs_vram_block_block(obj->res.clut);
		ctx->dst_res = obj;
		ctx->dst_clut = true;
	} else if (b->dbp) {
		return -EPERM;
	}

	ctx->bitblt_valid = true;
	return 0;
}

static int gs_check_trx_bounds(struct gs_submit_ctx *ctx, bool source)
{
	const u32 bpp = gs_psm_bpp(ctx->dpsm) / 8;

	if (ctx->dst_res) {
		if (ctx->dst_clut) {
			if ((size_t)ctx->trx_rrw * ctx->trx_rrh * bpp >
			    (size_t)ctx->dst_res->res.clut_entries * 4)
				return -EINVAL;
		} else if (ctx->trx_dsax + ctx->trx_rrw >
			   ctx->dst_res->res.width ||
			   ctx->trx_dsay + ctx->trx_rrh >
			   ctx->dst_res->res.height) {
			return -EINVAL;
		}
	}

	if (!source || !ctx->src_res)
		return 0;

	if (ctx->trx_ssax + ctx->trx_rrw > ctx->src_res->res.width ||
	    ctx->trx_ssay + ctx->trx_rrh > ctx->src_res->res.height)
		return -EINVAL;

	return 0;
}

static int gs_apply_register(struct gs_submit_ctx *ctx, u8 addr,
			     union gif_reg *reg)
{
	switch (addr) {
	case gs_addr_tex0_1:
	case gs_addr_tex0_2:
		return gs_patch_tex0(ctx, &reg->tex0);
	case gs_addr_bitbltbuf:
		return gs_patch_bitbltbuf(ctx, &reg->bitbltbuf);
	case gs_addr_trxpos:
		ctx->trx_dsax = reg->trxpos.dsax;
		ctx->trx_dsay = reg->trxpos.dsay;
		ctx->trx_ssax = reg->trxpos.ssax;
		ctx->trx_ssay = reg->trxpos.ssay;
		return 0;
	case gs_addr_trxreg:
		if (!ctx->bitblt_valid)
			return -EINVAL;
		ctx->trx_rrw = reg->trxreg.rrw;
		ctx->trx_rrh = reg->trxreg.rrh;
		ctx->trx_expected = (size_t)ctx->trx_rrw * ctx->trx_rrh *
				    gs_psm_bpp(ctx->dpsm) / 8;
		return 0;
	case gs_addr_trxdir:
		if (ctx->trx_active &&
		    ctx->trx_sent < ctx->trx_expected)
			return -EINVAL;
		switch (reg->trxdir.xdir) {
		case gs_trxdir_host_to_local:
			if (!ctx->bitblt_valid || !ctx->trx_rrw ||
			    !ctx->dst_res)
				return -EINVAL;
			if (gs_check_trx_bounds(ctx, false))
				return -EINVAL;
			ctx->trx_active = true;
			ctx->trx_sent = 0;
			return 0;
		case gs_trxdir_local_to_local:
			if (!ctx->bitblt_valid || !ctx->src_res ||
			    !ctx->dst_res)
				return -EINVAL;
			if (gs_check_trx_bounds(ctx, true))
				return -EINVAL;
			ctx->trx_active = false;
			return 0;
		case gs_trxdir_local_to_host:
			return -EOPNOTSUPP;
		case gs_trxdir_nil:
			return 0;
		default:
			return -EINVAL;
		}
	default:
		return 0;
	}
}

static int gs_check_addresses(struct gs_submit_ctx *ctx,
			      const union gif_data *data, u32 count)
{
	u32 i;

	for (i = 0; i < count; i++) {
		const u8 addr = data[i].packed.ad.addr;

		if (!gs_addr_allowed(addr))
			return -EPERM;
	}
	return 0;
}

static int gs_validate_packed(struct gs_submit_ctx *ctx,
			      union gif_data *data, u32 nloop, u32 nreg)
{
	const u32 count = nloop * nreg;
	int err = gs_check_addresses(ctx, data, count);
	u32 i;

	if (err)
		return err;

	for (i = 0; i < count; i++) {
		union gif_reg reg;

		memcpy(&reg, &data[i].packed.ad.data, sizeof(reg));
		err = gs_apply_register(ctx, data[i].packed.ad.addr, &reg);
		if (err)
			return err;
		memcpy(&data[i].packed.ad.data, &reg, sizeof(reg));
	}

	return 0;
}

static u32 gs_tag_reg(const struct gif_tag *tag, u32 i)
{
	switch (i) {
	case 0: return tag->reg0;
	case 1: return tag->reg1;
	case 2: return tag->reg2;
	case 3: return tag->reg3;
	case 4: return tag->reg4;
	case 5: return tag->reg5;
	case 6: return tag->reg6;
	case 7: return tag->reg7;
	case 8: return tag->reg8;
	case 9: return tag->reg9;
	case 10: return tag->reg10;
	case 11: return tag->reg11;
	case 12: return tag->reg12;
	case 13: return tag->reg13;
	case 14: return tag->reg14;
	default: return tag->reg15;
	}
}

static int gs_validate_reglist(struct gs_submit_ctx *ctx,
			       const struct gif_tag *tag,
			       union gif_data *data, u32 nloop)
{
	const u32 nreg = tag->nreg ? tag->nreg : 16;
	const u32 qwords = (nreg + 1) / 2;
	u32 loop, q;

	for (loop = 0; loop < nloop; loop++) {
		for (q = 0; q < qwords; q++) {
			union gif_data *d = &data[loop * qwords + q];
			u32 desc0 = gs_tag_reg(tag, 2 * q) & 0xf;
			u32 desc1 = 2 * q + 1 < nreg ?
				gs_tag_reg(tag, 2 * q + 1) & 0xf : 0xf;
			int err;

			if (desc0 != 0xf) {
				if (!gs_addr_allowed(desc0))
					return -EPERM;
				err = gs_apply_register(ctx, desc0,
							&d->reg.lo);
				if (err)
					return err;
			}
			if (desc1 != 0xf) {
				if (!gs_addr_allowed(desc1))
					return -EPERM;
				err = gs_apply_register(ctx, desc1,
							&d->reg.hi);
				if (err)
					return err;
			}
		}
	}

	return 0;
}

static int gs_validate_image(struct gs_submit_ctx *ctx, u32 nloop)
{
	if (!ctx->trx_active)
		return -EINVAL;

	ctx->trx_sent += (size_t)nloop * 16;
	return 0;
}

static u32 gs_packet_qwords(const union gif_data *buf, u32 available)
{
	struct gif_tag tag;
	u32 data_qwords;

	if (available < 1)
		return 0;

	memcpy(&tag, &buf[0], sizeof(tag));

	switch (tag.flg) {
	case gif_packed_mode:
		data_qwords = tag.nloop * (tag.nreg ? tag.nreg : 16);
		break;
	case gif_reglist_mode:
		data_qwords = tag.nloop *
			((tag.nreg ? tag.nreg : 16) + 1) / 2;
		break;
	case gif_image_mode:
		data_qwords = tag.nloop;
		break;
	default:
		return 0;
	}

	if (data_qwords > available - 1)
		return 0;

	return 1 + data_qwords;
}

static int gs_validate_commands(struct gs_submit_ctx *ctx,
				union gif_data *buf, u32 qwords)
{
	u32 i = 0;

	while (i < qwords) {
		struct gif_tag tag;
		u32 packet_qwords;
		int err;

		packet_qwords = gs_packet_qwords(&buf[i], qwords - i);
		if (!packet_qwords)
			return -EINVAL;

		memcpy(&tag, &buf[i], sizeof(tag));

		switch (tag.flg) {
		case gif_packed_mode:
			err = gs_validate_packed(ctx, &buf[i + 1], tag.nloop,
						 tag.nreg ? tag.nreg : 16);
			break;
		case gif_reglist_mode:
			err = gs_validate_reglist(ctx, &tag, &buf[i + 1],
						  tag.nloop);
			break;
		case gif_image_mode:
			err = gs_validate_image(ctx, tag.nloop);
			break;
		default:
			return -EINVAL;
		}

		if (err)
			return err;

		i += packet_qwords;
	}

	if (ctx->trx_active) {
		if (ctx->trx_sent < ctx->trx_expected)
			return -EINVAL;
		if (ctx->trx_sent - ctx->trx_expected > 16)
			return -EINVAL;
	}

	return 0;
}

static u8 gs_zbuf_psm(enum gs_psm psm)
{
	switch (psm) {
	case gs_psm_z32:	return 0;
	case gs_psm_z24:	return 1;
	case gs_psm_z16:	return 2;
	case gs_psm_z16s:	return 3;
	default:		return 0;
	}
}

/**
 * gs_target_info - FRAME geometry of the submission's render target
 * @ctx: submission context
 * @fbp: out, FRAME FBP page address
 * @fbw: out, FRAME FBW buffer width in 64-pixel units
 * @psm: out, FRAME PSM pixel storage mode
 *
 * Return: 0 on success, otherwise a negative error number
 */
static int gs_target_info(struct gs_submit_ctx *ctx, u32 *fbp, u32 *fbw,
			  enum gs_psm *psm)
{
	struct gs_gem_object *obj = ctx->target;

	*fbp = 0;
	*fbw = 0;
	*psm = gs_psm_ct32;

	if (obj) {
		if (!obj->vram || !obj->res.valid ||
		    !gs_psm_is_color(obj->res.psm))
			return -EINVAL;

		*fbp = gs_vram_block_page(obj->vram);
		*fbw = obj->res.tbw;
		*psm = obj->res.psm;
		return 0;
	}

	if (ctx->gs->scanout &&
	    !gs_fb_vram_info(ctx->gs->scanout, fbp, fbw, psm))
		return 0;

	/* Without a render target the display list draws to page zero. */
	return 0;
}

/**
 * gs_zbuf_info - ZBUF geometry of the submission's depth buffer
 * @ctx: submission context
 * @zbp: out, ZBUF ZBP page address
 * @zpsm: out, ZBUF PSM encoding
 * @zmsk: out, ZBUF ZMSK write mask
 *
 * Return: 0 on success, otherwise a negative error number
 */
static int gs_zbuf_info(struct gs_submit_ctx *ctx, u32 *zbp, u32 *zpsm,
			u32 *zmsk)
{
	struct gs_gem_object *obj = ctx->zbuf;
	enum gs_psm psm;

	*zbp = 0;
	*zpsm = 0;		/* gs_psm_z32 */
	*zmsk = 1;		/* no depth buffer */

	if (!obj)
		return 0;

	if (!obj->vram || !obj->res.valid)
		return -EINVAL;

	psm = obj->res.psm;
	switch (psm) {
	case gs_psm_z32:
	case gs_psm_z24:
	case gs_psm_z16:
	case gs_psm_z16s:
		break;
	default:
		return -EINVAL;
	}

	*zbp = gs_vram_block_page(obj->vram);
	*zpsm = gs_zbuf_psm(psm);
	*zmsk = 0;

	return 0;
}

static void gs_emit_env(struct gs_submit_ctx *ctx, union gif_data *env)
{
	u32 fbp, fbw, zbp, zpsm, zmsk;
	enum gs_psm psm;
	int err;

	memset(env, 0, sizeof(union gif_data) * GS_ENV_QWORDS);

	err = gs_target_info(ctx, &fbp, &fbw, &psm);
	if (err) {
		fbp = 0;
		fbw = 0;
		psm = gs_psm_ct32;
	}

	err = gs_zbuf_info(ctx, &zbp, &zpsm, &zmsk);
	if (err) {
		zbp = 0;
		zpsm = 0;
		zmsk = 1;
	}

	env[0].tag = (struct gif_tag) {
		.nloop = GS_ENV_QWORDS - 1,
		.flg = gif_packed_mode,
		.nreg = 1,
		.eop = 1,
	};
	env[1].packed.ad = (struct gif_packed_ad) {
		.addr = gs_addr_frame_1,
		.data.frame_1 = { .fbp = fbp, .fbw = fbw, .psm = psm },
	};
	env[2].packed.ad = (struct gif_packed_ad) {
		.addr = gs_addr_frame_2,
		.data.frame_2 = { .fbp = fbp, .fbw = fbw, .psm = psm },
	};
	env[3].packed.ad = (struct gif_packed_ad) {
		.addr = gs_addr_zbuf_1,
		.data.zbuf = { .zmsk = zmsk, .zbp = zbp, .psm = zpsm },
	};
	env[4].packed.ad = (struct gif_packed_ad) {
		.addr = gs_addr_zbuf_2,
		.data.zbuf = { .zmsk = zmsk, .zbp = zbp, .psm = zpsm },
	};
}

static u32 gs_chunk_qwords(const union gif_data *cmd, u32 qwords, u32 max)
{
	u32 chunk = 0;

	while (chunk < qwords) {
		u32 packet = gs_packet_qwords(&cmd[chunk], qwords - chunk);

		if (!packet || chunk + packet > max)
			break;

		chunk += packet;
	}

	return chunk;
}

/* Sequence numbers are compared with wrap-around in mind. */
static bool gs_seq_done(u32 completed, u32 sequence)
{
	return (s32)(completed - sequence) >= 0;
}

/**
 * gs_slot_get - acquire a command slot whose previous DMA kick has completed
 * @gs: driver device
 * @slot: out, the acquired slot
 *
 * Called with gs->submit_lock held; may sleep until a slot drains.
 *
 * Return: 0 on success, otherwise a negative error number
 */
static int gs_slot_get(struct gs_device *gs, struct gs_submit_slot **slot)
{
	struct gs_submit_slot *next = &gs->ring.slot[gs->ring.next];
	int err;

	if (next->sequence &&
	    !gs_seq_done(READ_ONCE(gs->completed), next->sequence)) {
		err = wait_event_interruptible(gs->submit_wq,
			gs_seq_done(READ_ONCE(gs->completed), next->sequence));
		if (err)
			return err;
	}

	gs->ring.next = (gs->ring.next + 1) % GS_SUBMIT_SLOTS;
	*slot = next;

	return 0;
}

/**
 * gs_kick_buffer - hand a display list to the GIF channel
 * @gs: driver device
 * @buffer: DMA-visible packet buffer
 * @qwords: number of quadwords to transfer
 * @sync: wait for the transfer to complete before returning
 * @sequence: out, sequence number assigned to the kick
 *
 * Every GIF transfer, asynchronous three-dimensional submission and
 * synchronous two-dimensional operation alike, is recorded in the kick FIFO
 * before the DMA engine starts, so that each completion interrupt accounts
 * for exactly one fence.
 *
 * Return: 0 on success, otherwise a negative error number
 */
int gs_kick_buffer(struct gs_device *gs, union package *buffer, u32 qwords,
		   bool sync, u32 *sequence)
{
	const u32 seq = gs->sequence + 1;
	unsigned long flags;
	u32 slot;
	int err;

	spin_lock_irqsave(&gs->kick.lock, flags);
	if (gs->kick.tail - gs->kick.head >= GS_SUBMIT_KICKS) {
		spin_unlock_irqrestore(&gs->kick.lock, flags);
		return -EBUSY;
	}
	slot = gs->kick.tail % GS_SUBMIT_KICKS;
	gs->kick.sequence[slot] = seq;
	gs->kick.stamp[slot] = jiffies;
	gs->kick.tail++;
	spin_unlock_irqrestore(&gs->kick.lock, flags);

	err = gif_submit_async((union gif_data *)buffer, qwords);
	spin_lock_irqsave(&gs->kick.lock, flags);
	if (err)
		gs->kick.tail--;
	else
		gs->kick.start++;
	spin_unlock_irqrestore(&gs->kick.lock, flags);
	if (err)
		return err;

	gs->sequence = seq;
	if (sequence)
		*sequence = seq;

	if (sync)
		return gs_wait_sequence(gs, seq, 0);

	return 0;
}

static int gs_kick(struct gs_device *gs, struct gs_submit_slot *slot,
		   u32 qwords, u32 *sequence)
{
	u32 seq;
	int err;

	err = gs_kick_buffer(gs, slot->buffer, qwords, false, &seq);
	if (err)
		return err;

	slot->sequence = seq;
	*sequence = seq;

	return 0;
}

static int gs_stream_commands(struct gs_submit_ctx *ctx,
			      const union gif_data *cmd, u32 qwords,
			      u32 *sequence)
{
	struct gs_device *gs = ctx->gs;
	bool env_sent = false;
	u32 done = 0;
	int err;

	while (done < qwords) {
		struct gs_submit_slot *slot;
		union gif_data *p;
		u32 used = 0, base;

		err = gs_slot_get(gs, &slot);
		if (err)
			return err;

		p = (union gif_data *)slot->buffer;

		/*
		 * Bind FRAME and ZBUF once, in a packet of its own at the
		 * start of the first slot.
		 */
		if (!env_sent) {
			gs_emit_env(ctx, p);
			used = GS_ENV_QWORDS;
			p += used;
			env_sent = true;
		}

		base = used;

		while (done < qwords) {
			u32 chunk = gs_chunk_qwords(&cmd[done], qwords - done,
						    slot->capacity - used);

			if (!chunk) {
				/*
				 * A single GIF packet that does not fit an
				 * empty slot cannot be split, as the DMAC
				 * would lose the packet boundaries.
				 */
				if (used == base)
					return -E2BIG;
				break;
			}

			memcpy(p, &cmd[done],
			       (size_t)chunk * sizeof(union gif_data));
			p += chunk;
			used += chunk;
			done += chunk;
		}

		err = gs_kick(gs, slot, used, sequence);
		if (err) {
			slot->sequence = 0;
			return err;
		}
	}

	return 0;
}

static void gs_ring_free(struct gs_device *gs)
{
	unsigned int i;

	for (i = 0; i < GS_SUBMIT_SLOTS; i++) {
		if (gs->ring.slot[i].buffer) {
			free_pages((unsigned long)gs->ring.slot[i].buffer,
				   gs->ring.order);
			gs->ring.slot[i].buffer = NULL;
		}
	}
}

/**
 * gs_ring_init - allocate the asynchronous command slot buffers
 * @gs: driver device
 *
 * Return: 0 on success, otherwise a negative error number
 */
int gs_ring_init(struct gs_device *gs)
{
	unsigned int order, i;

	for (order = GS_SUBMIT_SLOT_ORDER; ; order--) {
		gs->ring.order = order;

		for (i = 0; i < GS_SUBMIT_SLOTS; i++) {
			gs->ring.slot[i].buffer = (union package *)
				__get_free_pages(GFP_DMA | __GFP_NOWARN, order);
			if (!gs->ring.slot[i].buffer)
				break;
		}

		if (i == GS_SUBMIT_SLOTS)
			break;

		gs_ring_free(gs);
		if (order == 2)
			return -ENOMEM;
	}

	for (i = 0; i < GS_SUBMIT_SLOTS; i++) {
		gs->ring.slot[i].capacity =
			(PAGE_SIZE << order) / sizeof(union package);
		gs->ring.slot[i].sequence = 0;
	}

	return 0;
}

void gs_ring_fini(struct gs_device *gs)
{
	gs_ring_free(gs);
}

int gs_submit_init(struct gs_device *gs)
{
	mutex_init(&gs->submit_lock);
	init_waitqueue_head(&gs->submit_wq);
	spin_lock_init(&gs->kick.lock);
	gs->sequence = 0;
	gs->completed = 0;
	gs->kick.head = 0;
	gs->kick.start = 0;
	gs->kick.tail = 0;
	gs->ring.next = 0;

	return 0;
}

void gs_submit_fini(struct gs_device *gs)
{
}

/**
 * gs_dma_complete - retire the GIF DMA transfers that have finished
 * @gs: driver device
 *
 * Called from the DMA interrupt handler. Interrupts need not be one per kick,
 * because several transfers can finish before the handler runs, so the channel
 * state decides instead: transfers are serialised, hence the started kicks are
 * a prefix of the FIFO and every started kick but the one the engine is busy
 * with has completed.
 */
void gs_dma_complete(struct gs_device *gs)
{
	unsigned long flags;
	u32 limit, seq = 0;

	spin_lock_irqsave(&gs->kick.lock, flags);

	limit = gs->kick.start;
	if (gif_busy() && (s32)(limit - gs->kick.head) > 0)
		limit--;	/* the newest started kick is still running */

	while ((s32)(limit - gs->kick.head) > 0) {
		seq = gs->kick.sequence[gs->kick.head % GS_SUBMIT_KICKS];
		gs->kick.head++;
	}
	if (seq)
		WRITE_ONCE(gs->completed, seq);
	spin_unlock_irqrestore(&gs->kick.lock, flags);

	if (seq)
		wake_up_all(&gs->submit_wq);
}

/**
 * gs_dma_drain - recover from a lost completion interrupt
 * @gs: driver device
 *
 * Retires kicks that were submitted more than a second ago while the GIF
 * channel is idle. A kick that has not started yet cannot be that old,
 * because gs_kick_buffer() gives up on starting a transfer after one
 * second.
 */
static void gs_dma_drain(struct gs_device *gs)
{
	const unsigned long age = msecs_to_jiffies(1000);
	unsigned long flags;
	u32 seq = 0;

	spin_lock_irqsave(&gs->kick.lock, flags);
	while (gs->kick.head != gs->kick.tail) {
		const u32 slot = gs->kick.head % GS_SUBMIT_KICKS;

		if (time_before(jiffies, gs->kick.stamp[slot] + age))
			break;

		seq = gs->kick.sequence[slot];
		gs->kick.head++;
	}
	if (seq)
		WRITE_ONCE(gs->completed, seq);
	spin_unlock_irqrestore(&gs->kick.lock, flags);

	if (seq)
		wake_up_all(&gs->submit_wq);
}

/**
 * gs_wait_sequence - wait until a DMA kick sequence has completed
 * @gs: driver device
 * @sequence: sequence number to wait for
 * @timeout_ns: timeout in nanoseconds, 0 for the default timeout
 *
 * A lost interrupt is recovered when the GIF channel has drained, because
 * then all outstanding kicks have completed even if their interrupts were
 * not delivered.
 *
 * Return: 0 on success, -ETIMEDOUT on timeout, -ERESTARTSYS if interrupted
 */
int gs_wait_sequence(struct gs_device *gs, u32 sequence, u64 timeout_ns)
{
	const unsigned long timeout = timeout_ns ?
		nsecs_to_jiffies(timeout_ns) :
		msecs_to_jiffies(GS_WAIT_TIMEOUT_MS);
	const unsigned long deadline = jiffies + timeout;

	for (;;) {
		long ret;

		if (gs_seq_done(READ_ONCE(gs->completed), sequence))
			return 0;

		ret = wait_event_interruptible_timeout(gs->submit_wq,
			gs_seq_done(READ_ONCE(gs->completed), sequence),
			msecs_to_jiffies(GS_WAIT_POLL_MS));
		if (ret > 0)
			return 0;
		if (ret < 0)
			return -ERESTARTSYS;

		/*
		 * Timeout of one poll interval. A lost interrupt never
		 * advances the in-flight count, so the channel being idle is
		 * what tells us that the transfers have in fact finished.
		 */
		if (!gif_busy()) {
			gs_dma_drain(gs);
			continue;
		}

		if (time_after(jiffies, deadline))
			return -ETIMEDOUT;
	}
}

/**
 * gs_submit_render_fence - append FINISH and SIGNAL, publish the fence
 * @ctx: submission context
 *
 * FINISH drains the drawing pipeline and SIGNAL writes the submission
 * sequence to SIGLBLID.  The interrupt handler retires every fence up to
 * that identifier, so coalesced SIGNAL interrupts cannot lose a fence.
 *
 * The fence packet uses the driver's private staging buffer, which is
 * serialised by gs->submit_lock and remains valid until the DMA engine has
 * consumed it.
 *
 * Return: 0 on success, otherwise a negative error number
 */
static int gs_submit_render_fence(struct gs_submit_ctx *ctx)
{
	struct gs_device *gs = ctx->gs;
	struct dma_fence *fence;
	union package *package;
	u32 sequence, dma_sequence;
	int err, i;

	sequence = ++gs->fence.sequence;
	fence = gs_fence_create(gs, sequence);
	if (!fence)
		return -ENOMEM;

	if (ctx->target)
		dma_resv_add_fence(ctx->target->base.base.resv, fence,
				   DMA_RESV_USAGE_WRITE);
	if (ctx->zbuf)
		dma_resv_add_fence(ctx->zbuf->base.base.resv, fence,
				   DMA_RESV_USAGE_WRITE);
	for (i = 0; i < ctx->res_count; i++)
		dma_resv_add_fence(ctx->res[i]->base.base.resv, fence,
				   DMA_RESV_USAGE_READ);

	package = (union package *)gs->package.buffer;
	package[0].gif.tag = (struct gif_tag) {
		.nloop = 2,
		.eop = 1,
		.flg = gif_packed_mode,
		.nreg = 1,
		.reg0 = gif_reg_ad,
	};
	package[1].gif.packed.ad.addr = gs_addr_finish;
	package[1].gif.packed.ad.data = (union gif_reg) {
		.signal = { .id = 0, .mask = 0 }
	};
	package[2].gif.packed.ad.addr = gs_addr_signal;
	package[2].gif.packed.ad.data.signal.id = sequence;
	package[2].gif.packed.ad.data.signal.mask = 0xffffffff;

	err = gs_kick_buffer(gs, package, 3, false, &dma_sequence);
	if (err)
		gs_fence_abort(gs, fence, err);

	return err;
}

int gs_submit_commands(struct gs_device *gs, struct drm_file *file_priv,
		       u32 cmd_handle, u32 cmd_offset, u32 cmd_qwords,
		       u32 res_count, const u32 __user *res_handles,
		       u32 target_handle, u32 zbuf_handle, u32 flags,
		       u32 *sequence)
{
	struct gs_submit_ctx ctx = { .gs = gs };
	struct drm_gem_object *obj, *cmd_obj;
	struct gs_gem_object *gs_cmd;
	struct iosys_map iosys;
	u32 handles[GS_SUBMIT_MAX_RESOURCES];
	union gif_data *cmdbuf = NULL;
	union gif_data *buf;
	u32 last = gs->sequence;
	int err, i;

	if (flags & ~(DRM_GS_SUBMIT_SYNC | DRM_GS_SUBMIT_FENCE))
		return -EINVAL;

	if (res_count > GS_SUBMIT_MAX_RESOURCES)
		return -EINVAL;

	if (cmd_qwords == 0 || cmd_qwords > 0x40000)
		return -EINVAL;

	if (cmd_offset & 0xf)
		return -EINVAL;

	if (res_count) {
		if (!res_handles)
			return -EINVAL;
		if (copy_from_user(handles, res_handles,
				   sizeof(u32) * res_count))
			return -EFAULT;
	}

	mutex_lock(&gs->submit_lock);

	for (i = 0; i < res_count; i++) {
		obj = drm_gem_object_lookup(file_priv, handles[i]);
		if (!obj) {
			err = -ENOENT;
			goto out_put;
		}
		ctx.res[ctx.res_count] = to_gs_gem_obj(obj);
		ctx.res_count++;
		if (!ctx.res[ctx.res_count - 1]->res.valid) {
			err = -EINVAL;
			goto out_put;
		}
	}

	if (target_handle) {
		obj = drm_gem_object_lookup(file_priv, target_handle);
		if (!obj) {
			err = -ENOENT;
			goto out_put;
		}
		ctx.target = to_gs_gem_obj(obj);
	}

	if (zbuf_handle) {
		obj = drm_gem_object_lookup(file_priv, zbuf_handle);
		if (!obj) {
			err = -ENOENT;
			goto out_put;
		}
		ctx.zbuf = to_gs_gem_obj(obj);
	}

	cmd_obj = drm_gem_object_lookup(file_priv, cmd_handle);
	if (!cmd_obj) {
		err = -ENOENT;
		goto out_put;
	}

	if (cmd_obj->size < (size_t)cmd_offset + (size_t)cmd_qwords * 16) {
		err = -EINVAL;
		goto out_put_cmd;
	}

	gs_cmd = to_gs_gem_obj(cmd_obj);

	err = drm_gem_vmap(&gs_cmd->base.base, &iosys);
	if (err)
		goto out_put_cmd;

	/*
	 * Validation patches resource addresses into TEX0/BITBLTBUF fields.
	 * Work on a private copy so that the user's display list remains
	 * unmodified and can be submitted again.
	 */
	cmdbuf = vmalloc((size_t)cmd_qwords * sizeof(*cmdbuf));
	if (!cmdbuf) {
		err = -ENOMEM;
		goto out_unmap;
	}
	iosys_map_memcpy_from(cmdbuf, &iosys, cmd_offset,
			      (size_t)cmd_qwords * sizeof(*cmdbuf));
	buf = cmdbuf;

	err = gs_validate_commands(&ctx, buf, cmd_qwords);
	if (err)
		goto out_unmap;

	err = gs_stream_commands(&ctx, buf, cmd_qwords, &last);
	if (!err && (flags & DRM_GS_SUBMIT_FENCE))
		err = gs_submit_render_fence(&ctx);
	if (!err && (flags & DRM_GS_SUBMIT_SYNC))
		err = gs_wait_sequence(gs, last, 0);

	if (!err && sequence)
		*sequence = last;

out_unmap:
	vfree(cmdbuf);
	drm_gem_vunmap(&gs_cmd->base.base, &iosys);
out_put_cmd:
	drm_gem_object_put(cmd_obj);
out_put:
	mutex_unlock(&gs->submit_lock);

	if (ctx.target)
		drm_gem_object_put(&ctx.target->base.base);
	if (ctx.zbuf)
		drm_gem_object_put(&ctx.zbuf->base.base);
	for (i = 0; i < ctx.res_count; i++)
		drm_gem_object_put(&ctx.res[i]->base.base);

	return err;
}
