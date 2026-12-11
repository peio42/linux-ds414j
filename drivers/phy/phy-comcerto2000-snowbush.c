// SPDX-License-Identifier: GPL-2.0-only
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/of.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/reset.h>

#include "phy-comcerto2000-snowbush-table.h"

#define AXI2_GATE			0x48
#define AXI2_RESET			0x58
#define SERDES_RESET_STATUS		0x04
#define SERDES0_RESET			BIT(0)
#define PCIE_CORE_RESET			0x08
#define AXI2_PCIE0			BIT(0)
#define PCIE0_RESET_MASK		GENMASK(1, 0)

#define SYSTEM_CONFIG			0x1c
#define BOOTSTRAP_STATUS		0x40
#define BOOTSTRAP_OVERRIDE		0x44
#define DEVICE_ID			0x50
#define DS414J_A1_STRAPS			0xf018680a
#define COMCERTO_A1_DEVICE_ID		0x010001a6

#define PHY_STS				0x00
#define PHY_CTRL2			0x08
#define PHY_CTRL3			0x0c
#define PHY_CTRL2_SELECT		GENMASK(1, 0)
#define PHY_CTRL2_LANE_RELEASE		BIT(6)
#define PHY_CTRL2_CMU_RELEASE		BIT(16)
#define PHY_CTRL2_RELEASE_MASK		(PHY_CTRL2_LANE_RELEASE | PHY_CTRL2_CMU_RELEASE)
#define PHY_CTRL2_OWNED_MASK		(PHY_CTRL2_SELECT | PHY_CTRL2_RELEASE_MASK)
#define PHY_STS_CMU_OK			BIT(14)
#define PHY_CMU_CTRL			0x0000
#define PHY_CMU_ENABLE			0x07
#define PHY_A1_RX_TUNING		0x0184
#define PHY_RX_POLARITY			0x0800
#define PHY_TX_POLARITY			0x0808
#define PHY_COMMON_LANE			0x2800
#define CMU_POLL_US			10000
#define CMU_TIMEOUT_US			2000000

struct snowbush {
	struct device *dev;
	struct regmap *clkrst;
	struct regmap *straps;
	struct regmap *ctrl;
	struct reset_control *reset;
	void __iomem *analog;
	bool pcie_mode;
};

static const struct regmap_config snowbush_ctrl_config = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = 4,
	.max_register = PHY_CTRL3,
};

static int snowbush_guard_profile(struct snowbush *sb)
{
	unsigned int system, bootstrap, override, id;
	int ret;

	ret = regmap_read(sb->straps, SYSTEM_CONFIG, &system);
	if (ret)
		return ret;
	ret = regmap_read(sb->straps, BOOTSTRAP_STATUS, &bootstrap);
	if (ret)
		return ret;
	ret = regmap_read(sb->straps, BOOTSTRAP_OVERRIDE, &override);
	if (ret)
		return ret;
	ret = regmap_read(sb->straps, DEVICE_ID, &id);
	if (ret)
		return ret;

	dev_info(sb->dev, "profile: id=%#010x system=%#010x bootstrap=%#010x override=%#010x\n",
		 id, system, bootstrap, override);

	if (id != COMCERTO_A1_DEVICE_ID || system != DS414J_A1_STRAPS ||
	    bootstrap != DS414J_A1_STRAPS || override)
		return -ENODEV;

	return 0;
}

static int snowbush_guard_domain(struct snowbush *sb, bool asserted)
{
	unsigned int gate, axi, core, serdes;
	int reset, ret;

	ret = regmap_read(sb->clkrst, AXI2_GATE, &gate);
	if (ret)
		return ret;
	ret = regmap_read(sb->clkrst, AXI2_RESET, &axi);
	if (ret)
		return ret;
	ret = regmap_read(sb->clkrst, PCIE_CORE_RESET, &core);
	if (ret)
		return ret;
	ret = regmap_read(sb->clkrst, SERDES_RESET_STATUS, &serdes);
	if (ret)
		return ret;
	reset = reset_control_status(sb->reset);
	if (reset < 0)
		return reset;

	dev_info(sb->dev, "domain: gate=%#010x axi-reset=%#010x pcie-reset=%#010x serdes-reset=%#010x phy0-reset=%d expected=%d\n",
		 gate, axi, core, serdes, reset, asserted);

	if (!(gate & AXI2_PCIE0) || (axi & AXI2_PCIE0) ||
	    (core & PCIE0_RESET_MASK) != PCIE0_RESET_MASK ||
	    !!(serdes & SERDES0_RESET) != asserted || reset != asserted)
		return -EIO;

	return 0;
}

static int snowbush_update_ctrl2(struct snowbush *sb, unsigned int mask, unsigned int value)
{
	unsigned int readback;
	int ret;

	ret = regmap_update_bits(sb->ctrl, PHY_CTRL2, mask, value);
	if (ret)
		return ret;
	ret = regmap_read(sb->ctrl, PHY_CTRL2, &readback);
	if (ret)
		return ret;

	dev_info(sb->dev, "CTRL2=%#010x expected %#x under mask %#x\n", readback, value, mask);
	return (readback & mask) == value ? 0 : -EIO;
}

static int snowbush_stop(struct snowbush *sb)
{
	int wrapper, reset, verify, status;

	/* After a partial start, only access the wrapper if still powered. */
	wrapper = snowbush_guard_domain(sb, false);
	if (!wrapper)
		wrapper = snowbush_update_ctrl2(sb, PHY_CTRL2_RELEASE_MASK, 0);

	/* The shared APB reset word is independent of wrapper accessibility. */
	reset = reset_control_assert(sb->reset);
	status = reset_control_status(sb->reset);
	verify = snowbush_guard_domain(sb, true);

	if (reset || status != 1 || verify) {
		dev_err(sb->dev, "HOLD: stop unverified: wrapper=%d reset=%d status=%d domain=%d\n",
			wrapper, reset, status, verify);
		if (reset)
			return reset;
		return status < 0 ? status : (verify ?: -EIO);
	}
	if (wrapper) {
		dev_err(sb->dev, "HOLD: SerDes0 reset verified, wrapper stop unverified: %d\n", wrapper);
		return wrapper;
	}
	else
		dev_info(sb->dev, "SerDes0 stopped: lane/CMU held, SerDes0 and PCIe0 reset verified\n");

	return 0;
}

static int snowbush_start(struct snowbush *sb)
{
	unsigned int val = 0;
	int ret;

	ret = reset_control_deassert(sb->reset);
	if (ret)
		return ret;
	ret = snowbush_guard_domain(sb, false);
	if (ret)
		return ret;

	usleep_range(200, 300);
	/* Synology wrapper settings, followed by its internal 48 MHz data. */
	ret = regmap_write(sb->ctrl, PHY_CTRL3, 0xff3c);
	if (ret)
		return ret;
	ret = snowbush_update_ctrl2(sb, PHY_CTRL2_OWNED_MASK, 0);
	if (ret)
		return ret;

	dev_info(sb->dev, "programming PHY0: internal 48 MHz, A1, polarity 0 (%zu entries)\n",
		 ARRAY_SIZE(snowbush_pcie_48mhz));
	for (size_t i = 0; i < ARRAY_SIZE(snowbush_pcie_48mhz); i++) {
		const struct snowbush_reg *entry = &snowbush_pcie_48mhz[i];

		writel(entry->value, sb->analog + entry->offset);
	}
	writel(0x06, sb->analog + PHY_A1_RX_TUNING);
	writel(0, sb->analog + PHY_RX_POLARITY);
	writel(0, sb->analog + PHY_TX_POLARITY);
	writel(PHY_CMU_ENABLE, sb->analog + PHY_CMU_CTRL);

	ret = snowbush_update_ctrl2(sb, PHY_CTRL2_OWNED_MASK, PHY_CTRL2_CMU_RELEASE);
	if (ret)
		return ret;
	ret = regmap_read(sb->ctrl, PHY_STS, &val);
	if (ret)
		return ret;

	dev_info(sb->dev, "CMU first status=%#010x\n", val);
	if (!(val & PHY_STS_CMU_OK))
		ret = regmap_read_poll_timeout(sb->ctrl, PHY_STS, val, val & PHY_STS_CMU_OK,
					       CMU_POLL_US, CMU_TIMEOUT_US);
	dev_info(sb->dev, "CMU final status=%#010x result=%d\n", val, ret);
	if (ret)
		return ret;

	ret = snowbush_guard_domain(sb, false);
	if (ret)
		return ret;
	writel(0xc3, sb->analog + PHY_COMMON_LANE);
	ret = snowbush_update_ctrl2(sb, PHY_CTRL2_OWNED_MASK, PHY_CTRL2_RELEASE_MASK);
	if (ret)
		return ret;

	ret = snowbush_guard_domain(sb, false);
	if (!ret)
		dev_info(sb->dev, "PHY0 active, PCIe0 core held in reset\n");

	return ret;
}

static int snowbush_power_on(struct phy *phy)
{
	struct snowbush *sb = phy_get_drvdata(phy);
	int ret;

	if (!sb->pcie_mode)
		return -EINVAL;

	ret = snowbush_guard_profile(sb);
	if (!ret)
		ret = snowbush_guard_domain(sb, true);
	if (ret) {
		dev_err(sb->dev, "PHY0 start refused before mutation: %d\n", ret);
		return ret;
	}

	ret = snowbush_start(sb);
	if (ret) {
		dev_err(sb->dev, "PHY0 start failed: %d, rolling back\n", ret);
		if (snowbush_stop(sb)) {
			dev_err(sb->dev, "HOLD: rollback unverified, primary=%d\n", ret);
			return -EUCLEAN;
		}
		dev_info(sb->dev, "rollback confirmed, primary=%d\n", ret);
	}

	return ret;
}

static int snowbush_power_off(struct phy *phy)
{
	return snowbush_stop(phy_get_drvdata(phy));
}

static int snowbush_set_mode(struct phy *phy, enum phy_mode mode, int submode)
{
	struct snowbush *sb = phy_get_drvdata(phy);

	if (mode != PHY_MODE_PCIE || submode)
		return -EINVAL;

	sb->pcie_mode = true;
	return 0;
}

static const struct phy_ops snowbush_ops = {
	.power_on = snowbush_power_on,
	.power_off = snowbush_power_off,
	.set_mode = snowbush_set_mode,
	.owner = THIS_MODULE,
};

static int snowbush_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct phy_provider *provider;
	struct snowbush *sb;
	void __iomem *ctrl;
	struct phy *phy;

	sb = devm_kzalloc(dev, sizeof(*sb), GFP_KERNEL);
	if (!sb)
		return -ENOMEM;

	sb->dev = dev;
	sb->clkrst = syscon_regmap_lookup_by_phandle(dev->of_node, "mindspeed,clk-rst");
	if (IS_ERR(sb->clkrst))
		return dev_err_probe(dev, PTR_ERR(sb->clkrst), "clock/reset syscon\n");

	sb->straps = syscon_regmap_lookup_by_phandle(dev->of_node, "mindspeed,straps");
	if (IS_ERR(sb->straps))
		return dev_err_probe(dev, PTR_ERR(sb->straps), "straps syscon\n");

	sb->analog = devm_platform_ioremap_resource_byname(pdev, "analog");
	if (IS_ERR(sb->analog))
		return dev_err_probe(dev, PTR_ERR(sb->analog), "analog slice\n");

	ctrl = devm_platform_ioremap_resource_byname(pdev, "control");
	if (IS_ERR(ctrl))
		return dev_err_probe(dev, PTR_ERR(ctrl), "PHY wrapper\n");

	sb->ctrl = devm_regmap_init_mmio(dev, ctrl, &snowbush_ctrl_config);
	if (IS_ERR(sb->ctrl))
		return dev_err_probe(dev, PTR_ERR(sb->ctrl), "PHY wrapper regmap\n");

	sb->reset = devm_reset_control_get_exclusive(dev, NULL);
	if (IS_ERR(sb->reset))
		return dev_err_probe(dev, PTR_ERR(sb->reset), "SerDes0 reset\n");

	phy = devm_phy_create(dev, NULL, &snowbush_ops);
	if (IS_ERR(phy))
		return dev_err_probe(dev, PTR_ERR(phy), "create PHY0\n");

	phy_set_drvdata(phy, sb);
	provider = devm_of_phy_provider_register(dev, of_phy_simple_xlate);
	return PTR_ERR_OR_ZERO(provider);
}

static const struct of_device_id snowbush_of_match[] = {
	{ .compatible = "mindspeed,comcerto2000-snowbush-phy0" },
	{ }
};

static struct platform_driver snowbush_driver = {
	.probe = snowbush_probe,
	.driver = {
		.name = "comcerto2000-snowbush-phy0",
		.of_match_table = snowbush_of_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(snowbush_driver);
