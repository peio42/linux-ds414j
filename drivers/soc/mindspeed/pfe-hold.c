// SPDX-License-Identifier: GPL-2.0-only

#include <linux/delay.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/mfd/syscon.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

#include <asm/outercache.h>

#define PFE_CBUS_BASE		0x9c000000
#define PFE_CBUS_SIZE		0x01000000
#define CLKRST_BASE		0x904b0000
#define CLKRST_SIZE		0x1000
#define AXI_CLK_1		0x044
#define AXI_RESET_1		0x054
#define AXI_PFE_RESET		BIT(3)
#define PFE_CLK			0x100
#define PFE_CLK_DIV		0x104
#define PFE_RESET		0x108
#define GEMTX_CLK		0x130
#define GEMTX_CLK_DIV		0x134
#define GEMTX_RESET		0x138

#define HIF_COPY		0x280000
#define HIF_NOCOPY		0x350000
#define HIF_VERSION		0x00
#define DS414J_HIF_VERSION	0x10

static int pfe_hold_check_memory(struct device *dev)
{
	static const struct {
		phys_addr_t start;
		resource_size_t size;
	} ranges[] = {
		{ 0x02c00000, 0x01400000 },
		{ 0x04000000, 0x00400000 },
	};
	struct device_node *mem;
	struct resource res;
	int i, ret;
	bool nomap;

	for (i = 0; i < ARRAY_SIZE(ranges); i++) {
		mem = of_parse_phandle(dev->of_node, "memory-region", i);
		nomap = of_property_read_bool(mem, "no-map") &&
			!of_property_read_bool(mem, "reusable");
		of_node_put(mem);
		ret = of_reserved_mem_region_to_resource(dev->of_node, i, &res);
		if (ret || !nomap || res.start != ranges[i].start ||
		    resource_size(&res) != ranges[i].size)
			return dev_err_probe(dev, -EINVAL,
					     "invalid DDR reservation %d\n", i);
	}

	return 0;
}

#ifdef CONFIG_COMCERTO_PFE_B4_1
static int pfe_b4_check_apb(struct device *dev, struct regmap *clkrst,
			   bool held)
{
	static const struct {
		unsigned int offset;
		u32 expected;
	} profile[] = {
		{ AXI_CLK_1, 0xff },
		{ PFE_CLK, 3 }, { PFE_CLK_DIV, 2 }, { PFE_RESET, 0 },
		{ GEMTX_CLK, 5 }, { GEMTX_CLK_DIV, 0xc }, { GEMTX_RESET, 0 },
	};
	const char *stage = held ? "held" : "released";
	u32 reset = held ? AXI_PFE_RESET : 0;
	unsigned int value;
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(profile); i++) {
		ret = regmap_read(clkrst, profile[i].offset, &value);
		if (ret)
			return dev_err_probe(dev, ret, "B4.1 APB +0x%03x read failed\n",
					     profile[i].offset);
		dev_info(dev, "B4.1 %s APB +0x%03x=%08x\n",
			 stage, profile[i].offset, value);
		if (value != profile[i].expected)
			return dev_err_probe(dev, -EIO,
					     "B4.1 APB +0x%03x expected %08x\n",
					     profile[i].offset, profile[i].expected);
	}

	ret = regmap_read(clkrst, AXI_RESET_1, &value);
	if (ret)
		return dev_err_probe(dev, ret, "B4.1 AXI_RESET_1 read failed\n");
	dev_info(dev, "B4.1 %s APB +0x%03x=%08x\n", stage, AXI_RESET_1, value);
	if (value != reset)
		return dev_err_probe(dev, -EIO, "B4.1 expected AXI_RESET_1=%08x\n",
				     reset);

	return 0;
}

static int pfe_b4_check_cbus(struct device *dev, void __iomem *cbus,
			    const char *sample)
{
	static const struct {
		unsigned int offset;
		u32 expected;
	} profile[] = {
		{ HIF_COPY + HIF_VERSION, DS414J_HIF_VERSION },
		{ HIF_COPY + 0x04, 0 }, { HIF_COPY + 0x20, 0 },
		{ HIF_COPY + 0x38, 0 }, { HIF_NOCOPY + 0x04, 0 },
		{ HIF_NOCOPY + 0x20, 0 }, { HIF_NOCOPY + 0x38, 0 },
		{ 0x200000, 0 }, { 0x210004, 0 }, { 0x320004, 0 },
		{ 0x310104, 0 }, { 0x360004, 0 }, { 0x290004, 0 },
		{ HIF_COPY + 0x08, 0 }, { HIF_COPY + 0x10, 0 },
		{ HIF_COPY + 0x14, 0 }, { HIF_COPY + 0x24, 0 },
		{ HIF_COPY + 0x30, 0 }, { HIF_COPY + 0x34, 0 },
		{ HIF_COPY + 0x3c, 0 }, { HIF_COPY + 0x40, 0 },
		{ HIF_COPY + 0x48, 0 }, { HIF_COPY + 0x4c, 0 },
		{ HIF_NOCOPY + 0x08, 0 }, { HIF_NOCOPY + 0x10, 0 },
		{ HIF_NOCOPY + 0x14, 0 }, { HIF_NOCOPY + 0x24, 0 },
		{ HIF_NOCOPY + 0x30, 0 }, { HIF_NOCOPY + 0x34, 0 },
		{ HIF_NOCOPY + 0x40, 0 }, { HIF_NOCOPY + 0x48, 0 },
		{ HIF_NOCOPY + 0x4c, 0 },
		{ 0x200014, 0 }, { 0x320118, 0x00020000 }, { 0x3100f0, 0 },
	};
	u32 value;
	int i;

	dev_info(dev, "B4.1 %s CBUS: reading HIF_VERSION\n", sample);
	for (i = 0; i < ARRAY_SIZE(profile); i++) {
		value = readl(cbus + profile[i].offset);
		dev_info(dev, "B4.1 %s CBUS +0x%06x=%08x\n",
			 sample, profile[i].offset, value);
		if (value != profile[i].expected)
			return dev_err_probe(dev, -EIO,
					     "B4.1 CBUS +0x%06x expected %08x\n",
					     profile[i].offset, profile[i].expected);
	}

	return 0;
}

static int pfe_b4_release(struct device *dev, struct regmap *clkrst,
			  struct resource *cbus_res)
{
	void __iomem *cbus;
	int ret;

	if (!of_chosen ||
	    !of_property_read_bool(of_chosen, "synology,pfe-axi-reset-test"))
		return dev_err_probe(dev, -EINVAL, "B4.1 missing early SYS hold profile\n");

	cbus = devm_ioremap(dev, cbus_res->start, resource_size(cbus_res));
	if (!cbus)
		return -ENOMEM;

	ret = pfe_b4_check_apb(dev, clkrst, true);
	if (ret)
		return ret;

	dev_info(dev, "B4.1 releasing SYS\n");
	/* Order CPU accesses and synchronize an outer cache if registered. */
	dsb(sy);
#ifdef CONFIG_OUTER_CACHE_SYNC
	if (outer_cache.sync)
		outer_cache.sync();
#endif
	ret = regmap_clear_bits(clkrst, AXI_RESET_1, AXI_PFE_RESET);
	dsb(sy);
	if (ret)
		goto failed;

	ret = pfe_b4_check_apb(dev, clkrst, false);
	if (ret)
		goto failed;

	/* Bench settling interval before the first CBUS transaction. */
	usleep_range(1000, 2000);
	ret = pfe_b4_check_cbus(dev, cbus, "first");
	if (ret)
		goto failed;

	msleep(20);
	ret = pfe_b4_check_apb(dev, clkrst, false);
	if (ret)
		goto failed;
	ret = pfe_b4_check_cbus(dev, cbus, "delayed");
	if (ret)
		goto failed;

	dev_info(dev, "B4.1 PASS: both CBUS samples match Barebox B3\n");
	return 0;

failed:
	dev_err(dev, "B4.1 stopped after SYS release attempt (%d); cold power cycle required\n",
		ret);
	return -EIO;
}
#endif

static int pfe_hold_probe(struct platform_device *pdev)
{
	static const struct {
		unsigned int offset;
		const char *name;
	} regs[] = {
		{ AXI_CLK_1, "AXI_CLK_1" },
		{ PFE_CLK, "PFE_CLK" },
		{ PFE_RESET, "PFE_RESET" },
		{ GEMTX_CLK, "GEMTX_CLK" },
		{ GEMTX_RESET, "GEMTX_RESET" },
	};
	struct device *dev = &pdev->dev;
	struct resource *cbus, apb;
	struct device_node *np;
	u32 reset, after, values[ARRAY_SIZE(regs)];
	struct regmap *clkrst;
	int i, ret;

	if (!of_machine_is_compatible("synology,ds414j"))
		return -ENODEV;

	ret = pfe_hold_check_memory(dev);
	if (ret)
		return ret;

	cbus = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!cbus || cbus->start != PFE_CBUS_BASE ||
	    resource_size(cbus) != PFE_CBUS_SIZE)
		return dev_err_probe(dev, -EINVAL, "invalid CBUS aperture\n");

	np = of_parse_phandle(dev->of_node, "mindspeed,clk-rst", 0);
	if (!of_device_is_compatible(np, "mindspeed,comcerto2000-clk-rst") ||
	    of_address_to_resource(np, 0, &apb) || apb.start != CLKRST_BASE ||
	    resource_size(&apb) != CLKRST_SIZE) {
		of_node_put(np);
		return dev_err_probe(dev, -EINVAL, "invalid clock/reset syscon\n");
	}
	clkrst = device_node_to_regmap(np);
	of_node_put(np);
	if (IS_ERR(clkrst))
		return dev_err_probe(dev, PTR_ERR(clkrst), "cannot access clock/reset syscon\n");

	ret = regmap_read(clkrst, AXI_RESET_1, &reset);
	if (ret || reset == U32_MAX || !(reset & AXI_PFE_RESET))
		return dev_err_probe(dev, ret ?: -EIO, "SYS reset not confirmed\n");

	for (i = 0; i < ARRAY_SIZE(regs); i++) {
		ret = regmap_read(clkrst, regs[i].offset, &values[i]);
		if (ret || values[i] == U32_MAX)
			return dev_err_probe(dev, ret ?: -EIO,
					     "cannot read APB %s\n", regs[i].name);
	}

	ret = regmap_read(clkrst, AXI_RESET_1, &after);
	if (ret || after != reset)
		return dev_err_probe(dev, ret ?: -EIO, "AXI_RESET_1 readback mismatch\n");

	if (!devm_request_mem_region(dev, cbus->start, resource_size(cbus),
				     dev_name(dev)))
		return dev_err_probe(dev, -EBUSY, "cannot claim CBUS aperture\n");

#ifdef CONFIG_COMCERTO_PFE_B4_1
	if (of_device_is_compatible(dev->of_node, "synology,ds414j-pfe-b4.1"))
		return pfe_b4_release(dev, clkrst, cbus);
#endif

	dev_info(dev, "CBUS %pr reserved, SYS held, AXI_RESET_1=%#010x\n", cbus, reset);
	for (i = 0; i < ARRAY_SIZE(regs); i++)
		dev_info(dev, "%s=%#010x\n", regs[i].name, values[i]);

	return 0;
}

static const struct of_device_id pfe_hold_of_match[] = {
	{ .compatible = "synology,ds414j-pfe-hold" },
#ifdef CONFIG_COMCERTO_PFE_B4_1
	{ .compatible = "synology,ds414j-pfe-b4.1" },
#endif
	{ }
};

static struct platform_driver pfe_hold_driver = {
	.probe = pfe_hold_probe,
	.driver = {
		.name = "ds414j-pfe-hold",
		.of_match_table = pfe_hold_of_match,
	},
};
builtin_platform_driver(pfe_hold_driver);
