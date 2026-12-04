// SPDX-License-Identifier: GPL-2.0-only
#include <linux/init.h>
#include <linux/io.h>
#include <linux/of_address.h>
#include <linux/smp.h>

#include <asm/barrier.h>
#include <asm/ds414j-smp2b.h>
#include <asm/ds414j-smp4.h>
#include <asm/smp.h>
#include <asm/smp_plat.h>
#include <asm/smp_scu.h>

#define DS414J_CPU0_HWID	0x900
#define DS414J_CPU1_RESET	BIT(2)
#define DS414J_ACTLR_SMP_FW	(BIT(6) | BIT(0))
#define DS414J_SCU_ENABLE	BIT(0)
#define DS414J_SCU_DIAG		0x30

static bool ds414j_smp3_selected __initdata;
static bool scu_ready;

void __init ds414j_smp_scu_select(void)
{
	ds414j_smp3_selected = true;
}

bool ds414j_smp_scu_ready(void)
{
	return scu_ready;
}

static void __init ds414j_smp3_init_cpus(void)
{
	init_cpu_possible(cpumask_of(0));
	init_cpu_present(cpumask_of(0));
	ds414j_smp_scu_select();
}

/* With no boot_secondary hook, ARM returns before publishing secondary_data. */
static const struct smp_operations ds414j_smp3_ops __initconst = {
	.smp_init_cpus = ds414j_smp3_init_cpus,
};
CPU_METHOD_OF_DECLARE(ds414j_smp3, "synology,ds414j-smp-observe", &ds414j_smp3_ops);

/* The ARM prepare hook is skipped with only one possible CPU. */
static int __init ds414j_smp3_prepare_scu(void)
{
	struct resource res;
	struct device_node *node;
	void __iomem *reset, *scu;
	u32 actlr, before, after, ctrl, diag;
	int ret = -ENODEV;

	if (!ds414j_smp3_selected ||
	    !of_machine_is_compatible("synology,ds414j"))
		return 0;

	if (!is_smp() || !scu_a9_has_base() ||
	    (read_cpuid_mpidr() & MPIDR_HWID_BITMASK) != DS414J_CPU0_HWID ||
	    (scu_a9_get_base() & 0xffffe000) != SMP2B_PRIV_BASE)
		goto failed;

	asm volatile("mrc p15, 0, %0, c1, c0, 1" : "=r" (actlr));
	if ((actlr & DS414J_ACTLR_SMP_FW) != DS414J_ACTLR_SMP_FW)
		goto failed;

	node = of_find_compatible_node(NULL, NULL, "arm,cortex-a9-scu");
	if (!node)
		goto failed;
	ret = of_address_to_resource(node, 0, &res);
	of_node_put(node);
	if (ret || res.start != SMP2B_PRIV_BASE || resource_size(&res) != 0x100) {
		ret = -EINVAL;
		goto failed;
	}

	reset = ioremap(SMP2B_CLK_BASE + 0x78, sizeof(u32));
	scu = ioremap(res.start, resource_size(&res));
	if (!reset || !scu) {
		ret = -ENOMEM;
		goto unmap;
	}

	before = readl(reset);
	if (before == U32_MAX || !(before & DS414J_CPU1_RESET) ||
	    readl(scu) == U32_MAX || scu_get_core_count(scu) != 2) {
		ret = -EIO;
		goto unmap;
	}

	scu_enable(scu);
	dsb(sy);
	after = readl(reset);
	ctrl = readl(scu);
	/*
	 * ARM UAN 0007D, erratum 764369: bit 0 is writable but
	 * reads as zero. Only reject an invalid whole-register read.
	 */
	diag = readl(scu + DS414J_SCU_DIAG);
	if (before != after || diag == U32_MAX ||
	    ctrl == U32_MAX || !(ctrl & DS414J_SCU_ENABLE)) {
		pr_err("SMP3 readback: CPU reset %08x -> %08x, SCU ctrl=%08x diag=%08x\n",
		       before, after, ctrl, diag);
		ret = -EIO;
		goto unmap;
	}

	if (IS_ENABLED(CONFIG_COMCERTO_DS414J_SMP4))
		pr_info("SMP4 SCU ready: CPU1 reset=%08x ACTLR=%08x ctrl=%08x\n",
			after, actlr, ctrl);
	else
		pr_info("SMP3 SCU ready: CPU1 reset=%08x ACTLR=%08x ctrl=%08x; secondary boot disabled\n",
			after, actlr, ctrl);
	scu_ready = true;
	ret = 0;
unmap:
	if (scu)
		iounmap(scu);
	if (reset)
		iounmap(reset);
failed:
	if (ret)
		pr_err("SMP3 SCU check failed: %d\n", ret);
	return ret;
}
early_initcall(ds414j_smp3_prepare_scu);
