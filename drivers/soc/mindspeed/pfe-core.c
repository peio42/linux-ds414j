// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/mfd/syscon.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

#include <asm/outercache.h>

#include "pfe.h"

#define PFE_CBUS_PHYS		0x9c000000
#define PFE_CLKRST_PHYS		0x904b0000
#define PFE_SOC_ID_PHYS		0x90470050
#define PFE_SOC_REV		GENMASK(27, 24)
#define PFE_SOC_REV_A1		1
#define AXI_RESET_1		0x054
#define PFE_SYS_RESET		BIT(3)

static_assert(IS_ALIGNED(PFE_BMU2_DDR, SZ_8M));
static_assert(PFE_BMU2_DDR + PFE_BMU2_BYTES <= 0x03e00000);
static_assert(IS_ALIGNED(PFE_TMU_LLM_DDR, PFE_TMU_LLM_BYTES));
static_assert(PFE_TMU_LLM_DDR + PFE_TMU_LLM_BYTES <= 0x04000000);
static_assert(IS_ALIGNED(PFE_CLASS_DDR, PFE_CLASS_BYTES));
static_assert(IS_ALIGNED(PFE_UTIL_FW_DDR, PFE_UTIL_FW_BYTES));
static_assert(0x03e80800 <= PFE_UTIL_FW_DDR);
static_assert(PFE_UTIL_FW_DDR + PFE_UTIL_FW_BYTES <= PFE_TMU_LLM_DDR);

static int pfe_check_memory(struct device *dev)
{
	static const struct {
		phys_addr_t base;
		resource_size_t size;
	} ranges[] = {
		{ PFE_MSP_DDR, 0x01400000 },
		{ PFE_CLASS_DDR, PFE_CLASS_BYTES },
	};
	struct device_node *node;
	struct resource res;
	bool nomap;
	int i;

	for (i = 0; i < ARRAY_SIZE(ranges); i++) {
		node = of_parse_phandle(dev->of_node, "memory-region", i);
		nomap = of_property_read_bool(node, "no-map") &&
			!of_property_read_bool(node, "reusable");
		of_node_put(node);
		if (!nomap || of_reserved_mem_region_to_resource(dev->of_node, i, &res) ||
		    res.start != ranges[i].base || resource_size(&res) != ranges[i].size)
			return dev_err_probe(dev, -EINVAL, "invalid DDR reservation %d\n", i);
	}

	dev_info(dev, "BMU2 DDR phys/bus=%08x size=%#x; TMU LLM=%08x size=%#x; CLASS=%08x size=%#x\n",
		 PFE_BMU2_DDR, PFE_BMU2_BYTES, PFE_TMU_LLM_DDR, PFE_TMU_LLM_BYTES,
		 PFE_CLASS_DDR, PFE_CLASS_BYTES);
	return 0;
}

static struct regmap *pfe_find_clkrst(struct device *dev)
{
	struct device_node *node;
	struct resource res;
	struct regmap *map = ERR_PTR(-EINVAL);

	node = of_parse_phandle(dev->of_node, "mindspeed,clk-rst", 0);
	if (of_device_is_compatible(node, "mindspeed,comcerto2000-clk-rst") &&
	    !of_address_to_resource(node, 0, &res) &&
	    res.start == PFE_CLKRST_PHYS && resource_size(&res) == SZ_4K)
		map = device_node_to_regmap(node);
	of_node_put(node);
	return map;
}

static int pfe_check_apb(struct device *dev, struct regmap *map, u32 reset)
{
	const struct {
		unsigned int reg;
		u32 expected;
	} profile[] = {
		{ 0x044, 0xff },
		{ 0x100, 3 }, { 0x104, 2 }, { 0x108, 0 },
		{ 0x130, 5 }, { 0x134, 0xc }, { 0x138, 0 },
		{ AXI_RESET_1, reset },
	};
	u32 value;
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(profile); i++) {
		ret = regmap_read(map, profile[i].reg, &value);
		if (ret)
			return dev_err_probe(dev, ret, "APB +%#x inaccessible\n", profile[i].reg);
		if (value != profile[i].expected)
			return dev_err_probe(dev, -EIO, "APB +%#x=%#x expected %#x\n",
					     profile[i].reg, value, profile[i].expected);
	}

	return 0;
}

static int pfe_release_sys(struct device *dev, struct regmap *map)
{
	int ret;

	dev_info(dev, "B4.2 releasing SYS from qualified APB profile\n");
	dsb(sy);
#ifdef CONFIG_OUTER_CACHE_SYNC
	if (outer_cache.sync)
		outer_cache.sync();
#endif
	ret = regmap_clear_bits(map, AXI_RESET_1, PFE_SYS_RESET);
	dsb(sy);
	if (ret)
		return ret;

	ret = pfe_check_apb(dev, map, 0);
	if (ret)
		return ret;

	usleep_range(1000, 2000);
	return 0;
}

static void pfe_teardown(struct comcerto_pfe *pfe)
{
	comcerto_pfe_net_unregister(pfe);

	if (pfe->pe_start_attempted) {
		if (pfe_check_apb(pfe->dev, pfe->clkrst, 0)) {
			dev_crit(pfe->dev, "B4.5a shutdown APB precondition failed, DMA retained, cold power cycle required\n");
			return;
		}
		comcerto_pfe_pe_stop(pfe);
	} else {
		comcerto_pfe_hif_release(pfe);
	}
}


static int comcerto_pfe_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct comcerto_pfe *pfe;
	void __iomem *soc_id;
	struct resource *res;
	struct regmap *map;
	u32 revision;
	int ret;

	if (!of_machine_is_compatible("synology,ds414j") ||
	    !of_property_read_bool(of_chosen, "synology,pfe-axi-reset-test"))
		return -ENODEV;

	ret = pfe_check_memory(dev);
	if (ret)
		return ret;

	map = pfe_find_clkrst(dev);
	if (IS_ERR(map))
		return dev_err_probe(dev, PTR_ERR(map), "invalid clock/reset syscon\n");

	soc_id = devm_ioremap(dev, PFE_SOC_ID_PHYS, sizeof(u32));
	if (!soc_id)
		return -ENOMEM;
	revision = FIELD_GET(PFE_SOC_REV, readl(soc_id));
	if (revision != PFE_SOC_REV_A1)
		return dev_err_probe(dev, -ENODEV, "unsupported PFE SoC revision %#x\n",
				     revision);

	pfe = devm_kzalloc(dev, sizeof(*pfe), GFP_KERNEL);
	if (!pfe)
		return -ENOMEM;
	pfe->dev = dev;
	pfe->clkrst = map;
	mutex_init(&pfe->copy_lock);
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || res->start != PFE_CBUS_PHYS || resource_size(res) != SZ_16M)
		return dev_err_probe(dev, -EINVAL, "invalid CBUS aperture\n");
	pfe->cbus = devm_ioremap_resource(dev, res);
	if (IS_ERR(pfe->cbus))
		return PTR_ERR(pfe->cbus);
	pfe->class_table = devm_ioremap_wc(dev, PFE_CLASS_DDR, PFE_CLASS_BYTES);
	pfe->tmu_llm = devm_ioremap_wc(dev, PFE_TMU_LLM_DDR, PFE_TMU_LLM_BYTES);
	if (!pfe->class_table || !pfe->tmu_llm)
		return -ENOMEM;

	ret = pfe_check_apb(dev, map, PFE_SYS_RESET);
	if (ret)
		return ret;

	ret = pfe_release_sys(dev, map);
	if (ret)
		goto failed;

	ret = comcerto_pfe_hw_check_quiescent(pfe);
	if (ret)
		goto failed;
	ret = comcerto_pfe_hw_configure(pfe);
	if (ret)
		goto failed;
	ret = comcerto_pfe_hw_check_pools(pfe);
	if (ret)
		goto failed;
	ret = comcerto_pfe_hw_check_quiescent(pfe);
	if (ret)
		goto failed;
	ret = pfe_check_apb(dev, map, 0);
	if (ret)
		goto failed;

	dev_info(dev, "B4.2 PASS: hardware configured, pools checked, engines disabled\n");
	ret = comcerto_pfe_load_firmware(pfe);
	if (ret)
		goto failed;
	ret = comcerto_pfe_hw_check_quiescent(pfe);
	if (ret)
		goto failed;
	ret = pfe_check_apb(dev, map, 0);
	if (ret)
		goto failed;
	dev_info(dev, "B4.3 PASS: firmware loaded and verified, engines disabled\n");

	ret = comcerto_pfe_hif_prepare(pfe);
	if (ret)
		goto failed;
	ret = pfe_check_apb(dev, map, 0);
	if (ret)
		goto failed;
	dev_info(dev, "B4.4 PASS: Copy HIF rings verified, engines disabled\n");

	ret = comcerto_pfe_pe_start(pfe);
	if (ret)
		goto failed;
	ret = pfe_check_apb(dev, map, 0);
	if (ret)
		goto failed;
	dev_info(dev, "B4.5a PASS: all 11 PE reached RUN, packet interfaces disabled\n");

	ret = comcerto_pfe_net_register(pfe);
	if (ret)
		goto failed;

	platform_set_drvdata(pdev, pfe);
	return 0;

failed:
	platform_set_drvdata(pdev, NULL);
	pfe_teardown(pfe);
	dev_err(dev, "PFE initialization stopped after SYS release attempt (%d); cold power cycle required\n",
		ret);
	return -EIO;
}

static void comcerto_pfe_teardown(struct platform_device *pdev)
{
	struct comcerto_pfe *pfe = platform_get_drvdata(pdev);

	guard(mutex)(&pfe->copy_lock);
	pfe->shutting_down = true;
	pfe_teardown(pfe);
}

static void comcerto_pfe_remove(struct platform_device *pdev)
{
	comcerto_pfe_teardown(pdev);
}

static const struct of_device_id comcerto_pfe_of_match[] = {
	{ .compatible = PFE_NET_COMPAT },
	{ }
};

static struct platform_driver comcerto_pfe_driver = {
	.probe = comcerto_pfe_probe,
	.remove = comcerto_pfe_remove,
	.shutdown = comcerto_pfe_teardown,
	.driver = {
		.name = "comcerto-pfe",
		.of_match_table = comcerto_pfe_of_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(comcerto_pfe_driver);
