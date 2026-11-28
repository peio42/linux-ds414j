// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/iopoll.h>
#include <linux/mii.h>

#include "pfe.h"

#define GEM0			0x200000
#define GEM_NCR			0x000
#define GEM_NCFGR		0x004
#define GEM_NSR			0x008
#define GEM_TSR			0x014
#define GEM_MAN			0x034
#define GEM_SA1_LOW		0x088
#define GEM_SA1_HIGH		0x08c
#define GEM_TX_FRAMES		0x108
#define GEM_RX_FRAMES		0x158
#define GEM_RX_FCS_ERRORS	0x190
#define GEM_CONTROL		0x7a0

#define GEM_RX_TX_ENABLE	(BIT(2) | BIT(3))
#define GEM_MPE			BIT(4)
#define GEM_MDIO_IDLE		BIT(2)
#define GEM_MDC_DIV_224		GENMASK(20, 18)
#define GEM_FULL_DUPLEX		BIT(1)
#define GEM_GIGABIT		BIT(10)
#define GEM_REMOVE_FCS		BIT(17)
#define GEM_BUS_WIDTH_64	BIT(21)
#define GEM_IGNORE_RX_FCS	BIT(26)
#define GEM_NCFGR_TEST		(GEM_FULL_DUPLEX | GEM_GIGABIT | GEM_MDC_DIV_224 | GEM_BUS_WIDTH_64)
#define GEM_RGMII		BIT(2)
#define GEM_MAN_READ		0x60020000
#define GEM_MAN_WRITE		0x50020000
#define GEM_MAN_PHY		GENMASK(27, 23)
#define GEM_MAN_REG		GENMASK(22, 18)

#define RTL8211E_ADDR		1
#define RTL8211E_ID		0x001cc915
#define RTL8211E_PAGE		0x1f
#define RTL8211E_PCS_LOOPBACK	(BMCR_LOOPBACK | BMCR_SPEED1000 | BMCR_FULLDPLX)

static int pfe_gem_mdio(void __iomem *gem, unsigned int reg, int data)
{
	u32 value, command;
	int ret;

	ret = readl_poll_timeout(gem + GEM_NSR, value, value != U32_MAX &&
				 (value & GEM_MDIO_IDLE), 10, 10000);
	if (ret)
		return ret;
	command = FIELD_PREP(GEM_MAN_PHY, RTL8211E_ADDR) | FIELD_PREP(GEM_MAN_REG, reg);
	command |= data < 0 ? GEM_MAN_READ : GEM_MAN_WRITE | data;
	writel(command, gem + GEM_MAN);
	ret = readl_poll_timeout(gem + GEM_NSR, value, value != U32_MAX &&
				 (value & GEM_MDIO_IDLE), 10, 10000);
	if (ret)
		return ret;
	return data < 0 ? readl(gem + GEM_MAN) & 0xffff : 0;
}

static int pfe_gem_write(void __iomem *gem, unsigned int reg, u32 value)
{
	writel(value, gem + reg);
	return readl(gem + reg) == value ? 0 : -EIO;
}

int comcerto_pfe_gem_prepare_loopback(struct comcerto_pfe *pfe,
				     struct pfe_gem_loopback *loopback)
{
	void __iomem *gem = pfe->cbus + GEM0;
	u32 cfg = GEM_NCFGR_TEST;
	int id1, id2, bmcr, bmsr, ret;

	if (readl(gem + GEM_NCR) != 0)
		return -EIO;

	loopback->gem_touched = true;
	/* Leave the RX FCS for the Barebox packet path in the follow-up test. */
	if (!IS_ENABLED(CONFIG_COMCERTO_PFE_B4_5B_1))
		cfg |= GEM_REMOVE_FCS;
	ret = pfe_gem_write(gem, GEM_CONTROL, GEM_RGMII);
	ret = ret ?: pfe_gem_write(gem, GEM_NCFGR, cfg);
	ret = ret ?: pfe_gem_write(gem, GEM_SA1_LOW, 0x00000002);
	ret = ret ?: pfe_gem_write(gem, GEM_SA1_HIGH, 0x00000100);
	ret = ret ?: pfe_gem_write(gem, GEM_NCR, GEM_MPE);
	if (ret)
		return ret;

	if (pfe_gem_mdio(gem, RTL8211E_PAGE, -1) != 0)
		return dev_err_probe(pfe->dev, -ENODEV, "B4.5b PHY1 is not on page zero\n");
	id1 = pfe_gem_mdio(gem, MII_PHYSID1, -1);
	id2 = pfe_gem_mdio(gem, MII_PHYSID2, -1);
	if (id1 < 0 || id2 < 0 || ((u32)id1 << 16 | id2) != RTL8211E_ID)
		return dev_err_probe(pfe->dev, -ENODEV, "B4.5b PHY1 IDs %#x/%#x\n", id1, id2);

	bmcr = pfe_gem_mdio(gem, MII_BMCR, -1);
	if (bmcr < 0 || bmcr == 0xffff ||
	    (bmcr & (BMCR_RESET | BMCR_PDOWN | BMCR_ISOLATE | BMCR_LOOPBACK)))
		return dev_err_probe(pfe->dev, -EIO, "B4.5b invalid PHY1 BMCR %#x\n", bmcr);
	loopback->saved_bmcr = bmcr & ~BMCR_ANRESTART;
	loopback->phy_touched = true;
	ret = pfe_gem_mdio(gem, MII_BMCR, RTL8211E_PCS_LOOPBACK);
	if (ret)
		return ret;
	bmcr = pfe_gem_mdio(gem, MII_BMCR, -1);
	if (bmcr != RTL8211E_PCS_LOOPBACK)
		return dev_err_probe(pfe->dev, -EIO, "B4.5b PCS loopback BMCR %#x\n", bmcr);

	/* Like genphy_loopback(), wait for loopback link before admitting a frame. */
	ret = read_poll_timeout(pfe_gem_mdio, bmsr,
				 bmsr < 0 || (bmsr != 0xffff && (bmsr & BMSR_LSTATUS)),
				 5000, 500000, true, gem, MII_BMSR, -1);
	if (ret || bmsr < 0)
		return dev_err_probe(pfe->dev, ret ?: bmsr, "B4.5b PCS loopback link unavailable (BMSR=%#x)\n",
				     bmsr);

	dev_info(pfe->dev, "B4.5b RTL8211E PHY1 PCS loopback BMCR=%#x (was %#x) BMSR=%#x\n",
		 bmcr, loopback->saved_bmcr, bmsr);
	return 0;
}

int comcerto_pfe_gem_enable(struct comcerto_pfe *pfe, bool rx, bool tx)
{
	u32 ncr = GEM_MPE | (rx ? BIT(2) : 0) | (tx ? BIT(3) : 0);

	return pfe_gem_write(pfe->cbus + GEM0, GEM_NCR, ncr);
}

int comcerto_pfe_gem_restore(struct comcerto_pfe *pfe, struct pfe_gem_loopback *loopback)
{
	void __iomem *gem = pfe->cbus + GEM0;
	int ret = 0, value;

	if (!loopback->gem_touched)
		return 0;
	if (readl(gem + GEM_NCR) & GEM_RX_TX_ENABLE)
		return -EBUSY;
	if (loopback->phy_touched) {
		ret = pfe_gem_mdio(gem, MII_BMCR, loopback->saved_bmcr);
		if (!ret) {
			value = pfe_gem_mdio(gem, MII_BMCR, -1);
			if (value < 0 || (value & ~BMCR_ANRESTART) != loopback->saved_bmcr)
				ret = -EIO;
			else
				dev_info(pfe->dev, "B4.5b PHY1 BMCR restored to %#x\n", value);
		}
	}

	value = pfe_gem_write(gem, GEM_NCR, 0);
	return ret ?: value;
}

u32 comcerto_pfe_gem_sample(struct comcerto_pfe *pfe, const char *phase)
{
	void __iomem *gem = pfe->cbus + GEM0;
	u32 tx = readl(gem + GEM_TX_FRAMES);
	u32 rx = readl(gem + GEM_RX_FRAMES);
	u32 cfg;

	if (IS_ENABLED(CONFIG_COMCERTO_PFE_B4_5B_1)) {
		cfg = readl(gem + GEM_NCFGR);
		dev_info(pfe->dev,
			 "B4.5b.1 %s GEM0 NCFGR=%08x CONTROL=%08x FCS_REMOVE=%u IGNORE_RX_FCS=%u RX_FCS_ERRORS=%u\n",
			 phase, cfg, readl(gem + GEM_CONTROL), !!(cfg & GEM_REMOVE_FCS),
			 !!(cfg & GEM_IGNORE_RX_FCS), readl(gem + GEM_RX_FCS_ERRORS));
	}

	/* RMON may clear on read. Collect these only in the isolated test. */
	dev_info(pfe->dev, "B4.5b %s GEM0 NCR=%08x TSR=%08x TX_FRAMES=%u RX_FRAMES=%u\n",
		 phase, readl(gem + GEM_NCR), readl(gem + GEM_TSR), tx, rx);
	return tx;
}
