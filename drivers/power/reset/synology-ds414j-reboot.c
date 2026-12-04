// SPDX-License-Identifier: GPL-2.0-only
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/serial_reg.h>

#ifdef CONFIG_COMCERTO_DS414J_SMP4
#include <asm/ds414j-smp4.h>
#endif

#define DS414J_REBOOT_CMD	0x43
#define DS414J_UART_STRIDE	4
#define DS414J_TX_TIMEOUT_US	20000

static int ds414j_restart(struct sys_off_data *data)
{
	void __iomem *uart = (__force void __iomem *)data->cb_data;
	void __iomem *lsr = uart + UART_LSR * DS414J_UART_STRIDE;
	u32 status;

#ifdef CONFIG_COMCERTO_DS414J_SMP4
	if (!ds414j_smp4_restart_prepare())
		return NOTIFY_STOP;
#endif

	if (readl_poll_timeout_atomic(lsr, status,
				      status != U32_MAX && (status & UART_LSR_TEMT),
				      10, DS414J_TX_TIMEOUT_US)) {
		pr_emerg("DS414j: restart UART did not become idle\n");
		return NOTIFY_DONE;
	}

	pr_emerg("DS414j: sending restart command on UART0\n");
	/* Select 8N1 and clear DLAB, preserving the bootloader's divisor. */
	writel(UART_LCR_WLEN8, uart + UART_LCR * DS414J_UART_STRIDE);
	writel(DS414J_REBOOT_CMD, uart + UART_TX * DS414J_UART_STRIDE);

	if (readl_poll_timeout_atomic(lsr, status, status & UART_LSR_TEMT,
				      10, DS414J_TX_TIMEOUT_US))
		pr_emerg("DS414j: restart UART did not finish transmitting\n");

	return NOTIFY_DONE;
}

static int ds414j_reboot_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	void __iomem *uart;
	int ret;

	uart = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(uart))
		return PTR_ERR(uart);

	ret = devm_register_restart_handler(dev, ds414j_restart,
					    (__force void *)uart);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to register UART0 restart handler\n");

	dev_info(dev, "UART0 restart handler registered\n");
	return 0;
}

static const struct of_device_id ds414j_reboot_match[] = {
	{ .compatible = "synology,ds414j-uart-reboot" },
	{ }
};

static struct platform_driver ds414j_reboot_driver = {
	.probe = ds414j_reboot_probe,
	.driver = {
		.name = "ds414j-uart-reboot",
		.of_match_table = ds414j_reboot_match,
	},
};
builtin_platform_driver(ds414j_reboot_driver);
