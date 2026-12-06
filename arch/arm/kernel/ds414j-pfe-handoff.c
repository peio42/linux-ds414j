// SPDX-License-Identifier: GPL-2.0-only
#include <linux/bitops.h>
#include <linux/io.h>
#include <linux/of_fdt.h>
#include <linux/panic.h>

#include <asm/early_ioremap.h>

#include "ds414j-pfe-handoff.h"

#define DS414J_AXI_RESET_1	0x904b0054
#define DS414J_PFE_SYS_RESET	BIT(3)

void __init ds414j_pfe_handoff_verify(void)
{
	unsigned long root = of_get_flat_dt_root();
	void __iomem *reg;
	u32 reset;
	int chosen;

	if (!initial_boot_params ||
	    !of_flat_dt_is_compatible(root, "synology,ds414j"))
		panic("DS414j H1: DS414j device tree required");

	chosen = of_get_flat_dt_subnode_by_name(root, "chosen");
	if (chosen < 0 ||
	    !of_get_flat_dt_prop(chosen, "synology,pfe-axi-reset-test", NULL))
		panic("DS414j H1: reset handoff DT selection missing");
	if (!of_get_flat_dt_prop(chosen, "synology,pfe-boot-handoff-h1", NULL))
		panic("DS414j H1: DT and kernel handoff profiles differ");

	reg = early_ioremap(DS414J_AXI_RESET_1, sizeof(reset));
	if (!reg)
		panic("DS414j PFE AXI reset: cannot map AXI_RESET_1");
	reset = readl(reg);
	early_iounmap(reg, sizeof(reset));

	if (reset != DS414J_PFE_SYS_RESET)
		panic("DS414j H1: pre-decompression SYS reset missing (%#010x)", reset);
	pr_info("DS414j H1: pre-decompression SYS reset verified at %#010x\n",
		reset);
}
