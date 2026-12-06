/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __ASM_ARM_DS414J_BOOT_DIAGNOSTICS_H
#define __ASM_ARM_DS414J_BOOT_DIAGNOSTICS_H

#include <linux/types.h>

#include <asm/comcerto2000.h>

#define BOOT_DIAG_CPU(X)				\
	X(midr,  0, c0, c0, 0)			\
	X(mpidr, 0, c0, c0, 5)			\
	X(sctlr, 0, c1, c0, 0)			\
	X(actlr, 0, c1, c0, 1)			\
	X(vbar,  0, c12, c0, 0)			\
	X(cbar,  4, c15, c0, 0)

#define BOOT_DIAG_CLK(X)				\
	X(reset, 0x078)				\
	X(power, 0x02c)				\
	X(clock, 0x074)

#define BOOT_DIAG_GPIO(X) X(gpio, 0x034)

#define BOOT_DIAG_PRIV(X)				\
	X(scu_ctrl,   0x000)			\
	X(scu_config, 0x004)			\
	X(scu_power,  0x008)			\
	X(gicc_ctrl,  0x100)			\
	X(gicc_pmr,   0x104)			\
	X(gt_ctrl,    0x208)

#define BOOT_DIAG_GICD(X)				\
	X(gicd_ctrl,  0x000)			\
	X(gicd_typer, 0x004)

#define BOOT_DIAG_L2(X) X(l2_ctrl, 0x100)

struct boot_diag_sample {
#define BOOT_DIAG_MEMBER(name, ...) u32 name;
	BOOT_DIAG_CPU(BOOT_DIAG_MEMBER)
	BOOT_DIAG_CLK(BOOT_DIAG_MEMBER)
	BOOT_DIAG_GPIO(BOOT_DIAG_MEMBER)
	BOOT_DIAG_PRIV(BOOT_DIAG_MEMBER)
	BOOT_DIAG_GICD(BOOT_DIAG_MEMBER)
	BOOT_DIAG_L2(BOOT_DIAG_MEMBER)
#undef BOOT_DIAG_MEMBER
	u32 cpsr, gt_hi, gt_lo;
	u32 ddr[9];
	bool private_valid, gt_valid, ddr_valid;
};

static inline void boot_diag_read_cpu(struct boot_diag_sample *s)
{
	asm volatile("mrs %0, cpsr" : "=r" (s->cpsr));
#define BOOT_DIAG_MRC(name, op1, crn, crm, op2) \
	asm volatile("mrc p15, " #op1 ", %0, " #crn ", " #crm ", " #op2 \
		     : "=r" (s->name));
	BOOT_DIAG_CPU(BOOT_DIAG_MRC)
#undef BOOT_DIAG_MRC
}

static inline bool boot_diag_has_private(const struct boot_diag_sample *s)
{
	return (s->cbar & 0xffffe000) == COMCERTO_PRIV_BASE;
}

/* The upper word must agree on both sides of the lower word. */
#define BOOT_DIAG_READ_GT(s, read, base) do {				\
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
