// SPDX-License-Identifier: GPL-2.0-only
/* Comcerto 2000 local PCIe0 identification, no host bridge is registered. */
#include <linux/bitfield.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pci_regs.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <linux/sched.h>

#define CORE_RESET 0x08
#define SERDES_RESET 0x04
#define AXI_GATE 0x48
#define AXI_RESET 0x58
#define CORE_PAIR GENMASK(1, 0)

struct c2k_pcie {
	struct device *dev;
	void __iomem *dbi;
	struct regmap *app, *clkrst;
	struct reset_control *core;
	struct phy *phy;
	bool init_ref, power_ref, core_released, hold;
};

static int witness(struct c2k_pcie *p, struct regmap *map, u32 reg, u32 mask, u32 expected)
{
	unsigned int value;
	int ret = regmap_read(map, reg, &value);

	if (ret)
		return ret;
	dev_info(p->dev, "guard offset=%#x value=%#010x mask=%#x expected=%#x\n",
		 reg, value, mask, expected);
	return (value & mask) == expected ? 0 : -EIO;
}

static int domain(struct c2k_pcie *p, bool phy_active, bool core_active)
{
	int ret;

	ret = witness(p, p->clkrst, AXI_GATE, 1, 1);
	if (!ret) ret = witness(p, p->clkrst, AXI_RESET, 1, 0);
	if (!ret) ret = witness(p, p->clkrst, SERDES_RESET, 1, phy_active ? 0 : 1);
	if (!ret) ret = witness(p, p->clkrst, CORE_RESET, CORE_PAIR, core_active ? 0 : CORE_PAIR);
	return ret;
}

static int app_guard(struct c2k_pcie *p)
{
	int ret = witness(p, p->app, 0x00, 0xf, 4);

	if (!ret) ret = witness(p, p->app, 0x14, 3, 0);
	if (!ret) ret = witness(p, p->app, 0x40, GENMASK(16, 15), 0);
	if (!ret) ret = witness(p, p->app, 0x104, GENMASK(12, 0), 0);
	return ret;
}

static int identify(struct c2k_pcie *p)
{
	u32 v;

#define LOCAL_READ(off) ({ u32 _v = readl(p->dbi + (off)); \
	dev_info(p->dev, "DBI[%#04x]=%#010x\n", (off), _v); _v; })
	v = LOCAL_READ(0x00);
	if (v != 0x01a618dc) return -ENODEV;
	v = LOCAL_READ(0x04);
	if ((v & 7) || !(v & BIT(20)) || (v & 0xf9000000)) return -EIO;
	v = LOCAL_READ(0x0c);
	if (((v >> 16) & 0x7f) != 1) return -ENODEV;
	v = LOCAL_READ(0x34);
	if ((v & 0xff) != 0x40) return -ENODEV;
	v = LOCAL_READ(0x40);
	if ((v & 0xffff) != 0x5001) return -ENODEV;
	v = LOCAL_READ(0x50);
	if ((v & 0xffff) != 0x7005) return -ENODEV;
	v = LOCAL_READ(0x70);
	if ((v & 0xffff) != 0x0010 || ((v >> 16) & 0xff) != 0x42) return -ENODEV;
#undef LOCAL_READ
	return 0;
}

/* Called at most once after an uncertain transition. No DBI is used here. */
static int return_safe(struct c2k_pcie *p)
{
	int ret;

	if (p->hold)
		return -EUCLEAN;
	if (p->core_released) {
		ret = reset_control_assert(p->core);
		if (ret || reset_control_status(p->core) != 1) {
			p->hold = true;
			return ret ?: -EUCLEAN;
		}
		p->core_released = false;
		dev_info(p->dev, "core reset confirmed\n");
	}
	if (p->power_ref) {
		ret = domain(p, true, false);
		if (ret) goto hold;
		ret = phy_power_off(p->phy);
		if (ret) goto hold;
		p->power_ref = false;
		ret = domain(p, false, false);
		if (ret) goto hold;
	}
	if (p->init_ref) {
		ret = phy_exit(p->phy);
		if (ret) goto hold;
		p->init_ref = false;
	}
	dev_info(p->dev, "return safe: core and PHY stopped; references balanced\n");
	return 0;
hold:
	p->hold = true;
	return ret;
}

static int no_defer(int ret)
{
	return ret == -EPROBE_DEFER ? -ENODEV : ret;
}

/* Only the task registering this driver may enter the single local probe. */
static struct task_struct *probe_task;

static int c2k_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct c2k_pcie *p;
	int ret, back;

	if (cmpxchg(&probe_task, current, NULL) != current) {
		dev_err(dev, "probe refused outside synchronous registration\n");
		return -ENODEV;
	}
	if (!of_machine_is_compatible("synology,ds414j")) return -ENODEV;
	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	if (!p) return -ENOMEM;
	p->dev = dev;
	p->dbi = devm_platform_ioremap_resource_byname(pdev, "dbi");
	if (IS_ERR(p->dbi)) return PTR_ERR(p->dbi);
	p->app = syscon_regmap_lookup_by_phandle(dev->of_node, "mindspeed,pcie-app");
	if (IS_ERR(p->app)) return dev_err_probe(dev, no_defer(PTR_ERR(p->app)), "APP syscon\n");
	p->clkrst = syscon_regmap_lookup_by_phandle(dev->of_node, "mindspeed,clk-rst");
	if (IS_ERR(p->clkrst)) return dev_err_probe(dev, no_defer(PTR_ERR(p->clkrst)), "clock/reset syscon\n");
	p->core = devm_reset_control_get_exclusive(dev, "core");
	if (IS_ERR(p->core)) return dev_err_probe(dev, no_defer(PTR_ERR(p->core)), "core reset\n");
	p->phy = devm_phy_get(dev, "pcie");
	if (IS_ERR(p->phy)) return dev_err_probe(dev, no_defer(PTR_ERR(p->phy)), "PHY0\n");
	platform_set_drvdata(pdev, p);
	ret = domain(p, false, false);
	if (ret || reset_control_status(p->core) != 1) return ret ?: -EUCLEAN;
	ret = phy_init(p->phy);
	if (ret) return ret == -EPROBE_DEFER ? -EIO : ret;
	p->init_ref = true;
	ret = phy_set_mode(p->phy, PHY_MODE_PCIE);
	if (ret) goto fail;
	ret = phy_power_on(p->phy);
	if (ret) {
		if (ret == -EUCLEAN || domain(p, false, false)) {
			p->hold = true;
			goto fail;
		}
		goto fail;
	}
	p->power_ref = true;
	ret = domain(p, true, false);
	if (!ret) ret = app_guard(p);
	if (ret) goto fail;
	/* A failed deassert is never retried; its outcome may be uncertain. */
	ret = reset_control_deassert(p->core);
	if (ret) { p->hold = true; goto fail; }
	p->core_released = true;
	if (reset_control_status(p->core) != 0) { p->hold = true; ret = -EUCLEAN; goto fail; }
	dev_info(dev, "core released and verified\n");
	ret = domain(p, true, true);
	if (!ret) ret = app_guard(p);
	if (!ret) ret = identify(p);
fail:
	back = return_safe(p);
	if (back) dev_err(dev, "HOLD primary=%d return=%d\n", ret, back);
	else if (ret) dev_err(dev, "probe failed primary=%d rollback confirmed\n", ret);
	else dev_info(dev, "P2 probe complete, bound and stopped\n");
	return back ?: (ret == -EPROBE_DEFER ? -EIO : ret);
}

static void c2k_remove(struct platform_device *pdev)
{
	struct c2k_pcie *p = platform_get_drvdata(pdev);
	int ret = return_safe(p);
	if (ret) dev_err(p->dev, "HOLD remove: %d\n", ret);
}

static void c2k_shutdown(struct platform_device *pdev)
{
	struct c2k_pcie *p = platform_get_drvdata(pdev);
	int ret = return_safe(p);
	if (ret) dev_err(p->dev, "HOLD shutdown: %d\n", ret);
}

static const struct of_device_id c2k_of_match[] = {
	{ .compatible = "mindspeed,comcerto2000-pcie" }, { }
};
static struct platform_driver c2k_driver = {
	.probe = c2k_probe, .remove = c2k_remove, .shutdown = c2k_shutdown,
	.driver = { .name = "comcerto2000-pcie", .of_match_table = c2k_of_match,
		    .probe_type = PROBE_FORCE_SYNCHRONOUS,
		    .suppress_bind_attrs = true },
};
static int __init c2k_init(void)
{
	int ret;

	WRITE_ONCE(probe_task, current);
	ret = platform_driver_register(&c2k_driver);
	WRITE_ONCE(probe_task, NULL);
	return ret;
}
module_init(c2k_init);

static void __exit c2k_exit(void)
{
	platform_driver_unregister(&c2k_driver);
}
module_exit(c2k_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Comcerto 2000 PCIe0 local identification");
