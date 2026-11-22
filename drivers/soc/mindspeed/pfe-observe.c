// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

#define AXI_CLK_1		0x044
#define AXI_PFE_CLK_ENABLE	BIT(3)
#define AXI_RESET_1		0x054
#define AXI_PFE_RESET		BIT(3)
#define EXTPHY0_CLK		0x0c0
#define PFE_CLK			0x100
#define GEMTX_CLK		0x130
#define CLK_ENABLE		BIT(0)
#define CLK_RESET		BIT(0)

#define MSP_DDR_START		0x02c00000
#define PFE_DDR_START		0x03400000
#define PFE_DDR_END		0x04000000

#define HIF_VERSION		0x00
#define HIF_TX_CTRL		0x04
#define HIF_TX_CURR_BD		0x08
#define HIF_TX_BDP		0x10
#define HIF_TX_STATUS		0x14
#define HIF_RX_CTRL		0x20
#define HIF_RX_BDP		0x24
#define HIF_RX_STATUS		0x30
#define HIF_INT_SRC		0x34
#define HIF_INT_ENABLE		0x38
#define HIF_RX_CURR_BD		0x40
#define HIF_TX_DMA_STATUS	0x48
#define HIF_RX_DMA_STATUS	0x4c
#define HIF_CTRL_ACTIVITY	GENMASK(2, 0)
#define HIF_STATUS_BUSY		BIT(16)

static const struct {
	const char *name;
	resource_size_t start;
	resource_size_t size;
} pfe_regions[] = {
	{ "apb",	0x90500000, 0x10000 },
	{ "iram",	0x83000000, 0x2000 },
	{ "device-id",	0x90470050, 0x4 },
	{ "hif",	0x9c280000, 0x54 },
	{ "hif-nocopy",	0x9c350000, 0x94 },
	{ "tmu",	0x9c310000, 0x11c },
	{ "class",	0x9c320000, 0x11c },
	{ "util",	0x9c360000, 0x11c },
};

static int pfe_check_resources(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct resource *res, ddr;
	struct device_node *mem;
	bool nomap;
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(pfe_regions); i++) {
		res = platform_get_resource_byname(pdev, IORESOURCE_MEM,
						   pfe_regions[i].name);
		if (!res || res->start != pfe_regions[i].start ||
		    resource_size(res) != pfe_regions[i].size)
			return dev_err_probe(dev, -EINVAL, "invalid %s resource\n",
					     pfe_regions[i].name);

		dev_info(dev, "%s %pr\n", pfe_regions[i].name, res);
	}

	mem = of_parse_phandle(dev->of_node, "memory-region", 0);
	if (!mem)
		return dev_err_probe(dev, -EINVAL, "missing MSP/PFE reservation\n");

	nomap = of_property_read_bool(mem, "no-map");
	of_node_put(mem);
	ret = of_reserved_mem_region_to_resource(dev->of_node, 0, &ddr);
	if (ret || !nomap || ddr.start != MSP_DDR_START || ddr.end != PFE_DDR_END - 1)
		return dev_err_probe(dev, -EINVAL, "invalid MSP/PFE no-map reservation\n");

	dev_info(dev, "MSP/PFE %pr, PFE DDR ARM [%#x,%#x)\n",
		 &ddr, PFE_DDR_START, PFE_DDR_END);

	return 0;
}

static int pfe_read_clock_state(struct device *dev)
{
	struct device_node *np;
	struct regmap *clkrst;
	u32 axi_clk, axi_reset, pfe[3], gemtx[3], extphy[3];
	int ret;

	np = of_parse_phandle(dev->of_node, "mindspeed,clk-rst", 0);
	if (!of_device_is_compatible(np, "mindspeed,comcerto2000-clk-rst")) {
		of_node_put(np);
		return dev_err_probe(dev, -EINVAL, "missing Comcerto clock/reset syscon\n");
	}

	/* The A1 syscon has no clocks or resets to manage. */
	clkrst = device_node_to_regmap(np);
	of_node_put(np);
	if (IS_ERR(clkrst))
		return dev_err_probe(dev, PTR_ERR(clkrst), "cannot access clock/reset syscon\n");

	ret = regmap_read(clkrst, AXI_CLK_1, &axi_clk);
	if (!ret)
		ret = regmap_read(clkrst, AXI_RESET_1, &axi_reset);
	if (!ret)
		ret = regmap_bulk_read(clkrst, PFE_CLK, pfe, ARRAY_SIZE(pfe));
	if (!ret)
		ret = regmap_bulk_read(clkrst, GEMTX_CLK, gemtx, ARRAY_SIZE(gemtx));
	if (!ret)
		ret = regmap_bulk_read(clkrst, EXTPHY0_CLK, extphy, ARRAY_SIZE(extphy));
	if (ret)
		return dev_err_probe(dev, ret, "cannot read clock/reset state\n");

	dev_info(dev, "AXI_CLK1=%#010x AXI_RESET1=%#010x clock/div/reset PFE=%#x/%#x/%#x GEMTX=%#x/%#x/%#x EXTPHY0=%#x/%#x/%#x\n",
		 axi_clk, axi_reset, pfe[0], pfe[1], pfe[2], gemtx[0], gemtx[1], gemtx[2],
		 extphy[0], extphy[1], extphy[2]);

	if (!(axi_clk & AXI_PFE_CLK_ENABLE) || (axi_reset & AXI_PFE_RESET) ||
	    !(pfe[0] & CLK_ENABLE) || (pfe[2] & CLK_RESET))
		return dev_err_probe(dev, -EIO,
				     "PFE gate closed or reset asserted, skipping CBUS\n");

	return 0;
}

struct pfe_hif_channel {
	u32 ctrl;
	u32 status;
	u32 dma_status;
	u32 pool;
	u32 current_bd;
};

static const char *pfe_bd_location(u32 addr)
{
	if (!addr)
		return "unset";
	if (addr & 0xf)
		return "unaligned";
	if (addr >= PFE_DDR_START && addr <= PFE_DDR_END - 16)
		return "PFE-DDR";
	if (addr >= MSP_DDR_START && addr < PFE_DDR_START)
		return "MSP-DDR";
	return "outside-reservation";
}

static bool pfe_hif_active(const struct pfe_hif_channel *ch)
{
	return (ch->ctrl & HIF_CTRL_ACTIVITY) || (ch->status & HIF_STATUS_BUSY);
}

static bool pfe_observe_hif(struct device *dev, void __iomem *base,
			    const char *name, bool *unreadable)
{
	struct pfe_hif_channel tx, rx;
	u32 version, src, mask, prev_tx, prev_rx, prev_tx_pool, prev_rx_pool;
	bool active = false;

	for (int i = 0; i < 2; i++) {
		version = readl(base + HIF_VERSION);
		src = readl(base + HIF_INT_SRC);
		mask = readl(base + HIF_INT_ENABLE);

		tx.ctrl = readl(base + HIF_TX_CTRL);
		tx.status = readl(base + HIF_TX_STATUS);
		tx.dma_status = readl(base + HIF_TX_DMA_STATUS);
		tx.pool = readl(base + HIF_TX_BDP);
		tx.current_bd = readl(base + HIF_TX_CURR_BD);
		rx.ctrl = readl(base + HIF_RX_CTRL);
		rx.status = readl(base + HIF_RX_STATUS);
		rx.dma_status = readl(base + HIF_RX_DMA_STATUS);
		rx.pool = readl(base + HIF_RX_BDP);
		rx.current_bd = readl(base + HIF_RX_CURR_BD);

		dev_info(dev, "%s[%d] VERSION=%#x INT_SRC=%#x INT_ENABLE=%#x\n",
			 name, i, version, src, mask);
		dev_info(dev, "%s[%d] TX CTRL=%#x STATUS=%#x DMA_STATUS=%#x BDP=%#010x(%s) CURR_BD=%#010x(%s)\n",
			 name, i, tx.ctrl, tx.status, tx.dma_status, tx.pool,
			 pfe_bd_location(tx.pool), tx.current_bd, pfe_bd_location(tx.current_bd));
		dev_info(dev, "%s[%d] RX CTRL=%#x STATUS=%#x DMA_STATUS=%#x BDP=%#010x(%s) CURR_BD=%#010x(%s)\n",
			 name, i, rx.ctrl, rx.status, rx.dma_status, rx.pool,
			 pfe_bd_location(rx.pool), rx.current_bd, pfe_bd_location(rx.current_bd));

		active |= pfe_hif_active(&tx) || pfe_hif_active(&rx);
		*unreadable |= !version || version == U32_MAX;
		if (i)
			active |= tx.current_bd != prev_tx || rx.current_bd != prev_rx ||
				  tx.pool != prev_tx_pool || rx.pool != prev_rx_pool;
		else {
			prev_tx = tx.current_bd;
			prev_rx = rx.current_bd;
			prev_tx_pool = tx.pool;
			prev_rx_pool = rx.pool;
			usleep_range(1000, 2000);
		}
	}

	return active;
}

static bool pfe_observe_pe(struct device *dev, void __iomem *base,
			   const char *name, unsigned int ctrl_off,
			   u32 enable_mask, bool *unreadable)
{
	u32 version = readl(base);
	u32 ctrl = readl(base + ctrl_off);
	u32 status = readl(base + 0x118);

	dev_info(dev, "%s VERSION=%#x TX_CTRL=%#x enabled-mask=%#x PE_STATUS=%#x\n",
		 name, version, ctrl, ctrl & enable_mask, status);

	*unreadable |= !version || version == U32_MAX;

	return ctrl & enable_mask;
}

static int pfe_observe_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	void __iomem *id, *hif, *nocopy, *tmu, *class, *util;
	u32 device_id, rev;
	bool hif_active, pe_enabled, unreadable;
	int ret;

	dev_info(dev, "A1 read-only observation, boot origin unverified\n");
	ret = pfe_check_resources(pdev);
	if (ret)
		return ret;

	id = devm_platform_ioremap_resource_byname(pdev, "device-id");
	if (IS_ERR(id))
		return PTR_ERR(id);
	device_id = readl(id);
	unreadable = !device_id || device_id == U32_MAX;
	rev = FIELD_GET(GENMASK(27, 24), device_id);

	dev_info(dev, "DEVICE_ID=%#010x SoC revision=%u, DSM UTIL candidate=%s\n",
		 device_id, rev, unreadable ? "unknown" :
		 rev ? "util_c2000.elf" : "util_c2000_revA0.elf");

	ret = pfe_read_clock_state(dev);
	if (ret)
		return ret;

	hif = devm_platform_ioremap_resource_byname(pdev, "hif");
	if (IS_ERR(hif))
		return PTR_ERR(hif);
	nocopy = devm_platform_ioremap_resource_byname(pdev, "hif-nocopy");
	if (IS_ERR(nocopy))
		return PTR_ERR(nocopy);
	tmu = devm_platform_ioremap_resource_byname(pdev, "tmu");
	if (IS_ERR(tmu))
		return PTR_ERR(tmu);
	class = devm_platform_ioremap_resource_byname(pdev, "class");
	if (IS_ERR(class))
		return PTR_ERR(class);
	util = devm_platform_ioremap_resource_byname(pdev, "util");
	if (IS_ERR(util))
		return PTR_ERR(util);

	hif_active = pfe_observe_hif(dev, hif, "HIF", &unreadable);
	hif_active |= pfe_observe_hif(dev, nocopy, "HIF_NOCPY", &unreadable);

	pe_enabled = pfe_observe_pe(dev, class, "CLASS", 0x004, BIT(0), &unreadable);
	pe_enabled |= pfe_observe_pe(dev, tmu, "TMU", 0x104, GENMASK(3, 0), &unreadable);
	pe_enabled |= pfe_observe_pe(dev, util, "UTIL", 0x004, BIT(0), &unreadable);

	if (unreadable)
		return dev_err_probe(dev, -EIO,
				     "A1 handoff refused: unverified SoC or block version\n");

	if (hif_active || pe_enabled)
		return dev_err_probe(dev, -EBUSY,
				     "A1 handoff refused: HIF DMA indications=%u PE enabled=%u\n",
				     hif_active, pe_enabled);

	dev_info(dev, "A1 capture complete, no activity indicated; DMA drain unverified\n");

	return 0;
}

static const struct of_device_id pfe_observe_of_match[] = {
	{ .compatible = "synology,ds414j-pfe" },
	{ }
};

static struct platform_driver pfe_observe_driver = {
	.probe = pfe_observe_probe,
	.driver = {
		.name = "ds414j-pfe-observe",
		.of_match_table = pfe_observe_of_match,
	},
};
builtin_platform_driver(pfe_observe_driver);
