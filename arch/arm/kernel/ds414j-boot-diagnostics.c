// SPDX-License-Identifier: GPL-2.0-only
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/of.h>
#include <linux/sizes.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include <asm/ds414j-boot-diagnostics.h>

static int __init ds414j_sample_boot_cpu(void)
{
	struct boot_diag_sample s = {};
	void __iomem *clk, *gpio, *priv = NULL, *gicd = NULL, *l2;
	const u32 *ddr = __va(0);
	unsigned int i;
	bool reserved;
	int ret = 0;

	if (!of_machine_is_compatible("synology,ds414j") ||
	    !of_property_present(of_chosen, "synology,pfe-boot-handoff-h1"))
		return 0;

	clk = ioremap(COMCERTO_CLK_BASE, SZ_4K);
	gpio = ioremap(COMCERTO_GPIO_BASE, SZ_4K);
	l2 = ioremap(COMCERTO_L2_BASE, SZ_4K);

	boot_diag_read_cpu(&s);
	if (boot_diag_has_private(&s)) {
		priv = ioremap(COMCERTO_PRIV_BASE, SZ_4K);
		gicd = ioremap(COMCERTO_GICD_BASE, SZ_4K);
	}

	if (!clk || !gpio || !l2 ||
	    (boot_diag_has_private(&s) && (!priv || !gicd))) {
		pr_err("SMP2b B3 MMIO mapping failed\n");
		ret = -ENOMEM;
		goto unmap;
	}

#define READ_CLK(name, off) s.name = readl_relaxed(clk + (off));
#define READ_GPIO(name, off) s.name = readl_relaxed(gpio + (off));
#define READ_L2(name, off) s.name = readl_relaxed(l2 + (off));
#define READ_PRIV(name, off) s.name = readl_relaxed(priv + (off));
#define READ_GICD(name, off) s.name = readl_relaxed(gicd + (off));
	BOOT_DIAG_CLK(READ_CLK)
	BOOT_DIAG_GPIO(READ_GPIO)
	BOOT_DIAG_L2(READ_L2)
	if (priv && gicd) {
		BOOT_DIAG_PRIV(READ_PRIV)
		BOOT_DIAG_GICD(READ_GICD)
		BOOT_DIAG_READ_GT(&s, readl_relaxed, priv);
		s.private_valid = true;
	}
#undef READ_CLK
#undef READ_GPIO
#undef READ_L2
#undef READ_PRIV
#undef READ_GICD

	/* Use the existing cacheable linear mapping, never a device alias. */
	if ((s.gpio & BIT(4)) && virt_addr_valid(ddr))
		s.ddr_valid = !copy_from_kernel_nofault(s.ddr, ddr, sizeof(s.ddr));

	pr_info("SMP2b B3 begin\n");
	reserved = virt_addr_valid(ddr) && PageReserved(virt_to_page(ddr));
	pr_info("SMP3 DDR page 0 reserved=%u\n", reserved);
#define PRINT(name, ...) pr_info("SMP2b B3 " #name "=%08x\n", s.name);
	BOOT_DIAG_CPU(PRINT)
	PRINT(cpsr)
	BOOT_DIAG_CLK(PRINT)
	BOOT_DIAG_GPIO(PRINT)
	BOOT_DIAG_L2(PRINT)
	if (s.private_valid) {
		BOOT_DIAG_PRIV(PRINT)
		BOOT_DIAG_GICD(PRINT)
		if (s.gt_valid)
			pr_info("SMP2b B3 gt=%08x%08x\n", s.gt_hi, s.gt_lo);
		else
			pr_info("SMP2b B3 gt=unavailable\n");
	} else {
		pr_info("SMP2b B3 private=unavailable\n");
	}
#undef PRINT
	if (s.ddr_valid)
		for (i = 0; i < ARRAY_SIZE(s.ddr); i++)
			pr_info("SMP2b B3 ddr_%02x=%08x\n", i * 4, s.ddr[i]);
	else
		pr_info("SMP2b B3 ddr=unavailable\n");
	pr_info("SMP2b B3 end\n");

unmap:
	if (gicd)
		iounmap(gicd);
	if (priv)
		iounmap(priv);
	if (l2)
		iounmap(l2);
	if (gpio)
		iounmap(gpio);
	if (clk)
		iounmap(clk);
	return ret;
}
static long __init ds414j_smp_b3_work(void *unused)
{
	return ds414j_sample_boot_cpu();
}

static int __init ds414j_smp_b3(void)
{
	return work_on_cpu(0, ds414j_smp_b3_work, NULL);
}
late_initcall_sync(ds414j_smp_b3);
