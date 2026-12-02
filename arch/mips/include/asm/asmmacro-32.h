/* SPDX-License-Identifier: GPL-2.0 */
/*
 * asmmacro.h: Assembler macros to make things easier to read.
 *
 * Copyright (C) 1996 David S. Miller (davem@davemloft.net)
 * Copyright (C) 1998, 1999, 2003 Ralf Baechle
 */
#ifndef _ASM_ASMMACRO_32_H
#define _ASM_ASMMACRO_32_H

#include <asm/asm-offsets.h>
#include <asm/regdef.h>
#include <asm/fpregdef.h>
#include <asm/mipsregs.h>

#ifdef CONFIG_CPU_HAS_64BIT_USER_GPRS
	.macro gprs_st reg offset
	.set push
	.set mips3
	sd	\reg, \offset
	.set pop
	.endm

	.macro gprs_ld reg offset
	.set push
	.set mips3
	ld	\reg, \offset
	.set pop
	.endm

#define GPRS_S	gprs_st
#define GPRS_L	gprs_ld
#else
#define GPRS_S	LONG_S
#define GPRS_L	LONG_L
#endif

#ifdef CONFIG_CPU_R5900
/*
 * Save/restore bits 127..64 of a GPR to/from the task's thread_struct.
 * \tmp must be a scratch register.
 */
	.macro	gprs_st_hi reg offset tmp
	.set push
	.set arch=r5900
	.set noat
	pcpyud	\tmp, \reg, \reg
	sd	\tmp, \offset
	.set pop
	.endm

	.macro	gprs_ld_hi reg offset tmp
	.set push
	.set arch=r5900
	.set noat
	ld	\tmp, \offset
	pcpyld	\reg, \tmp, \reg
	.set pop
	.endm
#endif

#ifdef CONFIG_CPU_R5900
	/*
	 * The R5900 FPU has 32 single-precision registers and does not
	 * implement the 64-bit COP1 loads/stores (LDC1/SDC1, also spelled
	 * L.D/S.D), so each even/odd register pair has to be moved with two
	 * 32-bit accesses.  The pair-packed layout matches the one used by
	 * the FPU emulator and by the o32 signal context.
	 */
	.macro	fpu_save_single thread tmp=t0
	.set push
	.set arch=r5900
	.set hardfloat
	cfc1	\tmp,  fcr31
	swc1	$f0,  THREAD_FPR0+0(\thread)
	swc1	$f1,  THREAD_FPR0+4(\thread)
	swc1	$f2,  THREAD_FPR2+0(\thread)
	swc1	$f3,  THREAD_FPR2+4(\thread)
	swc1	$f4,  THREAD_FPR4+0(\thread)
	swc1	$f5,  THREAD_FPR4+4(\thread)
	swc1	$f6,  THREAD_FPR6+0(\thread)
	swc1	$f7,  THREAD_FPR6+4(\thread)
	swc1	$f8,  THREAD_FPR8+0(\thread)
	swc1	$f9,  THREAD_FPR8+4(\thread)
	swc1	$f10, THREAD_FPR10+0(\thread)
	swc1	$f11, THREAD_FPR10+4(\thread)
	swc1	$f12, THREAD_FPR12+0(\thread)
	swc1	$f13, THREAD_FPR12+4(\thread)
	swc1	$f14, THREAD_FPR14+0(\thread)
	swc1	$f15, THREAD_FPR14+4(\thread)
	swc1	$f16, THREAD_FPR16+0(\thread)
	swc1	$f17, THREAD_FPR16+4(\thread)
	swc1	$f18, THREAD_FPR18+0(\thread)
	swc1	$f19, THREAD_FPR18+4(\thread)
	swc1	$f20, THREAD_FPR20+0(\thread)
	swc1	$f21, THREAD_FPR20+4(\thread)
	swc1	$f22, THREAD_FPR22+0(\thread)
	swc1	$f23, THREAD_FPR22+4(\thread)
	swc1	$f24, THREAD_FPR24+0(\thread)
	swc1	$f25, THREAD_FPR24+4(\thread)
	swc1	$f26, THREAD_FPR26+0(\thread)
	swc1	$f27, THREAD_FPR26+4(\thread)
	swc1	$f28, THREAD_FPR28+0(\thread)
	swc1	$f29, THREAD_FPR28+4(\thread)
	swc1	$f30, THREAD_FPR30+0(\thread)
	swc1	$f31, THREAD_FPR30+4(\thread)
	sw	\tmp, THREAD_FCR31(\thread)
	/*
	 * Save the R5900 accumulator.  $f0 has already been stored above,
	 * so it can be used as scratch: with $f0 == +0, MADD.S computes
	 * $f0 = ACC + 0 * 0 = ACC.  Mask FP exceptions while doing so,
	 * since an sNaN in ACC may otherwise signal invalid.
	 */
	li	t2, 0xfffff07f			# ~FPU_CSR_ALL_E
	and	t2, \tmp, t2
	ctc1	t2, fcr31
	mtc1	$0, $f0
	madd.s	$f0, $f0, $f0
	swc1	$f0, THREAD_FPU_ACC(\thread)
	ctc1	\tmp, fcr31
	.set pop
	.endm

	.macro	fpu_restore_single thread tmp=t0
	.set push
	.set arch=r5900
	.set hardfloat
	lw	\tmp, THREAD_FCR31(\thread)
	/*
	 * Reconstruct the R5900 accumulator before loading the FPU
	 * registers.  $f0 holds the saved ACC and $f1 is +0, so ADDA.S
	 * computes ACC = $f0 + $f1.  Mask FP exceptions around the
	 * accumulator write; both registers are overwritten by the context
	 * loads below.
	 */
	li	t2, 0xfffff07f			# ~FPU_CSR_ALL_E
	and	t2, \tmp, t2
	ctc1	t2, fcr31
	lwc1	$f0, THREAD_FPU_ACC(\thread)
	mtc1	$0, $f1
	adda.s	$f0, $f1
	lwc1	$f0,  THREAD_FPR0+0(\thread)
	lwc1	$f1,  THREAD_FPR0+4(\thread)
	lwc1	$f2,  THREAD_FPR2+0(\thread)
	lwc1	$f3,  THREAD_FPR2+4(\thread)
	lwc1	$f4,  THREAD_FPR4+0(\thread)
	lwc1	$f5,  THREAD_FPR4+4(\thread)
	lwc1	$f6,  THREAD_FPR6+0(\thread)
	lwc1	$f7,  THREAD_FPR6+4(\thread)
	lwc1	$f8,  THREAD_FPR8+0(\thread)
	lwc1	$f9,  THREAD_FPR8+4(\thread)
	lwc1	$f10, THREAD_FPR10+0(\thread)
	lwc1	$f11, THREAD_FPR10+4(\thread)
	lwc1	$f12, THREAD_FPR12+0(\thread)
	lwc1	$f13, THREAD_FPR12+4(\thread)
	lwc1	$f14, THREAD_FPR14+0(\thread)
	lwc1	$f15, THREAD_FPR14+4(\thread)
	lwc1	$f16, THREAD_FPR16+0(\thread)
	lwc1	$f17, THREAD_FPR16+4(\thread)
	lwc1	$f18, THREAD_FPR18+0(\thread)
	lwc1	$f19, THREAD_FPR18+4(\thread)
	lwc1	$f20, THREAD_FPR20+0(\thread)
	lwc1	$f21, THREAD_FPR20+4(\thread)
	lwc1	$f22, THREAD_FPR22+0(\thread)
	lwc1	$f23, THREAD_FPR22+4(\thread)
	lwc1	$f24, THREAD_FPR24+0(\thread)
	lwc1	$f25, THREAD_FPR24+4(\thread)
	lwc1	$f26, THREAD_FPR26+0(\thread)
	lwc1	$f27, THREAD_FPR26+4(\thread)
	lwc1	$f28, THREAD_FPR28+0(\thread)
	lwc1	$f29, THREAD_FPR28+4(\thread)
	lwc1	$f30, THREAD_FPR30+0(\thread)
	lwc1	$f31, THREAD_FPR30+4(\thread)
	ctc1	\tmp, fcr31
	.set pop
	.endm
#else
	.macro	fpu_save_single thread tmp=t0
	.set push
	.set hardfloat
	cfc1	\tmp,  fcr31
	s.d	$f0,  THREAD_FPR0(\thread)
	s.d	$f2,  THREAD_FPR2(\thread)
	s.d	$f4,  THREAD_FPR4(\thread)
	s.d	$f6,  THREAD_FPR6(\thread)
	s.d	$f8,  THREAD_FPR8(\thread)
	s.d	$f10, THREAD_FPR10(\thread)
	s.d	$f12, THREAD_FPR12(\thread)
	s.d	$f14, THREAD_FPR14(\thread)
	s.d	$f16, THREAD_FPR16(\thread)
	s.d	$f18, THREAD_FPR18(\thread)
	s.d	$f20, THREAD_FPR20(\thread)
	s.d	$f22, THREAD_FPR22(\thread)
	s.d	$f24, THREAD_FPR24(\thread)
	s.d	$f26, THREAD_FPR26(\thread)
	s.d	$f28, THREAD_FPR28(\thread)
	s.d	$f30, THREAD_FPR30(\thread)
	sw	\tmp, THREAD_FCR31(\thread)
	.set pop
	.endm

	.macro	fpu_restore_single thread tmp=t0
	.set push
	.set hardfloat
	lw	\tmp, THREAD_FCR31(\thread)
	l.d	$f0,  THREAD_FPR0(\thread)
	l.d	$f2,  THREAD_FPR2(\thread)
	l.d	$f4,  THREAD_FPR4(\thread)
	l.d	$f6,  THREAD_FPR6(\thread)
	l.d	$f8,  THREAD_FPR8(\thread)
	l.d	$f10, THREAD_FPR10(\thread)
	l.d	$f12, THREAD_FPR12(\thread)
	l.d	$f14, THREAD_FPR14(\thread)
	l.d	$f16, THREAD_FPR16(\thread)
	l.d	$f18, THREAD_FPR18(\thread)
	l.d	$f20, THREAD_FPR20(\thread)
	l.d	$f22, THREAD_FPR22(\thread)
	l.d	$f24, THREAD_FPR24(\thread)
	l.d	$f26, THREAD_FPR26(\thread)
	l.d	$f28, THREAD_FPR28(\thread)
	l.d	$f30, THREAD_FPR30(\thread)
	ctc1	\tmp, fcr31
	.set pop
	.endm
#endif

	.macro	cpu_save_nonscratch thread
	GPRS_S	s0, THREAD_REG16(\thread)
	GPRS_S	s1, THREAD_REG17(\thread)
	GPRS_S	s2, THREAD_REG18(\thread)
	GPRS_S	s3, THREAD_REG19(\thread)
	GPRS_S	s4, THREAD_REG20(\thread)
	GPRS_S	s5, THREAD_REG21(\thread)
	GPRS_S	s6, THREAD_REG22(\thread)
	GPRS_S	s7, THREAD_REG23(\thread)
	GPRS_S	sp, THREAD_REG29(\thread)
	GPRS_S	fp, THREAD_REG30(\thread)
#ifdef CONFIG_CPU_R5900
	gprs_st_hi s0, THREAD_REG16_HI(\thread), t0
	gprs_st_hi s1, THREAD_REG17_HI(\thread), t0
	gprs_st_hi s2, THREAD_REG18_HI(\thread), t0
	gprs_st_hi s3, THREAD_REG19_HI(\thread), t0
	gprs_st_hi s4, THREAD_REG20_HI(\thread), t0
	gprs_st_hi s5, THREAD_REG21_HI(\thread), t0
	gprs_st_hi s6, THREAD_REG22_HI(\thread), t0
	gprs_st_hi s7, THREAD_REG23_HI(\thread), t0
	gprs_st_hi fp, THREAD_REG30_HI(\thread), t0
#endif
	.endm

	.macro	cpu_restore_nonscratch thread
	GPRS_L	s0, THREAD_REG16(\thread)
	GPRS_L	s1, THREAD_REG17(\thread)
	GPRS_L	s2, THREAD_REG18(\thread)
	GPRS_L	s3, THREAD_REG19(\thread)
	GPRS_L	s4, THREAD_REG20(\thread)
	GPRS_L	s5, THREAD_REG21(\thread)
	GPRS_L	s6, THREAD_REG22(\thread)
	GPRS_L	s7, THREAD_REG23(\thread)
	GPRS_L	sp, THREAD_REG29(\thread)
	GPRS_L	fp, THREAD_REG30(\thread)
	GPRS_L	ra, THREAD_REG31(\thread)
#ifdef CONFIG_CPU_R5900
	gprs_ld_hi s0, THREAD_REG16_HI(\thread), t0
	gprs_ld_hi s1, THREAD_REG17_HI(\thread), t0
	gprs_ld_hi s2, THREAD_REG18_HI(\thread), t0
	gprs_ld_hi s3, THREAD_REG19_HI(\thread), t0
	gprs_ld_hi s4, THREAD_REG20_HI(\thread), t0
	gprs_ld_hi s5, THREAD_REG21_HI(\thread), t0
	gprs_ld_hi s6, THREAD_REG22_HI(\thread), t0
	gprs_ld_hi s7, THREAD_REG23_HI(\thread), t0
	gprs_ld_hi fp, THREAD_REG30_HI(\thread), t0
	/*
	 * The upper halves of the kernel stack pointer and return address
	 * are not user register state; make them deterministic instead of
	 * inheriting whatever the previous task left there.
	 */
	.set	push
	.set	arch=r5900
	.set	noat
	pcpyld	sp, $0, sp
	pcpyld	ra, $0, ra
	.set	pop
#endif
	.endm

#endif /* _ASM_ASMMACRO_32_H */
