/* SPDX-License-Identifier: GPL-2.0-only */
#include <asm/ds414j-smp4.h>
#include <linux/linkage.h>

	.section .rodata.ds414j_secondary_vector, "a"
	.balign 4
	.arm
	.globl ds414j_secondary_vector
ds414j_secondary_vector:
	b	.Lstart
	.org	ds414j_secondary_vector + DS414J_SECONDARY_TARGET
	.word	0			@ physical secondary_startup_arm, filled by CPU0
.Lstart:
	cpsid	if
	setend	le
	mrc	p15, 0, r3, c1, c0, 0	@ SCTLR
	tst	r3, #5			@ physical, uncached stores only
	bne	.Lpark
	mov	r0, #DS414J_SECONDARY_TRACE
	mrc	p15, 0, r1, c0, c0, 5	@ MPIDR
	mrc	p15, 0, r2, c0, c0, 0	@ MIDR
	str	r1, [r0, #4]
	str	r2, [r0, #8]
	str	r3, [r0, #12]
	dsb	sy
	mov	r2, #1
	str	r2, [r0]
	dsb	sy
	bic	r1, r1, #0xff000000
	movw	r2, #DS414J_CPU1_HWID
	cmp	r1, r2
	bne	.Lpark
	mov	r2, #2
	str	r2, [r0]
	dsb	sy
	mov	r0, #DS414J_SECONDARY_TARGET
	ldr	pc, [r0]
.Lpark:
	wfe
	b	.Lpark
	.globl ds414j_secondary_vector_end
ds414j_secondary_vector_end:
