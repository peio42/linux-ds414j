// SPDX-License-Identifier: GPL-2.0-only
#include <linux/bitops.h>
#include <linux/mfd/syscon.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/reset-controller.h>

#define COMCERTO_SERDES_RESET	0x04
#define COMCERTO_SERDES0_RESET	BIT(0)
#define COMCERTO_PCIE_RESET 0x08
#define COMCERTO_PCIE_PAIR GENMASK(1, 0)

struct comcerto_serdes_reset {
	struct reset_controller_dev rcdev;
	struct regmap *map;
	struct mutex lock;
};

static struct comcerto_serdes_reset *to_serdes_reset(struct reset_controller_dev *rcdev)
{
	return container_of(rcdev, struct comcerto_serdes_reset, rcdev);
}

static int comcerto_reset_update(struct reset_controller_dev *rcdev,
				 unsigned long id, bool asserted)
{
	struct comcerto_serdes_reset *rst = to_serdes_reset(rcdev);
	unsigned int reg, mask, before, after;
	int ret;

	if (id > 1)
		return -EINVAL;
	reg = id ? COMCERTO_PCIE_RESET : COMCERTO_SERDES_RESET;
	mask = id ? COMCERTO_PCIE_PAIR : COMCERTO_SERDES0_RESET;
	mutex_lock(&rst->lock);
	ret = regmap_read(rst->map, reg, &before);
	if (!ret && id && (before & mask) != 0 && (before & mask) != mask)
		ret = -EUCLEAN;
	if (!ret)
		ret = regmap_update_bits(rst->map, reg, mask, asserted ? mask : 0);
	if (!ret)
		ret = regmap_read(rst->map, reg, &after);
	if (!ret && ((after & mask) != (asserted ? mask : 0) ||
		     (after & ~mask) != (before & ~mask)))
		ret = -EIO;
	mutex_unlock(&rst->lock);
	return ret;
}

static int comcerto_serdes_assert(struct reset_controller_dev *rcdev, unsigned long id)
{
	return comcerto_reset_update(rcdev, id, true);
}

static int comcerto_serdes_deassert(struct reset_controller_dev *rcdev, unsigned long id)
{
	return comcerto_reset_update(rcdev, id, false);
}

static int comcerto_serdes_status(struct reset_controller_dev *rcdev, unsigned long id)
{
	unsigned int val, mask;
	int ret;

	if (id > 1)
		return -EINVAL;
	mask = id ? COMCERTO_PCIE_PAIR : COMCERTO_SERDES0_RESET;
	ret = regmap_read(to_serdes_reset(rcdev)->map,
			  id ? COMCERTO_PCIE_RESET : COMCERTO_SERDES_RESET, &val);
	if (ret)
		return ret;
	val &= mask;
	return val == mask ? 1 : (val == 0 ? 0 : -EUCLEAN);
}

static const struct reset_control_ops comcerto_serdes_reset_ops = {
	.assert = comcerto_serdes_assert,
	.deassert = comcerto_serdes_deassert,
	.status = comcerto_serdes_status,
};

static int comcerto_serdes_reset_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct comcerto_serdes_reset *rst;

	rst = devm_kzalloc(dev, sizeof(*rst), GFP_KERNEL);
	if (!rst)
		return -ENOMEM;

	rst->map = syscon_regmap_lookup_by_phandle(dev->of_node, "mindspeed,clk-rst");
	if (IS_ERR(rst->map))
		return dev_err_probe(dev, PTR_ERR(rst->map), "clock/reset syscon\n");

	mutex_init(&rst->lock);
	rst->rcdev.dev = dev;
	rst->rcdev.ops = &comcerto_serdes_reset_ops;
	rst->rcdev.nr_resets = 2;

	return devm_reset_controller_register(dev, &rst->rcdev);
}

static const struct of_device_id comcerto_serdes_reset_of_match[] = {
	{ .compatible = "mindspeed,comcerto2000-serdes-reset" },
	{ }
};

static struct platform_driver comcerto_serdes_reset_driver = {
	.probe = comcerto_serdes_reset_probe,
	.driver = {
		.name = "comcerto2000-serdes-reset",
		.of_match_table = comcerto_serdes_reset_of_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(comcerto_serdes_reset_driver);
