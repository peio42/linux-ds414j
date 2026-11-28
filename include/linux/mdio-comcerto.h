/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_MDIO_COMCERTO_H
#define _LINUX_MDIO_COMCERTO_H

#include <linux/bitfield.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/phy.h>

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

static inline int comcerto_mdio_wait(void __iomem *base, u32 *status)
{
	return readl_poll_timeout(base + GEM_NSR, *status,
				  *status != U32_MAX && (*status & GEM_NSR_IDLE),
				  10, GEM_MDIO_TIMEOUT_US);
}

static inline int comcerto_mdio_xfer(struct mii_bus *bus, int phy, int reg, u32 command)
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

static inline int comcerto_mdio_read(struct mii_bus *bus, int phy, int reg)
{
	void __iomem *base = bus->priv;
	int ret;

	ret = comcerto_mdio_xfer(bus, phy, reg, GEM_MAN_READ);
	if (ret)
		return ret;

	return FIELD_GET(GEM_MAN_DATA, readl(base + GEM_MAN));
}

static inline int comcerto_mdio_write(struct mii_bus *bus, int phy, int reg, u16 val)
{
	return comcerto_mdio_xfer(bus, phy, reg,
				  GEM_MAN_WRITE | FIELD_PREP(GEM_MAN_DATA, val));
}

#endif
