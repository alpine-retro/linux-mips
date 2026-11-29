/*
 * This file is subject to the terms and conditions of the GNU General Public
 * License.  See the file "COPYING" in the main directory of this archive
 * for more details.
 *
 * Copyright (C) 1996, 1998 by Ralf Baechle
 *
 * Multi-arch abstraction and asm macros for easier reading:
 * Copyright (C) 1996 David S. Miller (davem@davemloft.net)
 *
 * Further modifications to make this work:
 * Copyright (c) 1998 Harald Koerfgen
 */
#include <linux/export.h>
#include <asm/asm.h>
#include <asm/asmmacro.h>
#include <asm/errno.h>
#include <asm/fpregdef.h>
#include <asm/mipsregs.h>
#include <asm/asm-offsets.h>
#include <asm/regdef.h>

#define EX(a,b)							\
9:	a,##b;							\
	.section __ex_table,"a";				\
	PTR_WD	9b,fault;					\
	.previous

#define EX2(a,b)						\
9:	a,##b;							\
	.section __ex_table,"a";				\
	PTR_WD	9b,fault;					\
	PTR_WD	9b+4,fault;					\
	.previous

	.set	mips1

/*
 * Save a thread's fp context.
 */
LEAF(_save_fp)
EXPORT_SYMBOL(_save_fp)
	fpu_save_single a0, t1			# clobbers t1
	jr	ra
	END(_save_fp)

/*
 * Restore a thread's fp context.
 */
LEAF(_restore_fp)
	fpu_restore_single a0, t1		# clobbers t1
	jr	ra
	END(_restore_fp)

	.set	noreorder

/**
 * _save_fp_context() - save FP context from the FPU
 * @a0 - pointer to fpregs field of sigcontext
 * @a1 - pointer to fpc_csr field of sigcontext
 *
 * Save FP context, including the 32 FP data registers and the FP
 * control & status register, from the FPU to signal context.
 */
LEAF(_save_fp_context)
	.set	push
	.set	hardfloat
	li	v0, 0					# assume success
	cfc1	t1, fcr31
#ifdef CONFIG_CPU_R5900
	/*
	 * The R5900 FPU has 32 single-precision registers and no LDC1/SDC1,
	 * so store each even/odd pair with two 32-bit accesses.
	 */
	EX(swc1 $f0, 0(a0))
	EX(swc1 $f1, 4(a0))
	EX(swc1 $f2, 16(a0))
	EX(swc1 $f3, 20(a0))
	EX(swc1 $f4, 32(a0))
	EX(swc1 $f5, 36(a0))
	EX(swc1 $f6, 48(a0))
	EX(swc1 $f7, 52(a0))
	EX(swc1 $f8, 64(a0))
	EX(swc1 $f9, 68(a0))
	EX(swc1 $f10, 80(a0))
	EX(swc1 $f11, 84(a0))
	EX(swc1 $f12, 96(a0))
	EX(swc1 $f13, 100(a0))
	EX(swc1 $f14, 112(a0))
	EX(swc1 $f15, 116(a0))
	EX(swc1 $f16, 128(a0))
	EX(swc1 $f17, 132(a0))
	EX(swc1 $f18, 144(a0))
	EX(swc1 $f19, 148(a0))
	EX(swc1 $f20, 160(a0))
	EX(swc1 $f21, 164(a0))
	EX(swc1 $f22, 176(a0))
	EX(swc1 $f23, 180(a0))
	EX(swc1 $f24, 192(a0))
	EX(swc1 $f25, 196(a0))
	EX(swc1 $f26, 208(a0))
	EX(swc1 $f27, 212(a0))
	EX(swc1 $f28, 224(a0))
	EX(swc1 $f29, 228(a0))
	EX(swc1 $f30, 240(a0))
	EX(swc1 $f31, 244(a0))
#else
	EX2(s.d $f0, 0(a0))
	EX2(s.d $f2, 16(a0))
	EX2(s.d $f4, 32(a0))
	EX2(s.d $f6, 48(a0))
	EX2(s.d $f8, 64(a0))
	EX2(s.d $f10, 80(a0))
	EX2(s.d $f12, 96(a0))
	EX2(s.d $f14, 112(a0))
	EX2(s.d $f16, 128(a0))
	EX2(s.d $f18, 144(a0))
	EX2(s.d $f20, 160(a0))
	EX2(s.d $f22, 176(a0))
	EX2(s.d $f24, 192(a0))
	EX2(s.d $f26, 208(a0))
	EX2(s.d $f28, 224(a0))
	EX2(s.d $f30, 240(a0))
#endif
	jr	ra
	 EX(sw	t1, (a1))
	.set	pop
	END(_save_fp_context)

/**
 * _restore_fp_context() - restore FP context to the FPU
 * @a0 - pointer to fpregs field of sigcontext
 * @a1 - pointer to fpc_csr field of sigcontext
 *
 * Restore FP context, including the 32 FP data registers and the FP
 * control & status register, from signal context to the FPU.
 */
LEAF(_restore_fp_context)
	.set	push
	.set	hardfloat
	li	v0, 0					# assume success
	EX(lw t0, (a1))
#ifdef CONFIG_CPU_R5900
	EX(lwc1 $f0, 0(a0))
	EX(lwc1 $f1, 4(a0))
	EX(lwc1 $f2, 16(a0))
	EX(lwc1 $f3, 20(a0))
	EX(lwc1 $f4, 32(a0))
	EX(lwc1 $f5, 36(a0))
	EX(lwc1 $f6, 48(a0))
	EX(lwc1 $f7, 52(a0))
	EX(lwc1 $f8, 64(a0))
	EX(lwc1 $f9, 68(a0))
	EX(lwc1 $f10, 80(a0))
	EX(lwc1 $f11, 84(a0))
	EX(lwc1 $f12, 96(a0))
	EX(lwc1 $f13, 100(a0))
	EX(lwc1 $f14, 112(a0))
	EX(lwc1 $f15, 116(a0))
	EX(lwc1 $f16, 128(a0))
	EX(lwc1 $f17, 132(a0))
	EX(lwc1 $f18, 144(a0))
	EX(lwc1 $f19, 148(a0))
	EX(lwc1 $f20, 160(a0))
	EX(lwc1 $f21, 164(a0))
	EX(lwc1 $f22, 176(a0))
	EX(lwc1 $f23, 180(a0))
	EX(lwc1 $f24, 192(a0))
	EX(lwc1 $f25, 196(a0))
	EX(lwc1 $f26, 208(a0))
	EX(lwc1 $f27, 212(a0))
	EX(lwc1 $f28, 224(a0))
	EX(lwc1 $f29, 228(a0))
	EX(lwc1 $f30, 240(a0))
	EX(lwc1 $f31, 244(a0))
#else
	EX2(l.d $f0, 0(a0))
	EX2(l.d $f2, 16(a0))
	EX2(l.d $f4, 32(a0))
	EX2(l.d $f6, 48(a0))
	EX2(l.d $f8, 64(a0))
	EX2(l.d $f10, 80(a0))
	EX2(l.d $f12, 96(a0))
	EX2(l.d $f14, 112(a0))
	EX2(l.d $f16, 128(a0))
	EX2(l.d $f18, 144(a0))
	EX2(l.d $f20, 160(a0))
	EX2(l.d $f22, 176(a0))
	EX2(l.d $f24, 192(a0))
	EX2(l.d $f26, 208(a0))
	EX2(l.d $f28, 224(a0))
	EX2(l.d $f30, 240(a0))
#endif
	jr	ra
	 ctc1	t0, fcr31
	.set	pop
	END(_restore_fp_context)
	.set	reorder

	.type	fault, @function
	.ent	fault
fault:	li	v0, -EFAULT
	jr	ra
	.end	fault
