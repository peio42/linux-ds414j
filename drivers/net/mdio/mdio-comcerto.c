// SPDX-License-Identifier: GPL-2.0-only
/* Mindspeed Comcerto 2000 GEM0 Clause 22 management port */

#include <linux/bitfield.h>
#include <linux/debugfs.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mdio.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of_mdio.h>
#include <linux/phy.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/seq_file.h>

#define GEM_NCR			0x00
#define GEM_NCFGR		0x04
#define GEM_NSR			0x08
#define GEM_MAN			0x34

#define GEM_NCR_MPE		BIT(4)
#define GEM_NCR_COMMANDS	(GENMASK(6, 5) | GENMASK(12, 9))
#define GEM_NCFGR_MDC		GENMASK(20, 18)
#define GEM_NSR_IDLE		BIT(2)

#define GEM_MAN_C22		BIT(30)
#define GEM_MAN_READ		BIT(29)
#define GEM_MAN_WRITE		BIT(28)
#define GEM_MAN_PHY		GENMASK(27, 23)
#define GEM_MAN_REG		GENMASK(22, 18)
#define GEM_MAN_CODE		BIT(17)
#define GEM_MAN_DATA		GENMASK(15, 0)

/* Encoding 7 divides by 224. The PFE clock domains run at up to 500 MHz. */
#define GEM_MDC_DIV_224		7
#define GEM_MDC_MAX_HZ		DIV_ROUND_UP(500000000, 224)
#define GEM_MDIO_TIMEOUT_US	10000

#define C2K_AXI_RESET1		0x054
#define C2K_EXTPHY0_CLK		0x0c0
#define C2K_PFE_CLK		0x100
#define C2K_GEMTX_CLK		0x130
#define C2K_CLK_ENABLE		BIT(0)
#define C2K_DOMAIN_RESET	BIT(0)
#define C2K_PFE_AXI_RESET	BIT(3)

static int comcerto_check_handoff(struct device *dev)
{
	u32 extphy[3], pfe[3], gemtx[3], axi_reset;
	struct regmap *clkrst;
	int ret;

	clkrst = syscon_regmap_lookup_by_phandle(dev->of_node, "mindspeed,clk-rst");
	if (IS_ERR(clkrst))
		return dev_err_probe(dev, PTR_ERR(clkrst),
				     "cannot access clock/reset controller\n");

	ret = regmap_read(clkrst, C2K_AXI_RESET1, &axi_reset);
	if (!ret)
		ret = regmap_bulk_read(clkrst, C2K_PFE_CLK, pfe, ARRAY_SIZE(pfe));
	if (!ret)
		ret = regmap_bulk_read(clkrst, C2K_GEMTX_CLK, gemtx, ARRAY_SIZE(gemtx));
	if (!ret)
		ret = regmap_bulk_read(clkrst, C2K_EXTPHY0_CLK, extphy, ARRAY_SIZE(extphy));
	if (ret)
		return dev_err_probe(dev, ret, "cannot read clock/reset state\n");

	dev_info(dev, "handoff AXI_RESET1=%#x, clock/div/reset PFE=%#x/%#x/%#x GEMTX=%#x/%#x/%#x EXTPHY0=%#x/%#x/%#x\n",
		 axi_reset, pfe[0], pfe[1], pfe[2], gemtx[0], gemtx[1], gemtx[2],
		 extphy[0], extphy[1], extphy[2]);

	if ((axi_reset & C2K_PFE_AXI_RESET) || !(pfe[0] & C2K_CLK_ENABLE) ||
	    (pfe[2] & C2K_DOMAIN_RESET) || (gemtx[2] & C2K_DOMAIN_RESET))
		return dev_err_probe(dev, -EIO, "PFE/GEM prerequisites are inactive\n");

	return 0;
}

static int comcerto_mdio_wait(void __iomem *base, u32 *status)
{
	return readl_poll_timeout(base + GEM_NSR, *status,
				  *status != U32_MAX && (*status & GEM_NSR_IDLE),
				  10, GEM_MDIO_TIMEOUT_US);
}

static int comcerto_mdio_xfer(struct mii_bus *bus, int phy, int reg, u32 command)
{
	void __iomem *base = bus->priv;
	u32 status;
	int ret;

	if (!FIELD_FIT(GEM_MAN_PHY, phy) || !FIELD_FIT(GEM_MAN_REG, reg))
		return -EINVAL;

	ret = comcerto_mdio_wait(base, &status);
	if (ret) {
		dev_err_ratelimited(bus->parent,
				    "MDIO busy before PHY %d reg %d (NSR=%#x)\n",
				    phy, reg, status);
		return ret;
	}

	command |= GEM_MAN_C22 | GEM_MAN_CODE | FIELD_PREP(GEM_MAN_PHY, phy) |
		   FIELD_PREP(GEM_MAN_REG, reg);
	writel(command, base + GEM_MAN);

	ret = comcerto_mdio_wait(base, &status);
	if (ret) {
		dev_err_ratelimited(bus->parent,
				    "MDIO timeout after command %#x (NSR=%#x)\n",
				    command, status);
		return ret;
	}

	return 0;
}

static int comcerto_mdio_read(struct mii_bus *bus, int phy, int reg)
{
	void __iomem *base = bus->priv;
	int ret;

	ret = comcerto_mdio_xfer(bus, phy, reg, GEM_MAN_READ);
	if (ret)
		return ret;

	return FIELD_GET(GEM_MAN_DATA, readl(base + GEM_MAN));
}

static int comcerto_mdio_write(struct mii_bus *bus, int phy, int reg, u16 val)
{
	return comcerto_mdio_xfer(bus, phy, reg,
				  GEM_MAN_WRITE | FIELD_PREP(GEM_MAN_DATA, val));
}

static int comcerto_mdio_phy_show(struct seq_file *s, void *unused)
{
	struct mii_bus *bus = s->private;

	for_each_available_child_of_node_scoped(bus->dev.of_node, child) {
		int addr, id1, id2, latch, bmsr;

		if (!of_mdiobus_child_is_phy(child))
			continue;

		addr = of_mdio_parse_addr(&bus->dev, child);
		if (addr < 0)
			continue;

		mutex_lock(&bus->mdio_lock);
		id1 = __mdiobus_read(bus, addr, MII_PHYSID1);
		id2 = __mdiobus_read(bus, addr, MII_PHYSID2);
		/* Read twice to clear and then sample the latch-low link bit. */
		latch = __mdiobus_read(bus, addr, MII_BMSR);
		bmsr = __mdiobus_read(bus, addr, MII_BMSR);
		mutex_unlock(&bus->mdio_lock);

		if (id1 < 0 || id2 < 0 || latch < 0 || bmsr < 0) {
			seq_printf(s, "phy=%02x read results (decimal): id1=%d id2=%d bmsr1=%d bmsr2=%d\n",
				   addr, id1, id2, latch, bmsr);
			continue;
		}

		seq_printf(s, "phy=%02x id=0x%04x%04x bmsr1=0x%04x bmsr2=0x%04x",
			   addr, id1, id2, latch, bmsr);
		if (!(id1 | id2) || (id1 == 0xffff && id2 == 0xffff) ||
		    !bmsr || bmsr == 0xffff)
			seq_puts(s, " link=unknown\n");
		else
			seq_printf(s, " link=%s\n", bmsr & BMSR_LSTATUS ? "up" : "down");
	}

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(comcerto_mdio_phy);

static void comcerto_mdio_remove_debugfs(void *entry)
{
	debugfs_remove(entry);
}

static int comcerto_mdio_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	u32 cfg, old_cfg, ncr, status;
	struct dentry *entry;
	void __iomem *base;
	struct mii_bus *bus;
	int ret;

	ret = comcerto_check_handoff(dev);
	if (ret)
		return ret;

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	ncr = readl(base + GEM_NCR);
	old_cfg = readl(base + GEM_NCFGR);
	if (ncr == U32_MAX || old_cfg == U32_MAX)
		return dev_err_probe(dev, -EIO, "invalid GEM control registers\n");

	if (ncr & GEM_NCR_MPE) {
		ret = comcerto_mdio_wait(base, &status);
		if (ret)
			return dev_err_probe(dev, ret,
					     "GEM management port not idle (NSR=%#x)\n",
					     status);
	}

	cfg = u32_replace_bits(old_cfg, GEM_MDC_DIV_224, GEM_NCFGR_MDC);
	if (cfg != old_cfg)
		writel(cfg, base + GEM_NCFGR);
	if (readl(base + GEM_NCFGR) != cfg)
		return dev_err_probe(dev, -EIO, "GEM MDC configuration readback failed\n");

	if (!(ncr & GEM_NCR_MPE))
		writel((ncr & ~GEM_NCR_COMMANDS) | GEM_NCR_MPE, base + GEM_NCR);
	ncr = readl(base + GEM_NCR);
	if (ncr == U32_MAX || !(ncr & GEM_NCR_MPE))
		return dev_err_probe(dev, -EIO, "GEM management enable readback failed\n");

	dev_info(dev, "GEM NCFGR %#010x -> %#010x, MDC /224 (<= %u Hz)\n",
		 old_cfg, cfg, GEM_MDC_MAX_HZ);

	bus = devm_mdiobus_alloc(dev);
	if (!bus)
		return -ENOMEM;

	bus->name = "Comcerto GEM0 MDIO";
	bus->parent = dev;
	bus->priv = base;
	bus->read = comcerto_mdio_read;
	bus->write = comcerto_mdio_write;
	strscpy(bus->id, dev_name(dev), sizeof(bus->id));

	ret = devm_of_mdiobus_register(dev, bus, dev->of_node);
	if (ret)
		return dev_err_probe(dev, ret, "cannot register MDIO bus\n");

	entry = debugfs_create_file(dev_name(dev), 0400, NULL, bus,
				    &comcerto_mdio_phy_fops);
	if (!IS_ERR_OR_NULL(entry))
		return devm_add_action_or_reset(dev, comcerto_mdio_remove_debugfs, entry);

	return 0;
}

static const struct of_device_id comcerto_mdio_of_match[] = {
	{ .compatible = "mindspeed,comcerto2000-gem-mdio" },
	{ }
};
MODULE_DEVICE_TABLE(of, comcerto_mdio_of_match);

static struct platform_driver comcerto_mdio_driver = {
	.probe = comcerto_mdio_probe,
	.driver = {
		.name = "comcerto-mdio",
		.of_match_table = comcerto_mdio_of_match,
	},
};
module_platform_driver(comcerto_mdio_driver);

MODULE_DESCRIPTION("Mindspeed Comcerto 2000 GEM0 MDIO controller");
MODULE_LICENSE("GPL");
