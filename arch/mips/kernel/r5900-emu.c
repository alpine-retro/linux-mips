// SPDX-License-Identifier: GPL-2.0
/*
 * R5900 (Emotion Engine) instruction emulation.
 *
 * The R5900 implements a MIPS III subset without DMULT, DMULTU, DDIV, DDIVU,
 * LL, SC, LLD and SCD.  LL/SC are handled in traps.c; this file provides the
 * 64-bit multiply/divide and atomic 64-bit emulation.
 *
 * The R5900 HI/LO registers are 64 bits wide even though the 64-bit
 * multiply/divide instructions are missing, so their results can be written
 * with MTHI/MTLO and read back by unmodified MFHI/MFLO instructions.
 */

#include <linux/errno.h>
#include <linux/mm.h>
#include <linux/perf_event.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/types.h>
#include <linux/uaccess.h>

#include <asm/asm.h>
#include <asm/inst.h>
#include <asm/ptrace.h>
#include <asm/switch_to.h>
#include <asm/traps.h>

#define R5900_OPCODE	0xfc000000
#define R5900_RS	0x03e00000
#define R5900_RT	0x001f0000
#define R5900_FUNC	0x0000003f

#define R5900_DMULT	0x0000001c
#define R5900_DMULTU	0x0000001d
#define R5900_DDIV	0x0000001e
#define R5900_DDIVU	0x0000001f

#define R5900_LLD	0xd0000000
#define R5900_SCD	0xf0000000

/*
 * Write a 64-bit value to HI or LO.  The kernel is built for the o32 ABI, so
 * a 64-bit C value lives in a register pair and cannot be fed to MTHI/MTLO
 * directly.  Load it into one 64-bit GPR from its stack slot instead.
 */
static void r5900_write_hi_lo(u64 hi, u64 lo)
{
	__asm__ __volatile__(
		".set push\n\t"
		".set mips3\n\t"
		"ld\t$8, %0\n\t"
		"mthi\t$8\n\t"
		"ld\t$8, %1\n\t"
		"mtlo\t$8\n\t"
		".set pop"
		:
		: "m" (hi), "m" (lo)
		: "$8", "memory");
}

static u64 r5900_neg64(u64 val)
{
	u32 lo = (u32)val;
	u32 hi = (u32)(val >> 32);

	lo = ~lo + 1;
	hi = ~hi + (lo == 0);

	return ((u64)hi << 32) | lo;
}

/*
 * 64x64 -> 128 bit unsigned multiply using 32x32 -> 64 bit partial products.
 * Avoids __muldi3 and friends, which are not part of the kernel image.
 */
static void r5900_mulu64(u64 a, u64 b, u64 *phi, u64 *plo)
{
	u32 al = (u32)a, ah = (u32)(a >> 32);
	u32 bl = (u32)b, bh = (u32)(b >> 32);
	u64 p0 = (u64)al * bl;
	u64 p1 = (u64)al * bh;
	u64 p2 = (u64)ah * bl;
	u64 p3 = (u64)ah * bh;
	u64 mid = p1 + p2;
	u32 mid_carry = mid < p1;
	u64 lo = p0 + (mid << 32);
	u64 hi = p3 + (mid >> 32) + ((u64)mid_carry << 32) + (lo < p0);

	*phi = hi;
	*plo = lo;
}

/* Unsigned 64/64 divide using 32-bit limbs; no libgcc helpers. */
static void r5900_udiv64(u64 n, u64 d, u64 *pq, u64 *pr)
{
	u32 nl = (u32)n, nh = (u32)(n >> 32);
	u32 dl = (u32)d, dh = (u32)(d >> 32);
	u32 ql = 0, qh = 0;
	u32 rl = 0, rh = 0;
	int i;

	for (i = 63; i >= 0; i--) {
		u32 bit = i >= 32 ? (nh >> (i - 32)) & 1 : (nl >> i) & 1;
		u32 old_rl;

		rh = (rh << 1) | (rl >> 31);
		rl = (rl << 1) | bit;

		if (rh < dh || (rh == dh && rl < dl))
			continue;

		old_rl = rl;
		rl -= dl;
		rh -= dh + (old_rl < dl);

		if (i >= 32)
			qh |= 1u << (i - 32);
		else
			ql |= 1u << i;
	}

	*pq = ((u64)qh << 32) | ql;
	*pr = ((u64)rh << 32) | rl;
}

static int r5900_emulate_muldiv(struct pt_regs *regs, unsigned int opcode)
{
	unsigned int rs = (opcode & R5900_RS) >> 21;
	unsigned int rt = (opcode & R5900_RT) >> 16;
	u64 a = regs->regs[rs];
	u64 b = regs->regs[rt];
	u64 hi, lo;

	switch (opcode & R5900_FUNC) {
	case R5900_DMULTU:
		r5900_mulu64(a, b, &hi, &lo);
		break;
	case R5900_DMULT: {
		u64 ua, ub;
		bool neg;

		neg = ((s64)a < 0) != ((s64)b < 0);
		ua = (s64)a < 0 ? r5900_neg64(a) : a;
		ub = (s64)b < 0 ? r5900_neg64(b) : b;
		r5900_mulu64(ua, ub, &hi, &lo);
		if (neg) {
			lo = r5900_neg64(lo);
			hi = ~hi + (lo == 0);
		}
		break;
	}
	case R5900_DDIVU:
		if (b == 0) {
			hi = a;
			lo = ~0ULL;
		} else {
			r5900_udiv64(a, b, &lo, &hi);
		}
		break;
	case R5900_DDIV: {
		u64 ua, ub, q, r;
		bool neg_q, neg_r;

		if (b == 0) {
			hi = a;
			lo = ~0ULL;
			break;
		}
		neg_q = ((s64)a < 0) != ((s64)b < 0);
		neg_r = (s64)a < 0;
		ua = (s64)a < 0 ? r5900_neg64(a) : a;
		ub = (s64)b < 0 ? r5900_neg64(b) : b;
		r5900_udiv64(ua, ub, &q, &r);
		lo = neg_q ? r5900_neg64(q) : q;
		hi = neg_r ? r5900_neg64(r) : r;
		break;
	}
	default:
		return -1;
	}

	r5900_write_hi_lo(hi, lo);
	regs->hi = hi;
	regs->lo = lo;

	return 0;
}

/*
 * Make sure the user page is resident and, for stores, writable before
 * entering the non-preemptible part of the LL/SC emulation.
 */
static int r5900_prefault(void __user *addr, bool write)
{
	struct page *page;
	int ret;

	ret = get_user_pages_fast((unsigned long)addr, 1,
				  write ? FOLL_WRITE : 0, &page);
	if (ret < 0)
		return ret;
	if (ret != 1)
		return -EFAULT;

	put_page(page);
	return 0;
}

static int r5900_emulate_lld(struct pt_regs *regs, unsigned int opcode)
{
	unsigned int rt = (opcode & R5900_RT) >> 16;
	unsigned long base = (unsigned long)regs->regs[(opcode & R5900_RS) >> 21];
	long offset = (s16)opcode;
	u64 __user *vaddr = (u64 __user *)(base + offset);
	u64 value;
	int ret;

	if ((unsigned long)vaddr & 7)
		return SIGBUS;

	ret = r5900_prefault((void __user *)vaddr, false);
	if (ret)
		return SIGSEGV;

	pagefault_disable();
	preempt_disable();

	if (__get_user(value, vaddr)) {
		preempt_enable();
		pagefault_enable();
		return SIGSEGV;
	}

	ll_bit = 1;
	ll_task = current;
	ll_addr = (unsigned long)vaddr;

	preempt_enable();
	pagefault_enable();

	regs->regs[rt] = value;

	return 0;
}

static int r5900_emulate_scd(struct pt_regs *regs, unsigned int opcode)
{
	unsigned int rt = (opcode & R5900_RT) >> 16;
	unsigned long base = (unsigned long)regs->regs[(opcode & R5900_RS) >> 21];
	long offset = (s16)opcode;
	u64 __user *vaddr = (u64 __user *)(base + offset);
	u64 value;
	int ret;

	if ((unsigned long)vaddr & 7)
		return SIGBUS;

	ret = r5900_prefault((void __user *)vaddr, true);
	if (ret)
		return SIGSEGV;

	value = regs->regs[rt];

	pagefault_disable();
	preempt_disable();

	if (!ll_bit || ll_task != current || ll_addr != (unsigned long)vaddr) {
		ll_bit = 0;
		ll_task = NULL;
		ll_addr = 0;
		regs->regs[rt] = 0;
		preempt_enable();
		pagefault_enable();
		return 0;
	}

	ll_bit = 0;
	ll_task = NULL;
	ll_addr = 0;

	ret = __put_user(value, vaddr);
	regs->regs[rt] = ret ? 0 : 1;

	preempt_enable();
	pagefault_enable();

	return ret ? SIGSEGV : 0;
}

int r5900_emulate_ri(struct pt_regs *regs, unsigned int opcode)
{
	if ((opcode & R5900_OPCODE) == 0) {
		switch (opcode & R5900_FUNC) {
		case R5900_DMULT:
		case R5900_DMULTU:
		case R5900_DDIV:
		case R5900_DDIVU:
			perf_sw_event(PERF_COUNT_SW_EMULATION_FAULTS,
				      1, regs, 0);
			return r5900_emulate_muldiv(regs, opcode);
		}
	}

	if ((opcode & R5900_OPCODE) == R5900_LLD) {
		perf_sw_event(PERF_COUNT_SW_EMULATION_FAULTS, 1, regs, 0);
		return r5900_emulate_lld(regs, opcode);
	}

	if ((opcode & R5900_OPCODE) == R5900_SCD) {
		perf_sw_event(PERF_COUNT_SW_EMULATION_FAULTS, 1, regs, 0);
		return r5900_emulate_scd(regs, opcode);
	}

	return -1;
}
