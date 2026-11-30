/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __ASM_ARM_DS414J_SMP2B_H
#define __ASM_ARM_DS414J_SMP2B_H

#include <linux/types.h>

#define SMP2B_CLK_BASE	0x904b0000
#define SMP2B_GPIO_BASE	0x90470000
#define SMP2B_PRIV_BASE	0xfff00000
#define SMP2B_GICD_BASE	0xfff01000
#define SMP2B_L2_BASE	0xfff10000

#define SMP2B_CPU(X)				\
	X(midr,  0, c0, c0, 0)			\
	X(mpidr, 0, c0, c0, 5)			\
	X(sctlr, 0, c1, c0, 0)			\
	X(actlr, 0, c1, c0, 1)			\
	X(vbar,  0, c12, c0, 0)			\
	X(cbar,  4, c15, c0, 0)

#define SMP2B_CLK(X)				\
	X(reset, 0x078)				\
	X(power, 0x02c)				\
	X(clock, 0x074)

#define SMP2B_GPIO(X) X(gpio, 0x034)

#define SMP2B_PRIV(X)				\
	X(scu_ctrl,   0x000)			\
	X(scu_config, 0x004)			\
	X(scu_power,  0x008)			\
	X(gicc_ctrl,  0x100)			\
	X(gicc_pmr,   0x104)			\
	X(gt_ctrl,    0x208)

#define SMP2B_GICD(X)				\
	X(gicd_ctrl,  0x000)			\
	X(gicd_typer, 0x004)

#define SMP2B_L2(X) X(l2_ctrl, 0x100)

struct smp2b_sample {
#define SMP2B_MEMBER(name, ...) u32 name;
	SMP2B_CPU(SMP2B_MEMBER)
	SMP2B_CLK(SMP2B_MEMBER)
	SMP2B_GPIO(SMP2B_MEMBER)
	SMP2B_PRIV(SMP2B_MEMBER)
	SMP2B_GICD(SMP2B_MEMBER)
	SMP2B_L2(SMP2B_MEMBER)
#undef SMP2B_MEMBER
	u32 cpsr, gt_hi, gt_lo;
	u32 ddr[9];
	bool private_valid, gt_valid, ddr_valid;
};

static inline void smp2b_read_cpu(struct smp2b_sample *s)
{
	asm volatile("mrs %0, cpsr" : "=r" (s->cpsr));
#define SMP2B_MRC(name, op1, crn, crm, op2) \
	asm volatile("mrc p15, " #op1 ", %0, " #crn ", " #crm ", " #op2 \
		     : "=r" (s->name));
	SMP2B_CPU(SMP2B_MRC)
#undef SMP2B_MRC
}

static inline bool smp2b_has_private(const struct smp2b_sample *s)
{
	return (s->cbar & 0xffffe000) == SMP2B_PRIV_BASE;
}

/* The upper word must agree on both sides of the lower word. */
#define SMP2B_READ_GT(s, read, base) do {				\
	unsigned int attempt;						\
									\
	for (attempt = 0; attempt < 4; attempt++) {			\
		(s)->gt_hi = read((base) + 0x204);			\
		(s)->gt_lo = read((base) + 0x200);			\
		if ((s)->gt_hi == read((base) + 0x204)) {		\
			(s)->gt_valid = true;				\
			break;						\
		}							\
	}								\
} while (0)

#endif
