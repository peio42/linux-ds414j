// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bits.h>
#include <linux/compiler.h>
#include <linux/types.h>

#ifdef CONFIG_COMCERTO_PFE_B4_6A
#include <linux/libfdt.h>
#endif

#ifdef CONFIG_COMCERTO_DS414J_SMP2B
#include <asm/ds414j-smp2b.h>
#endif

#if defined(CONFIG_COMCERTO_PFE_H2_2C) || defined(CONFIG_COMCERTO_PFE_H2_3)
#include "ds414j-h2c.h"
#endif

#ifdef CONFIG_COMCERTO_PFE_H2_2C
#define H2_LABEL "H2.2c"
#else
#define H2_LABEL "H2.2b"
#endif

#ifdef CONFIG_COMCERTO_PFE_B4_7A
#define H1_IMAGE_END		0x07000000
#else
#define H1_IMAGE_END		0x06400000
#endif

#define UART1			0x96400000
#define UART_LSR		0x14
#define UART_LSR_THRE		0x20
#define UART_POLLS		100000

#define SOC_ID			0x90470050
#define CLK_RST			0x904b0000
#define AXI_RESET_1		(CLK_RST + 0x054)
#define PFE_SYS_RESET		0x8
#define L2_CTRL			0xfff10100

#define COPY			0x9c280000
#define NOCOPY			0x9c350000
#define GEM0_NCR		0x9c200000
#define EGPI1_CTRL		0x9c210004
#define EGPI1_FIFO_DEBUG	0x9c210058
#define EGPI1_TX_FIELDS		0x1f83fe00
#define TMU_FIFO		0x9c310010
#define CLASS_PE_STATUS		0x9c320118
#define BMU1_CTRL		0x9c240004
#define BMU2_CTRL		0x9c250004
#define BMU1_REMAINING		0x9c240048
#define BMU2_REMAINING		0x9c250048

#define RX_RING			0x03e80000
#define TX_RING			0x03e80400
#define RX_BUFFERS		0x03e40000
#define TX_BUFFERS		0x03e60000
#define BD_OWN			0x80000000
#define BD_RX			0x00100000
#define BD_LEN			0x0000ffff
#define BD_COUNT		64
#define BD_BYTES		16
#define BUFFER_BYTES		2048

/* Barebox's A9 private clocksource counts down with no prescaler. */
#define TIMER_COUNTER		0xfff00604
#define TIMER_CONTROL		0xfff00608
#define TIMER_HZ		300000000U
#define TIMER_POLLS		0x04000000
#define TIMER_STALL_POLLS	4096

struct h1_reg {
	u32 addr;
	u32 value;
};

struct h1_transition {
	u32 addr;
	u32 before;
	u32 after;
};

/* Includes the first step so the same table can verify all final controls. */
static const struct h1_transition b2[] = {
	{ GEM0_NCR,	0x1c, 0x18 },
	{ GEM0_NCR,	0x18, 0x10 },
	{ EGPI1_CTRL,	1, 0 },
	{ 0x9c320004,	1, 0 },		/* CLASS */
	{ 0x9c310104,	0xf, 0 },	/* TMU */
	{ 0x9c360004,	1, 0 },		/* UTIL */
	{ 0x9c290004,	1, 0 },		/* HGPI */
	{ COPY + 0x20,	1, 0 },		/* RX */
	{ COPY + 0x04,	1, 0 },		/* TX */
};

static const u32 nocopy_offsets[] = {
	0x04, 0x08, 0x10, 0x14, 0x20, 0x24, 0x30, 0x34, 0x38, 0x40, 0x48, 0x4c,
};

static const u32 witnesses[] = {
	COPY + 0x08, COPY + 0x10, COPY + 0x14, COPY + 0x24,
	COPY + 0x30, COPY + 0x40, COPY + 0x48, COPY + 0x4c,
	TMU_FIFO, EGPI1_FIFO_DEBUG, BMU1_REMAINING, BMU2_REMAINING,
};

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

struct h1_snapshot {
	u32 csr[COUNT(witnesses)];
	u32 rx[BD_COUNT * BD_BYTES / sizeof(u32)];
	u32 tx[BD_COUNT * BD_BYTES / sizeof(u32)];
};

/* Physical addresses before the ARM decompressor creates a mapping. */
static u32 h1_read(u32 addr)
{
	return *(volatile u32 *)(unsigned long)addr;
}

static void h1_store(u32 addr, u32 value)
{
	*(volatile u32 *)(unsigned long)addr = value;
}

static void h1_barrier(void)
{
	asm volatile("dsb sy" : : : "memory");
}

static void h1_putc(char c)
{
	unsigned int i;
	u32 status;

	for (i = 0; i < UART_POLLS; i++) {
		status = h1_read(UART1 + UART_LSR);
		if (status != ~0U && (status & UART_LSR_THRE)) {
			h1_store(UART1, c);
			return;
		}
	}
}

static void h1_puts(const char *s)
{
	while (*s)
		h1_putc(*s++);
}

static void h1_hex(u32 value)
{
	static const char hex[] = "0123456789abcdef";
	int shift;

	for (shift = 28; shift >= 0; shift -= 4)
		h1_putc(hex[(value >> shift) & 0xf]);
}

#ifdef CONFIG_COMCERTO_DS414J_SMP2B
static void smp2b_sample_early(struct smp2b_sample *s)
{
	unsigned int i;

	smp2b_read_cpu(s);
#define READ_CLK(name, off) s->name = h1_read(SMP2B_CLK_BASE + (off));
#define READ_GPIO(name, off) s->name = h1_read(SMP2B_GPIO_BASE + (off));
#define READ_L2(name, off) s->name = h1_read(SMP2B_L2_BASE + (off));
#define READ_PRIV(name, off) s->name = h1_read(SMP2B_PRIV_BASE + (off));
#define READ_GICD(name, off) s->name = h1_read(SMP2B_GICD_BASE + (off));
	SMP2B_CLK(READ_CLK)
	SMP2B_GPIO(READ_GPIO)
	SMP2B_L2(READ_L2)
	if (smp2b_has_private(s)) {
		SMP2B_PRIV(READ_PRIV)
		SMP2B_GICD(READ_GICD)
		SMP2B_READ_GT(s, h1_read, SMP2B_PRIV_BASE);
		s->private_valid = true;
	}
#undef READ_CLK
#undef READ_GPIO
#undef READ_L2
#undef READ_PRIV
#undef READ_GICD

	if (s->gpio & BIT(4)) {
		for (i = 0; i < COUNT(s->ddr); i++) {
			/* PA zero is valid here. Do not dereference a C null pointer. */
			asm volatile("ldr %0, [%1]" : "=r" (s->ddr[i])
				     : "r" (i * sizeof(u32)) : "memory");
		}
		s->ddr_valid = true;
	}
}

static void smp2b_print_early(const char *point, const struct smp2b_sample *s)
{
	unsigned int i;

	h1_puts(point);
	h1_puts(" begin");
#define PRINT(name, ...) do {				\
	h1_puts(" " #name "=");				\
	h1_hex(s->name);					\
} while (0);
	SMP2B_CPU(PRINT)
	PRINT(cpsr)
	SMP2B_CLK(PRINT)
	SMP2B_GPIO(PRINT)
	SMP2B_L2(PRINT)
	if (s->private_valid) {
		SMP2B_PRIV(PRINT)
		SMP2B_GICD(PRINT)
		if (s->gt_valid) {
			h1_puts(" gt=");
			h1_hex(s->gt_hi);
			h1_hex(s->gt_lo);
		} else {
			h1_puts(" gt=unavailable");
		}
	} else {
		h1_puts(" private=unavailable");
	}
#undef PRINT
	if (s->ddr_valid) {
		for (i = 0; i < COUNT(s->ddr); i++) {
			h1_puts(" ddr_");
			h1_hex(i * sizeof(u32));
			h1_putc('=');
			h1_hex(s->ddr[i]);
		}
	} else {
		h1_puts(" ddr=unavailable");
	}
	h1_puts(" end\r\n");
}
#endif

static __noreturn void h1_fail(const char *stage, u32 addr, u32 want, u32 got)
{
#ifdef CONFIG_COMCERTO_PFE_H2_DIAG
	h1_puts(H2_LABEL " REFUSED ");
#else
	h1_puts("H1 FAIL ");
#endif
	h1_puts(stage);
	h1_puts(" addr=");
	h1_hex(addr);
	h1_puts(" expected=");
	h1_hex(want);
	h1_puts(" actual=");
	h1_hex(got);
	h1_puts("\r\n");
#ifdef CONFIG_COMCERTO_PFE_H2_DIAG
	h1_puts(H2_LABEL " PARK\r\n");
#endif
	h1_barrier();
	for (;;)
		asm volatile("wfe");
}

static void h1_expect(const char *stage, u32 addr, u32 want)
{
	u32 actual = h1_read(addr);

	if (actual != want)
		h1_fail(stage, addr, want, actual);
}

static void h1_change(const char *stage, const struct h1_transition *step)
{
	h1_expect(stage, step->addr, step->before);
	h1_barrier();
	h1_store(step->addr, step->after);
	h1_barrier();
	h1_expect(stage, step->addr, step->after);
}

#define H1_APB_PROFILE							\
	{ AXI_RESET_1, 0 }, { CLK_RST + 0x044, 0xff },			\
	{ CLK_RST + 0x100, 3 }, { CLK_RST + 0x104, 2 }, { CLK_RST + 0x108, 0 }, \
	{ CLK_RST + 0x130, 5 }, { CLK_RST + 0x134, 0xc }, { CLK_RST + 0x138, 0 }

static void h1_check_apb(void)
{
	static const struct h1_reg profile[] = {
		H1_APB_PROFILE,
	};
	unsigned int i;

	for (i = 0; i < COUNT(profile); i++)
		h1_expect("APB", profile[i].addr, profile[i].value);
}

static void h1_wait(u32 ticks)
{
	u32 start = h1_read(TIMER_COUNTER), last = start;
	unsigned int poll, stalled = 0;
	u32 now;

	for (poll = 0; poll < TIMER_POLLS; poll++) {
		now = h1_read(TIMER_COUNTER);
		if (start - now >= ticks)
			return;
		if (now != last)
			stalled = 0;
		else if (++stalled == TIMER_STALL_POLLS)
			break;
		last = now;
	}
	h1_fail("timer-stalled", TIMER_COUNTER, ticks, start - last);
}

static void h1_check_unused(void)
{
	static const u32 other_mac[] = { 0x9c220000, 0x9c330000 };
	unsigned int i;
	u32 ncr;

	h1_expect("HIF version", COPY, 0x10);
	h1_expect("Copy IRQ", COPY + 0x38, 0);
	h1_expect("EGPI2", 0x9c230004, 0);
	h1_expect("EGPI3", 0x9c340004, 0);
	for (i = 0; i < COUNT(other_mac); i++) {
		ncr = h1_read(other_mac[i]);
		if (ncr & 0xc)
			h1_fail("other GEM", other_mac[i], 0, ncr);
	}
	for (i = 0; i < COUNT(nocopy_offsets); i++)
		h1_expect("NoCopy", NOCOPY + nocopy_offsets[i], 0);
}

static void h1_check_cursor(u32 addr, u32 base)
{
	u32 cursor = h1_read(addr);

	if (cursor - base >= BD_COUNT * BD_BYTES || (cursor & (BD_BYTES - 1)))
		h1_fail("Copy cursor", addr, base, cursor);
}

#ifndef CONFIG_COMCERTO_PFE_H2_DIAG
static void h1_check_idle(void)
{
	u32 fifo;

	h1_expect("TMU ingress", TMU_FIFO, 0);
	fifo = h1_read(EGPI1_FIFO_DEBUG);
	if (fifo & EGPI1_TX_FIELDS)
		h1_fail("EGPI1 TX fields", EGPI1_FIFO_DEBUG, 0, fifo);
	h1_expect("BMU1 control", BMU1_CTRL, 1);
	h1_expect("BMU2 control", BMU2_CTRL, 1);
	h1_expect("BMU1 remaining", BMU1_REMAINING, 256);
	h1_expect("BMU2 remaining", BMU2_REMAINING, 3072);
}
#endif

static void h1_check_rings(void)
{
	unsigned int i;

	h1_expect("RX BDP", COPY + 0x24, RX_RING);
	h1_expect("TX BDP", COPY + 0x10, TX_RING);
	h1_check_cursor(COPY + 0x40, RX_RING);
	h1_check_cursor(COPY + 0x08, TX_RING);
	for (i = 0; i < BD_COUNT; i++) {
		u32 rx = RX_RING + i * BD_BYTES;
		u32 tx = TX_RING + i * BD_BYTES;
		u32 next = ((i + 1) % BD_COUNT) * BD_BYTES;
		u32 ctrl = h1_read(rx);

		if ((ctrl & BD_OWN) && (ctrl & (BD_RX | BD_LEN)) != (BD_RX | BUFFER_BYTES))
			h1_fail("RX offered control", rx, BD_RX | BUFFER_BYTES, ctrl);
		h1_expect("RX data", rx + 8, RX_BUFFERS + i * BUFFER_BYTES);
		h1_expect("RX next", rx + 12, RX_RING + next);
		h1_expect("TX data", tx + 8, TX_BUFFERS + i * BUFFER_BYTES);
		h1_expect("TX next", tx + 12, TX_RING + next);
	}
}

static void h1_sample(struct h1_snapshot *sample)
{
	unsigned int i;

	for (i = 0; i < COUNT(witnesses); i++) {
		sample->csr[i] = h1_read(witnesses[i]);
		if (sample->csr[i] == ~0U)
			h1_fail("witness inaccessible", witnesses[i], 0, sample->csr[i]);
	}
	for (i = 0; i < COUNT(sample->rx); i++) {
		sample->rx[i] = h1_read(RX_RING + i * sizeof(u32));
		sample->tx[i] = h1_read(TX_RING + i * sizeof(u32));
	}
	for (i = 0; i < BD_COUNT; i++) {
		u32 ctrl = sample->tx[i * BD_BYTES / sizeof(u32)];

		if (ctrl & BD_OWN)
			h1_fail("TX OWN", TX_RING + i * BD_BYTES, 0, ctrl);
	}
}

static void h1_check_sample(const struct h1_snapshot *sample)
{
	unsigned int i;

	for (i = 0; i < COUNT(witnesses); i++)
		h1_expect("witness changed", witnesses[i], sample->csr[i]);
	for (i = 0; i < COUNT(sample->rx); i++) {
		h1_expect("RX ring changed", RX_RING + i * sizeof(u32), sample->rx[i]);
		h1_expect("TX ring changed", TX_RING + i * sizeof(u32), sample->tx[i]);
	}
}

#ifdef CONFIG_COMCERTO_PFE_H2_2C
struct h2c_entry;
static __noreturn void h2c_run(struct h2c_entry *log);
#define H2C_ARGUMENT , struct h2c_entry *log
#else
#define H2C_ARGUMENT
#endif

#ifdef CONFIG_COMCERTO_PFE_H2_2B
static __noreturn void h2_run(void);
#elif !defined(CONFIG_COMCERTO_PFE_H2_DIAG) && defined(CONFIG_COMCERTO_PFE_B4_6A)
static void h1_preserve_mac(u32 fdt_addr)
{
	void *fdt = (void *)(unsigned long)fdt_addr;
	u32 low = h1_read(GEM0_NCR + 0x88);
	u32 high = h1_read(GEM0_NCR + 0x8c) & 0xffff;
	const u8 *configured;
	u8 mac[] = { low, low >> 8, low >> 16, low >> 24, high, high >> 8 };
	int port, len, ret;

	port = fdt_path_offset(fdt, "/pfe@9c000000/ethernet-port");
	if (port < 0)
		h1_fail("Ethernet DT node", fdt_addr, 0, port);
	configured = fdt_getprop(fdt, port, "local-mac-address", &len);
	if (!configured || len != sizeof(mac))
		h1_fail("Ethernet MAC property", fdt_addr, sizeof(mac), len);

	/* Keep an explicitly provisioned property. Reject inherited BSP defaults. */
	if (configured[0] | configured[1] | configured[2] |
	    configured[3] | configured[4] | configured[5]) {
#ifdef CONFIG_COMCERTO_PFE_B4_7A
		if (configured[0] & 1)
			h1_fail("Ethernet MAC multicast", fdt_addr, 0, configured[0]);
		h1_puts("H1 GEM0 MAC provisioned in DT\r\n");
#endif
		return;
	}
	if ((mac[0] & 3) || !(low | high) ||
	    (low == 0x0c0b0a00 && high == 0x0e0d) ||
	    (low == 0xefcded00 && high == 0xccaa) ||
	    (low == 0x009b0800 && !high)) {
		h1_puts("H1 GEM0 MAC requires provisioning\r\n");
		return;
	}

	ret = fdt_setprop_inplace(fdt, port, "local-mac-address", mac, sizeof(mac));
	if (ret)
		h1_fail("Ethernet MAC fixup", fdt_addr, 0, ret);
	h1_puts("H1 GEM0 MAC saved in DT\r\n");
}
#endif

void ds414j_h1(u32 fdt H2C_ARGUMENT);

#ifdef CONFIG_COMCERTO_PFE_H2_3
static void h23_drain(struct h1_snapshot *sample);
#endif

void ds414j_h1(u32 fdt H2C_ARGUMENT)
{
#ifdef CONFIG_COMCERTO_DS414J_SMP2B
	struct smp2b_sample b1 = {}, b2_sample = {};
#endif
#ifndef CONFIG_COMCERTO_PFE_H2_DIAG
	const struct h1_transition sys = { AXI_RESET_1, 0, PFE_SYS_RESET };
	struct h1_snapshot sample;
#endif
	unsigned int i;
	u32 timer;

#ifdef CONFIG_COMCERTO_PFE_H2_2C
	h1_puts("H2.2c DRAIN pre-decompression\r\n");
#elif defined(CONFIG_COMCERTO_PFE_H2_2B)
	if (IS_ENABLED(CONFIG_COMCERTO_PFE_H2_2B_CREDIT))
		h1_puts("H2.2b CREDIT pre-decompression\r\n");
	else
		h1_puts("H2.2b CONTROL pre-decompression\r\n");
#else
	h1_puts("H1 pre-decompression\r\n");
#endif
	if (fdt < 0x06000000 || fdt >= H1_IMAGE_END || (fdt & 7))
		h1_fail("appended DTB address", fdt, 0x06000000, fdt);
	h1_expect("appended DTB magic", fdt, 0xedfe0dd0);
#ifdef CONFIG_COMCERTO_PFE_B4_7A
	{
		u32 bytes = fdt_totalsize((void *)(unsigned long)fdt);

		if (bytes < sizeof(struct fdt_header) || bytes > H1_IMAGE_END - fdt)
			h1_fail("appended DTB size", fdt, H1_IMAGE_END - fdt, bytes);
	}
#endif
	h1_expect("SoC", SOC_ID, 0x010001a6);
	h1_check_apb();
	h1_expect("L2 control", L2_CTRL, 0);
	timer = h1_read(TIMER_CONTROL);
	if ((timer & 0xff03) != 3 || timer == ~0U)
		h1_fail("timer control", TIMER_CONTROL, 3, timer);
	h1_wait(TIMER_HZ / 1000);

	h1_check_unused();
	h1_expect("TMU PHY0 route", 0x9c3100f0, 0xc0210030);
	h1_expect("initial NCR", GEM0_NCR, b2[0].before);
	for (i = 2; i < COUNT(b2); i++)
		h1_expect("initial control", b2[i].addr, b2[i].before);
	h1_check_rings();
#ifdef CONFIG_COMCERTO_PFE_H2_2C
	if ((unsigned long)log < 0x06000000 || ((unsigned long)log & 7) ||
	    (unsigned long)log > fdt ||
	    fdt - (unsigned long)log < H2C_MAX_CREDITS * H2C_ENTRY_BYTES)
		h1_fail("diagnostic journal bounds", (unsigned long)log, 0x06000000, fdt);
	h2c_run(log);
#elif defined(CONFIG_COMCERTO_PFE_H2_2B)
	h2_run();
#else
#ifdef CONFIG_COMCERTO_DS414J_SMP2B
	smp2b_sample_early(&b1);
#endif
#ifdef CONFIG_COMCERTO_PFE_B4_6A
	h1_preserve_mac(fdt);
#endif

	h1_change("GEM0 RX", &b2[0]);
	h1_wait(TIMER_HZ);
#ifdef CONFIG_COMCERTO_PFE_H2_3
	h23_drain(&sample);
#endif
	h1_check_idle();
	h1_sample(&sample);
	h1_wait(TIMER_HZ);
	h1_check_sample(&sample);
	h1_check_rings();
	h1_check_idle();
	h1_puts("H1 RX closed, B2 witnesses stable\r\n");

	h1_change("GEM0 TX", &b2[1]);
	h1_check_idle();
	for (i = 2; i < COUNT(b2); i++)
		h1_change("B2 stop", &b2[i]);

	h1_wait(TIMER_HZ / 50);
	h1_check_unused();
	for (i = 1; i < COUNT(b2); i++)
		h1_expect("final control", b2[i].addr, b2[i].after);
	h1_check_rings();
	h1_check_sample(&sample);
	h1_check_idle();
	h1_puts("H1 B2 PASS, CLASS_PE_STATUS=");
	h1_hex(h1_read(CLASS_PE_STATUS));
	h1_puts(" RX_CURR=");
	h1_hex(h1_read(COPY + 0x40));
	h1_puts(" TX_CURR=");
	h1_hex(h1_read(COPY + 0x08));
	h1_puts("\r\n");

	h1_check_apb();
	/* After this write the PFE MMIO window is inaccessible. */
	h1_change("SYS assert", &sys);
	h1_puts("H1 SYS held before decompression\r\n");
	h1_barrier();
#ifdef CONFIG_COMCERTO_DS414J_SMP2B
	smp2b_sample_early(&b2_sample);
	/* Defer the extra UART output until both samples are complete. */
	smp2b_print_early("SMP2b B1", &b1);
	smp2b_print_early("SMP2b B2", &b2_sample);
#endif
#endif
}

#if defined(CONFIG_COMCERTO_PFE_H2_DIAG) || defined(CONFIG_COMCERTO_PFE_H2_3)
#define H2_RX_CTRL		(COPY + 0x20)
#define H2_RX_CURR		(COPY + 0x40)
#define H2_RX_STATUS		(COPY + 0x30)
#define H2_RX_DMA_STATUS	(COPY + 0x4c)
#define H2_POLL_CTRL		(COPY + 0x3c)
#define H2_DMA_EN		BIT(0)
#define H2_START		BIT(2)
#define H2_LEGACY_RX_CTRL	(BD_OWN | BD_RX | BUFFER_BYTES)
#define H2_RX_COMPLETE		(BIT(24) | BD_RX | BIT(18)) /* XFER, DIR, LIFM */
#define H2_MIN_RX_LENGTH	(6 + 14) /* Barebox HIF prefix and Ethernet header */
#define H2_BMU2_FULL		3072
#define H2_PREFIX_WORDS		4
#define H2_CREDIT		IS_ENABLED(CONFIG_COMCERTO_PFE_H2_2B_CREDIT)

struct h2_reading {
	u32 tick, events, deadline;
	u32 ctrl, status, data, next;
	u32 curr, channel, rx_status, dma_status;
	u32 bmu1, bmu2, tmu, egpi;
};

struct h2_difference {
	u32 addr, expected, actual;
};

#ifdef CONFIG_COMCERTO_PFE_H2_DIAG
static void h2_closed_profile(void)
{
	unsigned int i;

	h1_check_apb();
	h1_expect("L2 control", L2_CTRL, 0);
	h1_check_unused();
	h1_expect("closed NCR", GEM0_NCR, b2[0].after);
	for (i = 2; i < COUNT(b2); i++)
		h1_expect("active control", b2[i].addr, b2[i].before);
	h1_expect("TMU PHY0 route", 0x9c3100f0, 0xc0210030);
	h1_expect("TMU PHY3 route", 0x9c3100fc, 0xc0290030);
	h1_expect("BMU1 control", BMU1_CTRL, 1);
	h1_expect("BMU2 control", BMU2_CTRL, 1);
}
#endif

static bool h2_diff(struct h2_difference *diff, u32 addr, u32 expected)
{
	u32 actual = h1_read(addr);

	if (expected == actual)
		return false;
	*diff = (struct h2_difference) { addr, expected, actual };
	return true;
}

#ifdef CONFIG_COMCERTO_PFE_H2_DIAG
static void h2_check_unchanged(struct h2_difference *diff,
			       const struct h1_snapshot *base, u32 bd, bool published)
{
	unsigned int i;

	if (h2_diff(diff, GEM0_NCR, b2[0].after) ||
	    h2_diff(diff, BMU1_CTRL, 1) || h2_diff(diff, BMU2_CTRL, 1) ||
	    h2_diff(diff, 0x9c3100f0, 0xc0210030) ||
	    h2_diff(diff, 0x9c3100fc, 0xc0290030))
		return;
	for (i = 2; i < COUNT(b2); i++) {
		/* The strobe is masked separately in the final sample. */
		if (b2[i].addr != H2_RX_CTRL && h2_diff(diff, b2[i].addr, b2[i].before))
			return;
	}
	for (i = 0; i < COUNT(witnesses); i++) {
		u32 addr = witnesses[i];

		if (published && (addr == H2_RX_CURR || addr == H2_RX_STATUS ||
				  addr == H2_RX_DMA_STATUS || addr == BMU2_REMAINING))
			continue;
		if (h2_diff(diff, addr, base->csr[i]))
			return;
	}
	for (i = 0; i < COUNT(base->rx); i++) {
		u32 offset = i * sizeof(u32);
		u32 rx = RX_RING + offset;

		if (h2_diff(diff, TX_RING + offset, base->tx[i]))
			return;
		if (published && (rx == bd || rx == bd + 4))
			continue;
		if (h2_diff(diff, rx, base->rx[i]))
			return;
	}
}
#endif

static bool h2_returned(u32 ctrl)
{
	u32 len = ctrl & BD_LEN;

	return (ctrl & (BD_OWN | H2_RX_COMPLETE)) == H2_RX_COMPLETE &&
	       len >= H2_MIN_RX_LENGTH && len <= BUFFER_BYTES;
}

static void h2_field(const char *name, u32 value)
{
	h1_puts(name);
	h1_hex(value);
}

static __always_inline void h2_publish(u32 bd, u32 start, u32 *published,
					 u32 *strobe, u32 *strobe_tick)
{
	h1_store(bd + 4, 0);
	h1_barrier();
	h1_store(bd, H2_LEGACY_RX_CTRL);
	h1_barrier();
	*published = 1;

	/* Catch activity before the strobe without issuing a second write. */
	if (h1_read(bd) == H2_LEGACY_RX_CTRL &&
	    h1_read(H2_RX_CURR) == bd && h1_read(H2_RX_CTRL) == H2_DMA_EN) {
		*strobe_tick = start - h1_read(TIMER_COUNTER);
		h1_store(H2_RX_CTRL, H2_DMA_EN | H2_START);
		h1_barrier();
		*strobe = 1;
	}
}

#ifdef CONFIG_COMCERTO_PFE_H2_DIAG
static __always_inline void h2_stable_plateau(struct h1_snapshot *base)
{
	unsigned int i;

	h1_expect("TMU PHY3 route", 0x9c3100fc, 0xc0290030);
	h1_change("GEM0 RX", &b2[0]);
	h1_wait(TIMER_HZ);
	h2_closed_profile();
	h1_check_rings();
	h1_sample(base);
	for (i = 0; i < COUNT(base->rx); i += BD_BYTES / sizeof(u32))
		if (base->rx[i] & BD_OWN)
			h1_fail("RX credit present", RX_RING + i * sizeof(u32), 0, base->rx[i]);

	h1_wait(TIMER_HZ);
	h2_closed_profile();
	h1_check_rings();
	h1_check_sample(base);
	h1_expect("TMU ingress", TMU_FIFO, 0);
	h1_expect("EGPI1 FIFO_DEBUG", EGPI1_FIFO_DEBUG, 0);
	h1_expect("BMU1 remaining", BMU1_REMAINING, 256);
}
#endif

#ifdef CONFIG_COMCERTO_PFE_H2_2B
static bool h2_completed(const struct h2_reading *s, u32 next)
{
	return h2_returned(s->ctrl) && s->curr == next;
}

static void h2_sample(struct h2_reading *s, u32 bd)
{
	/* Read completion before STATUS or buffer data. */
	s->ctrl = h1_read(bd);
	if (!(s->ctrl & BD_OWN))
		h1_barrier();
	s->status = h1_read(bd + 4);
	s->data = h1_read(bd + 8);
	s->next = h1_read(bd + 12);
	s->curr = h1_read(H2_RX_CURR);
	s->channel = h1_read(H2_RX_CTRL);
	s->rx_status = h1_read(H2_RX_STATUS);
	s->dma_status = h1_read(H2_RX_DMA_STATUS);
	s->bmu1 = h1_read(BMU1_REMAINING);
	s->bmu2 = h1_read(BMU2_REMAINING);
	s->tmu = h1_read(TMU_FIFO);
	s->egpi = h1_read(EGPI1_FIFO_DEBUG);
}

static const u32 h2_deadlines[] = {
	TIMER_HZ / 10000, TIMER_HZ / 1000, TIMER_HZ / 100,
	TIMER_HZ / 10, TIMER_HZ,
};

enum h2_event {
	H2_FIRST	= BIT(0),
	H2_OWN_RETURN	= BIT(1),
	H2_CURR_CHANGE	= BIT(2),
	H2_BMU2_RISE	= BIT(3),
	H2_DEADLINE	= BIT(4),
	H2_STOP		= BIT(5),
};

enum h2_stop {
	H2_END_WINDOW,
	H2_TIMER_STOP,
	H2_RESET_CHANGED,
	H2_PROFILE_CHANGED,
	H2_BAD_CURSOR,
	H2_BAD_INVENTORY,
	H2_EARLY_ACTIVITY,
};

struct h2_trace {
	/* First sample, one per transition or deadline, and a possible stop. */
	struct h2_reading samples[COUNT(h2_deadlines) + 5];
	u32 count, stop, published, strobe, start_tick, strobe_tick, end_tick;
};

static void h2_read_prefix(u32 *prefix, u32 data)
{
	unsigned int i;

	h1_barrier();
	for (i = 0; i < H2_PREFIX_WORDS; i++)
		prefix[i] = h1_read(data + i * sizeof(u32));
}

/* No UART or failure helper between publication and the end of observation. */
static void h2_observe(struct h2_trace *trace, u32 bd, u32 next, u32 initial_bmu2)
{
	u32 start = h1_read(TIMER_COUNTER), last = start;
	u32 curr, ctrl, bmu2, now, events = H2_FIRST, seen = 0;
	unsigned int poll, stalled = 0, deadline = 0;
	u32 previous_bmu2 = initial_bmu2;

	trace->start_tick = start;
	if (H2_CREDIT) {
		h2_publish(bd, start, &trace->published, &trace->strobe, &trace->strobe_tick);
		if (!trace->strobe)
			trace->stop = H2_EARLY_ACTIVITY;
	}

	for (poll = 0; poll < TIMER_POLLS; poll++) {
		now = h1_read(TIMER_COUNTER);
		trace->end_tick = start - now;
		if (h1_read(AXI_RESET_1)) {
			trace->stop = H2_RESET_CHANGED;
			return;
		}

		ctrl = h1_read(bd);
		curr = h1_read(H2_RX_CURR);
		bmu2 = h1_read(BMU2_REMAINING);
		if (trace->stop)
			goto sample;
		if (trace->strobe && !(ctrl & BD_OWN))
			events |= H2_OWN_RETURN & ~seen;
		if (curr != bd)
			events |= H2_CURR_CHANGE & ~seen;
		if (bmu2 > initial_bmu2)
			events |= H2_BMU2_RISE & ~seen;

		if ((curr != bd && (!trace->strobe || curr != next)) ||
		    ((seen & H2_CURR_CHANGE) && curr != next))
			trace->stop = H2_BAD_CURSOR;
		if (bmu2 < previous_bmu2 || bmu2 > H2_BMU2_FULL)
			trace->stop = H2_BAD_INVENTORY;
		previous_bmu2 = bmu2;
		if (now != last)
			stalled = 0;
		else if (++stalled == TIMER_STALL_POLLS)
			trace->stop = H2_TIMER_STOP;
		last = now;

		while (deadline < COUNT(h2_deadlines) &&
		       trace->end_tick >= h2_deadlines[deadline]) {
			deadline++;
			events |= H2_DEADLINE;
		}

sample:
		if (trace->stop)
			events |= H2_STOP;
		if (events) {
			struct h2_reading *s = &trace->samples[trace->count++];

			s->tick = trace->end_tick;
			s->deadline = deadline;
			h2_sample(s, bd);
			if ((s->channel & ~H2_START) != H2_DMA_EN ||
			    h1_read(GEM0_NCR) != b2[0].after ||
			    (h1_read(TIMER_CONTROL) & 0xff03) != 3)
				trace->stop = H2_PROFILE_CHANGED;
			if (s->bmu1 != 256 || s->bmu2 < bmu2 ||
			    s->bmu2 > H2_BMU2_FULL)
				trace->stop = H2_BAD_INVENTORY;
			previous_bmu2 = s->bmu2;
			s->events = events | (trace->stop ? H2_STOP : 0);
			seen |= events;
			events = 0;
		}
		if (trace->stop || deadline == COUNT(h2_deadlines))
			return;
	}

	trace->stop = H2_TIMER_STOP;
}

static void h2_print_sample(const struct h2_reading *s)
{
	h2_field("H2.2b sample tick=", s->tick);
	h2_field(" events=", s->events);
	h2_field(" deadline=", s->deadline);
	h2_field(" ctrl=", s->ctrl);
	h2_field(" status=", s->status);
	h2_field(" data=", s->data);
	h2_field(" next=", s->next);
	h2_field(" curr=", s->curr);
	h2_field(" rx_ctrl=", s->channel);
	h2_field(" rx_status=", s->rx_status);
	h2_field(" rx_dma=", s->dma_status);
	h2_field(" bmu1=", s->bmu1);
	h2_field(" bmu2=", s->bmu2);
	h2_field(" tmu_in=", s->tmu);
	h2_field(" egpi1_fifo=", s->egpi);
	h1_puts("\r\n");
}

static void h2_print_prefix(const char *label, const u32 *prefix)
{
	unsigned int i;

	h1_puts(label);
	for (i = 0; i < H2_PREFIX_WORDS; i++)
		h2_field(" ", prefix[i]);
	h1_puts("\r\n");
}

static __noreturn void h2_run(void)
{
	struct h1_snapshot base;
	struct h2_trace trace = {};
	struct h2_reading before = {}, after = {};
	const struct h2_reading *last;
	struct h2_difference diff = {};
	u32 prefix[H2_PREFIX_WORDS], completed_prefix[H2_PREFIX_WORDS];
	u32 bd, next, data, pool, poll_ctrl;
	bool copy, returned, valid;
	unsigned int i, word;

	h2_stable_plateau(&base);

	bd = h1_read(H2_RX_CURR);
	if (bd - RX_RING >= BD_COUNT * BD_BYTES || (bd & (BD_BYTES - 1)))
		h1_fail("target cursor", H2_RX_CURR, RX_RING, bd);
	h2_sample(&before, bd);
	pool = before.bmu2;
	if (pool >= H2_BMU2_FULL)
		h1_fail("BMU2 needs a valid deficit", BMU2_REMAINING, H2_BMU2_FULL - 1, pool);

	i = (bd - RX_RING) / sizeof(u32);
	next = base.rx[i + 3];
	data = base.rx[i + 2];
	if (before.ctrl != base.rx[i] || before.status != base.rx[i + 1] ||
	    before.data != data || before.next != next || before.curr != bd)
		h1_fail("target changed before observation", H2_RX_CURR, bd, before.curr);
	poll_ctrl = h1_read(H2_POLL_CTRL);
	if (poll_ctrl == ~0U)
		h1_fail("HIF polling CSR", H2_POLL_CTRL, 0, poll_ctrl);
	h2_read_prefix(prefix, data);

	h1_puts("H2.2b closed plateau verified; measuring\r\n");
	h2_closed_profile();
	h1_check_sample(&base);
	h1_expect("BMU2 before observation", BMU2_REMAINING, pool);
	for (word = 0; word < BD_BYTES / sizeof(u32); word++)
		h1_expect("target before observation", bd + word * sizeof(u32),
			  base.rx[i + word]);
	h1_expect("RX CURR before observation", H2_RX_CURR, bd);
	h2_observe(&trace, bd, next, pool);

	valid = !h1_read(AXI_RESET_1);
	if (valid) {
		h2_check_unchanged(&diff, &base, bd, trace.published);
		after.tick = trace.start_tick - h1_read(TIMER_COUNTER);
		h2_sample(&after, bd);
	}
	last = trace.count ? &trace.samples[trace.count - 1] : &before;
	copy = valid && trace.strobe && h2_completed(last, next) && h2_completed(&after, next);
	returned = valid && last->bmu2 > pool && last->bmu2 <= H2_BMU2_FULL &&
		   after.bmu2 >= last->bmu2 && after.bmu2 <= H2_BMU2_FULL;
	if (copy)
		h2_read_prefix(completed_prefix, data);
	valid = valid && !trace.stop && !diff.addr &&
		after.bmu1 == 256 && after.bmu2 >= pool && after.bmu2 <= H2_BMU2_FULL &&
		(after.channel & ~H2_START) == H2_DMA_EN;

	h2_field("H2.2b target=", bd);
	h2_field(" deficit=", H2_BMU2_FULL - pool);
	h2_field(" poll_ctrl=", poll_ctrl);
	h2_field(" published=", trace.published);
	h2_field(" strobes=", trace.strobe);
	h2_field(" strobe_tick=", trace.strobe_tick);
	h2_field(" stop=", trace.stop);
	h2_field(" end_tick=", trace.end_tick);
	h1_puts("\r\n");
	h1_puts("H2.2b baseline\r\n");
	h2_print_sample(&before);
	h2_print_prefix("H2.2b prefix before", prefix);
	for (i = 0; i < trace.count; i++)
		h2_print_sample(&trace.samples[i]);
	if (diff.addr) {
		h2_field("H2.2b unexpected change addr=", diff.addr);
		h2_field(" expected=", diff.expected);
		h2_field(" actual=", diff.actual);
		h1_puts("\r\n");
	}
	if (after.channel) {
		h1_puts("H2.2b final\r\n");
		h2_print_sample(&after);
	}
	if (copy)
		h2_print_prefix("H2.2b prefix after", completed_prefix);

	h2_field("H2.2b verdict valid=", valid);
	h2_field(" copy_resumed=", copy);
	h2_field(" bmu2_returned=", returned);
	h1_puts(" causal=INDETERMINATE\r\n");
	if (!valid)
		h1_puts("H2.2b observation invalid\r\n");
	else if (!H2_CREDIT)
		h1_puts("H2.2b control plateau stable\r\n");
	else if (!copy)
		h1_puts("H2.2b Copy completion unconfirmed\r\n");
	else if (!returned)
		h1_puts("H2.2b Copy complete; BMU2 restitution unconfirmed\r\n");
	else
		h1_puts("H2.2b Copy complete and BMU2 rose; compare paired control\r\n");
	h1_puts("H2.2b PARK\r\n");
	h1_barrier();
	for (;;)
		asm volatile("wfe");
}
#endif

#ifdef CONFIG_COMCERTO_PFE_H2_2C
#define H2C_TOTAL_TICKS		(5 * TIMER_HZ)
#define H2C_CREDIT_TICKS	(TIMER_HZ / 100)
#define H2C_STAGNANT_CREDITS	16

enum h2c_stop {
	H2C_FULL,
	H2C_TIMER,
	H2C_RESET,
	H2C_PROFILE,
	H2C_INVENTORY,
	H2C_CURSOR,
	H2C_DESCRIPTOR,
	H2C_EARLY_ACTIVITY,
	H2C_COMPLETION_TIMEOUT,
	H2C_TOTAL_TIMEOUT,
	H2C_PUBLICATION_LIMIT,
	H2C_STAGNATION,
};

struct h2c_entry {
	u32 bd, strobe_tick, elapsed, pool_before, pool_after, ctrl, status, curr;
	u32 pool_elapsed;
};

_Static_assert(sizeof(struct h2c_entry) == H2C_ENTRY_BYTES);

struct h2c_drain {
	struct h2_difference diff;
	u32 start, now, stalled, pool, cursor;
	u32 published, strobes, completed, wraps, stagnant, drain_ticks;
	enum h2c_stop stop;
};

/* Guard before touching CBUS and bound polling even if the timer stalls. */
static bool h2c_guard(struct h2c_drain *d, bool draining)
{
	u32 now = h1_read(TIMER_COUNTER);
	u32 pool;

	if (d->now != now)
		d->stalled = 0;
	else if (++d->stalled >= TIMER_STALL_POLLS)
		d->stop = H2C_TIMER;
	d->now = now;
	if ((h1_read(TIMER_CONTROL) & 0xff03) != 3)
		d->stop = H2C_TIMER;
	if (h1_read(AXI_RESET_1))
		d->stop = H2C_RESET;
	if (d->stop)
		return false;
	if (draining && d->start - now >= H2C_TOTAL_TICKS) {
		d->stop = H2C_TOTAL_TIMEOUT;
		return false;
	}
	if (h1_read(GEM0_NCR) != b2[0].after ||
	    (h1_read(H2_RX_CTRL) & ~H2_START) != H2_DMA_EN) {
		d->stop = H2C_PROFILE;
		return false;
	}

	pool = h1_read(BMU2_REMAINING);
	if (pool < d->pool || pool > H2_BMU2_FULL || h1_read(BMU1_REMAINING) != 256) {
		d->stop = H2C_INVENTORY;
		return false;
	}
	if (pool > d->pool)
		d->stagnant = 0;
	d->pool = pool;
	return true;
}

static bool h2c_audit(struct h2c_drain *d, const struct h1_snapshot *base,
		      bool final)
{
	unsigned int i;

	if (!h2c_guard(d, !final))
		return false;
	if (h2_diff(&d->diff, L2_CTRL, 0) ||
	    h2_diff(&d->diff, COPY, 0x10) ||
	    h2_diff(&d->diff, H2_RX_CTRL, H2_DMA_EN) ||
	    h2_diff(&d->diff, COPY + 0x38, 0) ||
	    h2_diff(&d->diff, 0x9c230004, 0) ||
	    h2_diff(&d->diff, 0x9c340004, 0) ||
	    (h1_read(0x9c220000) & 0xc) || (h1_read(0x9c330000) & 0xc))
		goto changed;
	for (i = 0; i < COUNT(nocopy_offsets); i++)
		if (h2_diff(&d->diff, NOCOPY + nocopy_offsets[i], 0))
			goto changed;

	/* Keep all ring words exact, even when the Copy RX witnesses may move. */
	h2_check_unchanged(&d->diff, base, 0, !final);
	if (d->diff.addr)
		goto changed;
	if (!h2_diff(&d->diff, H2_RX_CURR, d->cursor))
		return true;
changed:
	d->stop = H2C_PROFILE;
	return false;
}

static bool h2c_complete(struct h2c_drain *d, struct h2c_entry *e, u32 next,
			 u32 started)
{
	bool advanced = false;
	unsigned int poll;

	for (poll = 0; poll < TIMER_POLLS; poll++) {
		if (!h2c_guard(d, true))
			return false;
		e->elapsed = d->start - d->now - e->strobe_tick;
		e->ctrl = h1_read(e->bd);
		e->curr = h1_read(H2_RX_CURR);
		e->pool_after = d->pool;
		if (e->pool_after > e->pool_before && e->pool_elapsed == ~0U)
			e->pool_elapsed = e->elapsed;

		if (e->curr != (advanced ? next : e->bd) && e->curr != next) {
			d->stop = H2C_CURSOR;
			return false;
		}
		advanced |= e->curr == next;
		if (!(e->ctrl & BD_OWN)) {
			h1_barrier();
			e->status = h1_read(e->bd + 4);
			if (!h2_returned(e->ctrl)) {
				d->stop = H2C_DESCRIPTOR;
				return false;
			}
		} else if (e->ctrl != H2_LEGACY_RX_CTRL) {
			d->stop = H2C_DESCRIPTOR;
			return false;
		}

		/* The deadline covers publication as well as completion sampling. */
		if (!h2c_guard(d, true))
			return false;
		e->elapsed = d->start - d->now - e->strobe_tick;
		e->pool_after = d->pool;
		if (e->pool_after > e->pool_before && e->pool_elapsed == ~0U)
			e->pool_elapsed = e->elapsed;
		if (started - d->now >= H2C_CREDIT_TICKS)
			break;
		if (advanced && !(e->ctrl & BD_OWN))
			return true;
	}
	d->stop = H2C_COMPLETION_TIMEOUT;
	return false;
}

static bool h2c_wait(struct h2c_drain *d, bool progress)
{
	u32 start = d->now, pool = d->pool;
	u32 ticks = progress ? H2C_CREDIT_TICKS : TIMER_HZ;
	unsigned int poll;

	for (poll = 0; poll < TIMER_POLLS; poll++) {
		if (!h2c_guard(d, progress))
			return false;
		if (h1_read(H2_RX_CURR) != d->cursor) {
			d->stop = H2C_CURSOR;
			return false;
		}
		if (start - d->now >= ticks) {
			if (!progress)
				return true;
			d->stop = H2C_STAGNATION;
			return false;
		}
		if (progress && d->pool > pool)
			return true;
	}
	d->stop = H2C_TIMER;
	return false;
}

static void h2c_drain_ring(struct h2c_drain *d, struct h1_snapshot *base,
			   struct h2c_entry *log)
{
	while (h2c_audit(d, base, false)) {
		u32 bd, next, published = 0, strobe = 0, started;
		unsigned int i;
		struct h2c_entry *e;

		if (d->pool == H2_BMU2_FULL)
			return;
		if (d->published == H2C_MAX_CREDITS) {
			d->stop = H2C_PUBLICATION_LIMIT;
			return;
		}
		if (d->stagnant >= H2C_STAGNANT_CREDITS) {
			if (!h2c_wait(d, true))
				return;
			continue;
		}
		bd = h1_read(H2_RX_CURR);
		if (bd != d->cursor) {
			d->stop = H2C_CURSOR;
			return;
		}
		i = (bd - RX_RING) / sizeof(u32);
		next = base->rx[i + 3];
		if (h2_diff(&d->diff, bd, base->rx[i]) ||
		    h2_diff(&d->diff, H2_RX_CURR, bd) ||
		    h2_diff(&d->diff, H2_RX_CTRL, H2_DMA_EN)) {
			d->stop = H2C_DESCRIPTOR;
			return;
		}
		if (!h2c_guard(d, true) || d->pool == H2_BMU2_FULL)
			return;

		e = &log[d->published];
		*e = (struct h2c_entry) {
			.bd = bd, .curr = bd, .pool_before = d->pool, .pool_after = d->pool,
			.ctrl = H2_LEGACY_RX_CTRL, .pool_elapsed = ~0U,
		};
		started = d->now;
		h2_publish(bd, d->start, &published, &strobe, &e->strobe_tick);
		d->published += published;
		d->strobes += strobe;
		if (!strobe) {
			d->stop = H2C_EARLY_ACTIVITY;
			return;
		}
		if (!h2c_complete(d, e, next, started))
			return;

		base->rx[i] = e->ctrl;
		base->rx[i + 1] = e->status;
		d->cursor = next;
		d->completed++;
		if (next == RX_RING)
			d->wraps++;
		if (e->pool_before == e->pool_after)
			d->stagnant++;
	}
}

static void h2c_verify_final(struct h2c_drain *d, struct h1_snapshot *base)
{
	unsigned int i;

	if (!h2c_guard(d, false))
		return;
	if (d->pool != H2_BMU2_FULL || d->published != d->completed ||
	    d->published != d->strobes) {
		d->stop = H2C_INVENTORY;
		return;
	}

	/* Capture the live RX witnesses. Every descriptor must match its history. */
	for (i = 0; i < COUNT(witnesses); i++) {
		u32 addr = witnesses[i];

		switch (addr) {
		case H2_RX_CURR:
			base->csr[i] = d->cursor;
			break;
		case BMU2_REMAINING:
			base->csr[i] = H2_BMU2_FULL;
			break;
		case H2_RX_STATUS:
		case H2_RX_DMA_STATUS:
			base->csr[i] = h1_read(addr);
			if (base->csr[i] == ~0U) {
				d->stop = H2C_PROFILE;
				return;
			}
			break;
		}
	}

	/* Two complete matches against the same image, with no outstanding OWN. */
	if (h2c_audit(d, base, true) && h2c_wait(d, false))
		h2c_audit(d, base, true);
}

static void h2c_print(const struct h2c_drain *d, const struct h2c_entry *log,
		      u32 initial_pool, u32 initial_cursor)
{
	unsigned int i;

	h2_field("H2.2c baseline curr=", initial_cursor);
	h2_field(" bmu2=", initial_pool);
	h1_puts("\r\n");
	for (i = 0; i < d->published; i++) {
		const struct h2c_entry *e = &log[i];

		h2_field("H2.2c credit n=", i + 1);
		h2_field(" bd=", e->bd);
		h2_field(" strobe_tick=", e->strobe_tick);
		h2_field(" elapsed=", e->elapsed);
		h2_field(" ctrl=", e->ctrl);
		h2_field(" status=", e->status);
		h2_field(" curr=", e->curr);
		h2_field(" bmu2_before=", e->pool_before);
		h2_field(" bmu2_after=", e->pool_after);
		h2_field(" bmu2_elapsed=", e->pool_elapsed);
		h1_puts("\r\n");
	}
	if (d->diff.addr) {
		h2_field("H2.2c unexpected change addr=", d->diff.addr);
		h2_field(" expected=", d->diff.expected);
		h2_field(" actual=", d->diff.actual);
		h1_puts("\r\n");
	}
	h2_field("H2.2c verdict stop=", d->stop);
	h2_field(" published=", d->published);
	h2_field(" strobes=", d->strobes);
	h2_field(" completed=", d->completed);
	h2_field(" wraps=", d->wraps);
	h2_field(" bmu2=", d->pool);
	h2_field(" curr=", d->cursor);
	h2_field(" drain_ticks=", d->drain_ticks);
	h1_puts(d->stop ? " FAIL\r\n" : " PASS\r\n");
}

static __noreturn void h2c_run(struct h2c_entry *log)
{
	struct h1_snapshot base;
	struct h2c_drain drain = {};
	u32 initial_pool, initial_cursor;

	h2_stable_plateau(&base);
	initial_pool = h1_read(BMU2_REMAINING);
	if (initial_pool >= H2_BMU2_FULL)
		h1_fail("BMU2 needs a valid deficit", BMU2_REMAINING,
			H2_BMU2_FULL - 1, initial_pool);
	initial_cursor = h1_read(H2_RX_CURR);
	if (initial_cursor - RX_RING >= BD_COUNT * BD_BYTES ||
	    (initial_cursor & (BD_BYTES - 1)))
		h1_fail("target cursor", H2_RX_CURR, RX_RING, initial_cursor);

	h1_puts("H2.2c closed plateau verified; draining\r\n");
	h2_closed_profile();
	h1_check_sample(&base);
	h1_expect("BMU2 before draining", BMU2_REMAINING, initial_pool);
	h1_expect("RX CURR before draining", H2_RX_CURR, initial_cursor);

	drain.cursor = initial_cursor;
	drain.pool = initial_pool;
	drain.start = drain.now = h1_read(TIMER_COUNTER);
	h2c_drain_ring(&drain, &base, log);
	drain.drain_ticks = drain.start - drain.now;
	if (!drain.stop)
		h2c_verify_final(&drain, &base);
	h2c_print(&drain, log, initial_pool, initial_cursor);
	h1_puts("H2.2c PARK\r\n");
	h1_barrier();
	for (;;)
		asm volatile("wfe");
}
#endif /* CONFIG_COMCERTO_PFE_H2_2C */
#endif /* CONFIG_COMCERTO_PFE_H2_DIAG */

#ifdef CONFIG_COMCERTO_PFE_H2_3
#define H23_BMU1_FULL		256
#define H23_POLL_BUDGET		(5 * TIMER_HZ)
#define H23_CREDIT_BUDGET	(TIMER_HZ / 100)
#define H23_STAGNANT_CREDITS	16
#define BD_WORDS		(BD_BYTES / sizeof(u32))

enum h23_stop {
	H23_NATURAL,
	H23_RECYCLED,
	H23_TIMER,
	H23_RESET,
	H23_PROFILE,
	H23_INVENTORY,
	H23_CURSOR,
	H23_DESCRIPTOR,
	H23_CREDIT_TIMEOUT,
	H23_TOTAL_TIMEOUT,
	H23_PUBLICATION_LIMIT,
	H23_STAGNATION,
};

struct h23_state {
	struct h2_difference diff;
	/* Offered BDs that CURR has not yet crossed. OWN may already be clear. */
	u64 crossable;
	u32 start, now, stopped_timer;
	u32 bmu1, bmu2, initial_bmu1, initial_bmu2;
	u32 own, initial_own, cursor, pending, submitted;
	u32 published, strobes, recycled, natural, wraps;
	u32 stagnant, pause_start;
	bool paused;
	enum h23_stop stop;
};

static bool h23_nominal(const struct h23_state *s)
{
	return s->bmu1 == H23_BMU1_FULL && s->bmu2 == H2_BMU2_FULL;
}

static bool h23_guard(struct h23_state *s)
{
	static const struct h1_reg profile[] = {
		H1_APB_PROFILE,
	};
	u32 now = h1_read(TIMER_COUNTER);
	u32 bmu1, bmu2;
	unsigned int i;

	if (s->now != now)
		s->stopped_timer = 0;
	else if (++s->stopped_timer >= TIMER_STALL_POLLS)
		s->stop = H23_TIMER;
	s->now = now;
	if ((h1_read(TIMER_CONTROL) & 0xff03) != 3)
		s->stop = H23_TIMER;
	if (h1_read(AXI_RESET_1))
		s->stop = H23_RESET;
	if (s->stop)
		return false;
	if (s->start - now >= H23_POLL_BUDGET) {
		s->stop = H23_TOTAL_TIMEOUT;
		return false;
	}
	if (s->pending && s->submitted - now >= H23_CREDIT_BUDGET) {
		s->stop = H23_CREDIT_TIMEOUT;
		return false;
	}
	for (i = 1; i < COUNT(profile); i++)
		if (h2_diff(&s->diff, profile[i].addr, profile[i].value)) {
			s->stop = H23_PROFILE;
			return false;
		}

	bmu1 = h1_read(BMU1_REMAINING);
	bmu2 = h1_read(BMU2_REMAINING);
	if (bmu1 < s->bmu1 || bmu1 > H23_BMU1_FULL ||
	    bmu2 < s->bmu2 || bmu2 > H2_BMU2_FULL) {
		s->stop = H23_INVENTORY;
		return false;
	}
	if (bmu2 > s->bmu2) {
		s->stagnant = 0;
		s->paused = false;
	}
	s->bmu1 = bmu1;
	s->bmu2 = bmu2;
	return true;
}

static bool h23_profile(struct h23_state *s)
{
	struct h2_difference *diff = &s->diff;
	unsigned int i;

	if (h2_diff(diff, L2_CTRL, 0) || h2_diff(diff, COPY, 0x10) ||
	    h2_diff(diff, COPY + 0x38, 0) ||
	    h2_diff(diff, GEM0_NCR, b2[0].after) ||
	    h2_diff(diff, BMU1_CTRL, 1) || h2_diff(diff, BMU2_CTRL, 1) ||
	    h2_diff(diff, COPY + 0x24, RX_RING) || h2_diff(diff, COPY + 0x10, TX_RING) ||
	    h2_diff(diff, 0x9c3100f0, 0xc0210030) || h2_diff(diff, 0x9c3100fc, 0xc0290030) ||
	    h2_diff(diff, 0x9c230004, 0) || h2_diff(diff, 0x9c340004, 0) ||
	    (h1_read(0x9c220000) & 0xc) || (h1_read(0x9c330000) & 0xc))
		goto changed;
	for (i = 2; i < COUNT(b2); i++) {
		if (b2[i].addr == H2_RX_CTRL && s->pending &&
		    (h1_read(H2_RX_CTRL) & ~H2_START) == H2_DMA_EN)
			continue;
		if (h2_diff(diff, b2[i].addr, b2[i].before))
			goto changed;
	}
	for (i = 0; i < COUNT(nocopy_offsets); i++)
		if (h2_diff(diff, NOCOPY + nocopy_offsets[i], 0))
			goto changed;
	return true;

changed:
	s->stop = H23_PROFILE;
	return false;
}

static bool h23_cursor_valid(u32 cursor, u32 ring)
{
	return cursor - ring < BD_COUNT * BD_BYTES && !(cursor & (BD_BYTES - 1));
}

/* Capture a coherent ownership baseline without assuming that RX is idle. */
static bool h23_anchor(struct h23_state *s, struct h1_snapshot *base)
{
	while (h23_guard(s) && h23_profile(s)) {
		u32 cursor = h1_read(H2_RX_CURR);
		unsigned int i;

		if (!h23_cursor_valid(cursor, RX_RING)) {
			s->stop = H23_CURSOR;
			return false;
		}
		for (i = 0; i < COUNT(witnesses); i++) {
			base->csr[i] = h1_read(witnesses[i]);
			if (base->csr[i] == ~0U) {
				s->stop = H23_PROFILE;
				return false;
			}
			if (witnesses[i] == COPY + 0x08 &&
			    !h23_cursor_valid(base->csr[i], TX_RING)) {
				s->stop = H23_CURSOR;
				return false;
			}
		}
		for (i = 0; i < COUNT(base->rx); i++) {
			base->rx[i] = h1_read(RX_RING + i * sizeof(u32));
			base->tx[i] = h1_read(TX_RING + i * sizeof(u32));
		}
		s->crossable = 0;
		s->own = 0;
		for (i = 0; i < BD_COUNT; i++) {
			u32 *rx = &base->rx[i * BD_WORDS];
			u32 *tx = &base->tx[i * BD_WORDS];
			u32 next = ((i + 1) % BD_COUNT) * BD_BYTES;
			u32 ctrl = rx[0];

			if ((tx[0] & BD_OWN) ||
			    rx[2] != RX_BUFFERS + i * BUFFER_BYTES ||
			    rx[3] != RX_RING + next ||
			    tx[2] != TX_BUFFERS + i * BUFFER_BYTES ||
			    tx[3] != TX_RING + next) {
				s->stop = H23_DESCRIPTOR;
				return false;
			}
			if (!(ctrl & BD_OWN))
				continue;
			if ((ctrl & (BD_RX | BD_LEN)) != (BD_RX | BUFFER_BYTES)) {
				s->stop = H23_DESCRIPTOR;
				return false;
			}
			s->own++;
			s->crossable |= 1ULL << i;
		}
		s->cursor = cursor;
		if (!h23_guard(s))
			return false;
		for (i = 0; i < COUNT(base->rx); i++)
			if (h1_read(RX_RING + i * sizeof(u32)) != base->rx[i])
				break;
		if (i == COUNT(base->rx) && h1_read(H2_RX_CURR) == cursor) {
			s->initial_own = s->own;
			return true;
		}
	}
	return false;
}

static bool h23_scan(struct h23_state *s, struct h1_snapshot *base, u32 *returned)
{
	u32 own = 0;
	unsigned int i;

	*returned = 0;
	for (i = 0; i < BD_COUNT; i++) {
		u32 bd = RX_RING + i * BD_BYTES;
		u32 *old = &base->rx[i * BD_WORDS];
		u32 ctrl = h1_read(bd), status;
		u32 next = RX_RING + ((i + 1) % BD_COUNT) * BD_BYTES;

		if (!(ctrl & BD_OWN))
			h1_barrier();
		status = h1_read(bd + 4);
		if (h2_diff(&s->diff, bd + 8, RX_BUFFERS + i * BUFFER_BYTES) ||
		    h2_diff(&s->diff, bd + 12, next))
			goto changed;
		if (ctrl & BD_OWN) {
			if (ctrl != old[0])
				goto changed;
			own++;
		} else if (old[0] & BD_OWN) {
			if (bd == s->pending && !h2_returned(ctrl))
				goto changed;
			(*returned)++;
			if (bd != s->pending)
				s->natural++;
		} else if (ctrl != old[0] || status != old[1]) {
			goto changed;
		}
		old[0] = ctrl;
		old[1] = status;
	}
	for (i = 0; i < COUNT(base->tx); i++)
		if (h2_diff(&s->diff, TX_RING + i * sizeof(u32), base->tx[i]))
			goto changed;
	for (i = 0; i < COUNT(witnesses); i++) {
		u32 addr = witnesses[i];

		if ((addr == COPY + 0x08 || addr == COPY + 0x14 || addr == COPY + 0x48) &&
		    h2_diff(&s->diff, addr, base->csr[i]))
			goto changed;
		if ((addr == H2_RX_STATUS || addr == H2_RX_DMA_STATUS ||
		     addr == TMU_FIFO || addr == EGPI1_FIFO_DEBUG) && h1_read(addr) == ~0U) {
			s->stop = H23_PROFILE;
			return false;
		}
	}
	s->own = own;
	return true;

changed:
	s->stop = H23_DESCRIPTOR;
	return false;
}

static bool h23_advance(struct h23_state *s, u32 cursor)
{
	/* CURR alone cannot show a whole lap between polls. All 64 returns can. */
	bool lap = cursor == s->cursor && s->crossable == ~0ULL && !s->own;

	if (!h23_cursor_valid(cursor, RX_RING))
		goto invalid;
	while (s->cursor != cursor || lap) {
		unsigned int index = (s->cursor - RX_RING) / BD_BYTES;
		u64 bit = 1ULL << index;

		if (!(s->crossable & bit))
			goto invalid;
		s->crossable &= ~bit;
		s->cursor = RX_RING + ((index + 1) % BD_COUNT) * BD_BYTES;
		if (s->cursor == RX_RING)
			s->wraps++;
		lap = lap && s->cursor != cursor;
	}
	return true;

invalid:
	s->stop = H23_CURSOR;
	return false;
}

static bool h23_can_publish(struct h23_state *s)
{
	if (s->stagnant < H23_STAGNANT_CREDITS)
		return true;
	if (!s->paused) {
		s->paused = true;
		s->pause_start = s->now;
	} else if (s->pause_start - s->now >= H23_CREDIT_BUDGET) {
		s->stop = H23_STAGNATION;
	}
	return false;
}

static void h23_recycle(struct h23_state *s, struct h1_snapshot *base)
{
	u32 bd = s->cursor, published = 0, strobe = 0, strobe_tick;
	unsigned int index = (bd - RX_RING) / BD_BYTES;
	u32 *old = &base->rx[index * BD_WORDS];
	u64 bit = 1ULL << index;

	if (s->pending || s->bmu2 == H2_BMU2_FULL || !h23_can_publish(s) ||
	    (s->crossable & bit) || (old[0] & BD_OWN))
		return;
	if (s->published == H2C_MAX_CREDITS) {
		s->stop = H23_PUBLICATION_LIMIT;
		return;
	}
	if (h2_diff(&s->diff, bd, old[0]) ||
	    h2_diff(&s->diff, bd + 4, old[1]) ||
	    h2_diff(&s->diff, H2_RX_CURR, bd) ||
	    h2_diff(&s->diff, H2_RX_CTRL, H2_DMA_EN)) {
		s->stop = H23_DESCRIPTOR;
		return;
	}
	if (!h23_guard(s) || s->bmu2 == H2_BMU2_FULL)
		return;

	s->pending = bd;
	s->submitted = s->now;
	s->crossable |= bit;
	old[0] = H2_LEGACY_RX_CTRL;
	old[1] = 0;
	h2_publish(bd, s->start, &published, &strobe, &strobe_tick);
	s->published += published;
	s->strobes += strobe;
	/* Copy can take OWN before the strobe. Retire it by the same checks. */
}

static void h23_run(struct h23_state *s, struct h1_snapshot *base)
{
	bool nominal_seen = false;
	u32 bmu2 = s->bmu2;

	while (h23_guard(s) && h23_profile(s)) {
		u32 returned;
		u32 cursor = s->cursor, wraps = s->wraps;
		bool advanced;

		if (!h23_scan(s, base, &returned) ||
		    !h23_guard(s) ||
		    !h23_advance(s, h1_read(H2_RX_CURR)))
			return;
		advanced = s->cursor != cursor || s->wraps != wraps;
		if (s->bmu2 == bmu2)
			s->stagnant += returned;
		bmu2 = s->bmu2;
		if (s->pending) {
			unsigned int index = (s->pending - RX_RING) / BD_BYTES;

			if (!(base->rx[index * BD_WORDS] & BD_OWN) &&
			    !(s->crossable & (1ULL << index))) {
				s->pending = 0;
				s->recycled++;
			}
		}
		if (h23_nominal(s) && !s->pending) {
			if (nominal_seen && !advanced && !returned) {
				s->stop = s->published ? H23_RECYCLED : H23_NATURAL;
				return;
			}
			nominal_seen = true;
			continue;
		}
		/* CURR can advance after a sweep has read the affected descriptors. */
		if (advanced)
			continue;
		h23_recycle(s, base);
		if (s->stop)
			return;
	}
}

static void h23_drain(struct h1_snapshot *sample)
{
	struct h23_state s = {};
	unsigned int i;

	s.start = s.now = h1_read(TIMER_COUNTER);
	if (h23_guard(&s)) {
		s.initial_bmu1 = s.bmu1;
		s.initial_bmu2 = s.bmu2;
		if (h23_nominal(&s)) {
			/* H1 keeps ownership and the stability decision on this path. */
			for (i = 0; i < BD_COUNT; i++)
				s.own += !!(h1_read(RX_RING + i * BD_BYTES) & BD_OWN);
			s.initial_own = s.own;
			s.cursor = h1_read(H2_RX_CURR);
		} else if (h23_anchor(&s, sample)) {
			h23_run(&s, sample);
		}
	}
	h2_field("H2.3 drain reason=", s.stop);
	h2_field(" bmu1_initial=", s.initial_bmu1);
	h2_field(" bmu1_final=", s.bmu1);
	h2_field(" bmu2_initial=", s.initial_bmu2);
	h2_field(" bmu2_final=", s.bmu2);
	h2_field(" own_initial=", s.initial_own);
	h2_field(" own_final=", s.own);
	h2_field(" published=", s.published);
	h2_field(" strobes=", s.strobes);
	h2_field(" recycled=", s.recycled);
	h2_field(" natural=", s.natural);
	h2_field(" wraps=", s.wraps);
	h2_field(" curr=", s.cursor);
	h2_field(" pending=", s.pending);
	h2_field(" ticks=", s.start - s.now);
	h1_puts("\r\n");

	if (s.stop > H23_RECYCLED)
		h1_fail("H2.3 drainage", s.diff.addr, s.diff.expected, s.diff.actual);
}
#endif /* CONFIG_COMCERTO_PFE_H2_3 */
