/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __ASM_ARM_DS414J_SMP4_H
#define __ASM_ARM_DS414J_SMP4_H

#define DS414J_SECONDARY_TARGET	0x20
#define DS414J_SECONDARY_TRACE	0x200
#define DS414J_CPU1_HWID	0x901

#ifndef __ASSEMBLER__
#include <linux/init.h>
#include <linux/types.h>

void __init ds414j_smp_scu_select(void);
bool ds414j_smp_scu_ready(void);
bool ds414j_smp4_restart_prepare(void);
#endif
#endif
