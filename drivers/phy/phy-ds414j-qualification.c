// SPDX-License-Identifier: GPL-2.0-only
#include <linux/of.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>

static int ds414j_phy0_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct phy *phy;
	int ret;

	phy = devm_of_phy_get_by_index(dev, dev->of_node, 0);
	if (IS_ERR(phy))
		return dev_err_probe(dev, PTR_ERR(phy), "acquire PHY0\n");

	ret = phy_init(phy);
	if (!ret) {
		ret = phy_set_mode(phy, PHY_MODE_PCIE);
		if (!ret)
			ret = phy_power_on(phy);
		if (ret)
			phy_exit(phy);
	}

	/* A completed attempt, including a refusal, is never deferred. */
	if (ret) {
		dev_err(dev, "SATA3b PHY0 attempt ended: %d\n", ret);
		return 0;
	}

	platform_set_drvdata(pdev, phy);
	dev_info(dev, "SATA3b PHY0 active until orderly shutdown\n");
	return 0;
}

static void ds414j_phy0_shutdown(struct platform_device *pdev)
{
	struct phy *phy = platform_get_drvdata(pdev);
	int ret;

	if (!phy)
		return;

	ret = phy_power_off(phy);
	if (ret) {
		dev_err(&pdev->dev, "SATA3b HOLD: shutdown not verified: %d\n", ret);
		return;
	}

	ret = phy_exit(phy);
	if (ret)
		dev_err(&pdev->dev, "SATA3b PHY0 exit failed: %d\n", ret);
	platform_set_drvdata(pdev, NULL);
}

static const struct of_device_id ds414j_phy0_of_match[] = {
	{ .compatible = "synology,ds414j-phy0-qualification" },
	{ }
};

static struct platform_driver ds414j_phy0_driver = {
	.probe = ds414j_phy0_probe,
	.shutdown = ds414j_phy0_shutdown,
	.driver = {
		.name = "ds414j-phy0-qualification",
		.of_match_table = ds414j_phy0_of_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(ds414j_phy0_driver);
