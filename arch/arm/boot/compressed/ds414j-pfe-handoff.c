// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bits.h>
#include <linux/compiler.h>
#include <linux/types.h>

#include <linux/libfdt.h>

#ifdef CONFIG_SYNOLOGY_DS414J_BOOT_DIAGNOSTICS
#include <asm/ds414j-boot-diagnostics.h>
#endif

#define HANDOFF_IMAGE_END		0x07000000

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

struct handoff_reg {
	u32 addr;
	u32 value;
};

struct handoff_transition {
	u32 addr;
	u32 before;
	u32 after;
};

/* Includes the first step so the same table can verify all final controls. */
static const struct handoff_transition b2[] = {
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

struct handoff_snapshot {
	u32 csr[COUNT(witnesses)];
	u32 rx[BD_COUNT * BD_BYTES / sizeof(u32)];
	u32 tx[BD_COUNT * BD_BYTES / sizeof(u32)];
};

/* Physical addresses before the ARM decompressor creates a mapping. */
static u32 handoff_read(u32 addr)
{
	return *(volatile u32 *)(unsigned long)addr;
}

static void handoff_store(u32 addr, u32 value)
{
	*(volatile u32 *)(unsigned long)addr = value;
}

static void handoff_barrier(void)
{
	asm volatile("dsb sy" : : : "memory");
}

static void handoff_putc(char c)
{
	unsigned int i;
	u32 status;

	for (i = 0; i < UART_POLLS; i++) {
		status = handoff_read(UART1 + UART_LSR);
		if (status != ~0U && (status & UART_LSR_THRE)) {
			handoff_store(UART1, c);
			return;
		}
	}
}

static void handoff_puts(const char *s)
{
	while (*s)
		handoff_putc(*s++);
}

static void handoff_hex(u32 value)
{
	static const char hex[] = "0123456789abcdef";
	int shift;

	for (shift = 28; shift >= 0; shift -= 4)
		handoff_putc(hex[(value >> shift) & 0xf]);
}

#ifdef CONFIG_SYNOLOGY_DS414J_BOOT_DIAGNOSTICS
static void boot_diag_sample_early(struct boot_diag_sample *s)
{
	unsigned int i;

	boot_diag_read_cpu(s);
#define READ_CLK(name, off) s->name = handoff_read(COMCERTO_CLK_BASE + (off));
#define READ_GPIO(name, off) s->name = handoff_read(COMCERTO_GPIO_BASE + (off));
#define READ_L2(name, off) s->name = handoff_read(COMCERTO_L2_BASE + (off));
#define READ_PRIV(name, off) s->name = handoff_read(COMCERTO_PRIV_BASE + (off));
#define READ_GICD(name, off) s->name = handoff_read(COMCERTO_GICD_BASE + (off));
	BOOT_DIAG_CLK(READ_CLK)
	BOOT_DIAG_GPIO(READ_GPIO)
	BOOT_DIAG_L2(READ_L2)
	if (boot_diag_has_private(s)) {
		BOOT_DIAG_PRIV(READ_PRIV)
		BOOT_DIAG_GICD(READ_GICD)
		BOOT_DIAG_READ_GT(s, handoff_read, COMCERTO_PRIV_BASE);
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

static void boot_diag_print_early(const char *point, const struct boot_diag_sample *s)
{
	unsigned int i;

	handoff_puts(point);
	handoff_puts(" begin");
#define PRINT(name, ...) do {				\
	handoff_puts(" " #name "=");				\
	handoff_hex(s->name);					\
} while (0);
	BOOT_DIAG_CPU(PRINT)
	PRINT(cpsr)
	BOOT_DIAG_CLK(PRINT)
	BOOT_DIAG_GPIO(PRINT)
	BOOT_DIAG_L2(PRINT)
	if (s->private_valid) {
		BOOT_DIAG_PRIV(PRINT)
		BOOT_DIAG_GICD(PRINT)
		if (s->gt_valid) {
			handoff_puts(" gt=");
			handoff_hex(s->gt_hi);
			handoff_hex(s->gt_lo);
		} else {
			handoff_puts(" gt=unavailable");
		}
	} else {
		handoff_puts(" private=unavailable");
	}
#undef PRINT
	if (s->ddr_valid) {
		for (i = 0; i < COUNT(s->ddr); i++) {
			handoff_puts(" ddr_");
			handoff_hex(i * sizeof(u32));
			handoff_putc('=');
			handoff_hex(s->ddr[i]);
		}
	} else {
		handoff_puts(" ddr=unavailable");
	}
	handoff_puts(" end\r\n");
}
#endif

static __noreturn void handoff_fail(const char *stage, u32 addr, u32 want, u32 got)
{
	handoff_puts("H1 FAIL ");
	handoff_puts(stage);
	handoff_puts(" addr=");
	handoff_hex(addr);
	handoff_puts(" expected=");
	handoff_hex(want);
	handoff_puts(" actual=");
	handoff_hex(got);
	handoff_puts("\r\n");
	handoff_barrier();
	for (;;)
		asm volatile("wfe");
}

static void handoff_expect(const char *stage, u32 addr, u32 want)
{
	u32 actual = handoff_read(addr);

	if (actual != want)
		handoff_fail(stage, addr, want, actual);
}

static void handoff_change(const char *stage, const struct handoff_transition *step)
{
	handoff_expect(stage, step->addr, step->before);
	handoff_barrier();
	handoff_store(step->addr, step->after);
	handoff_barrier();
	handoff_expect(stage, step->addr, step->after);
}

#define HANDOFF_APB_PROFILE							\
	{ AXI_RESET_1, 0 }, { CLK_RST + 0x044, 0xff },			\
	{ CLK_RST + 0x100, 3 }, { CLK_RST + 0x104, 2 }, { CLK_RST + 0x108, 0 }, \
	{ CLK_RST + 0x130, 5 }, { CLK_RST + 0x134, 0xc }, { CLK_RST + 0x138, 0 }

static void handoff_check_apb(void)
{
	static const struct handoff_reg profile[] = {
		HANDOFF_APB_PROFILE,
	};
	unsigned int i;

	for (i = 0; i < COUNT(profile); i++)
		handoff_expect("APB", profile[i].addr, profile[i].value);
}

static void handoff_wait(u32 ticks)
{
	u32 start = handoff_read(TIMER_COUNTER), last = start;
	unsigned int poll, stalled = 0;
	u32 now;

	for (poll = 0; poll < TIMER_POLLS; poll++) {
		now = handoff_read(TIMER_COUNTER);
		if (start - now >= ticks)
			return;
		if (now != last)
			stalled = 0;
		else if (++stalled == TIMER_STALL_POLLS)
			break;
		last = now;
	}
	handoff_fail("timer-stalled", TIMER_COUNTER, ticks, start - last);
}

static void handoff_check_unused(void)
{
	static const u32 other_mac[] = { 0x9c220000, 0x9c330000 };
	unsigned int i;
	u32 ncr;

	handoff_expect("HIF version", COPY, 0x10);
	handoff_expect("Copy IRQ", COPY + 0x38, 0);
	handoff_expect("EGPI2", 0x9c230004, 0);
	handoff_expect("EGPI3", 0x9c340004, 0);
	for (i = 0; i < COUNT(other_mac); i++) {
		ncr = handoff_read(other_mac[i]);
		if (ncr & 0xc)
			handoff_fail("other GEM", other_mac[i], 0, ncr);
	}
	for (i = 0; i < COUNT(nocopy_offsets); i++)
		handoff_expect("NoCopy", NOCOPY + nocopy_offsets[i], 0);
}

static void handoff_check_cursor(u32 addr, u32 base)
{
	u32 cursor = handoff_read(addr);

	if (cursor - base >= BD_COUNT * BD_BYTES || (cursor & (BD_BYTES - 1)))
		handoff_fail("Copy cursor", addr, base, cursor);
}

static void handoff_check_idle(void)
{
	u32 fifo;

	handoff_expect("TMU ingress", TMU_FIFO, 0);
	fifo = handoff_read(EGPI1_FIFO_DEBUG);
	if (fifo & EGPI1_TX_FIELDS)
		handoff_fail("EGPI1 TX fields", EGPI1_FIFO_DEBUG, 0, fifo);
	handoff_expect("BMU1 control", BMU1_CTRL, 1);
	handoff_expect("BMU2 control", BMU2_CTRL, 1);
	handoff_expect("BMU1 remaining", BMU1_REMAINING, 256);
	handoff_expect("BMU2 remaining", BMU2_REMAINING, 3072);
}

static void handoff_check_rings(void)
{
	unsigned int i;

	handoff_expect("RX BDP", COPY + 0x24, RX_RING);
	handoff_expect("TX BDP", COPY + 0x10, TX_RING);
	handoff_check_cursor(COPY + 0x40, RX_RING);
	handoff_check_cursor(COPY + 0x08, TX_RING);
	for (i = 0; i < BD_COUNT; i++) {
		u32 rx = RX_RING + i * BD_BYTES;
		u32 tx = TX_RING + i * BD_BYTES;
		u32 next = ((i + 1) % BD_COUNT) * BD_BYTES;
		u32 ctrl = handoff_read(rx);

		if ((ctrl & BD_OWN) && (ctrl & (BD_RX | BD_LEN)) != (BD_RX | BUFFER_BYTES))
			handoff_fail("RX offered control", rx, BD_RX | BUFFER_BYTES, ctrl);
		handoff_expect("RX data", rx + 8, RX_BUFFERS + i * BUFFER_BYTES);
		handoff_expect("RX next", rx + 12, RX_RING + next);
		handoff_expect("TX data", tx + 8, TX_BUFFERS + i * BUFFER_BYTES);
		handoff_expect("TX next", tx + 12, TX_RING + next);
	}
}

static void handoff_sample(struct handoff_snapshot *sample)
{
	unsigned int i;

	for (i = 0; i < COUNT(witnesses); i++) {
		sample->csr[i] = handoff_read(witnesses[i]);
		if (sample->csr[i] == ~0U)
			handoff_fail("witness inaccessible", witnesses[i], 0, sample->csr[i]);
	}
	for (i = 0; i < COUNT(sample->rx); i++) {
		sample->rx[i] = handoff_read(RX_RING + i * sizeof(u32));
		sample->tx[i] = handoff_read(TX_RING + i * sizeof(u32));
	}
	for (i = 0; i < BD_COUNT; i++) {
		u32 ctrl = sample->tx[i * BD_BYTES / sizeof(u32)];

		if (ctrl & BD_OWN)
			handoff_fail("TX OWN", TX_RING + i * BD_BYTES, 0, ctrl);
	}
}

static void handoff_check_sample(const struct handoff_snapshot *sample)
{
	unsigned int i;

	for (i = 0; i < COUNT(witnesses); i++)
		handoff_expect("witness changed", witnesses[i], sample->csr[i]);
	for (i = 0; i < COUNT(sample->rx); i++) {
		handoff_expect("RX ring changed", RX_RING + i * sizeof(u32), sample->rx[i]);
		handoff_expect("TX ring changed", TX_RING + i * sizeof(u32), sample->tx[i]);
	}
}

static void handoff_preserve_mac(u32 fdt_addr)
{
	void *fdt = (void *)(unsigned long)fdt_addr;
	u32 low = handoff_read(GEM0_NCR + 0x88);
	u32 high = handoff_read(GEM0_NCR + 0x8c) & 0xffff;
	const u8 *configured;
	u8 mac[] = { low, low >> 8, low >> 16, low >> 24, high, high >> 8 };
	int port, len, ret;

	port = fdt_path_offset(fdt, "/pfe@9c000000/ethernet-port");
	if (port < 0)
		handoff_fail("Ethernet DT node", fdt_addr, 0, port);
	configured = fdt_getprop(fdt, port, "local-mac-address", &len);
	if (!configured || len != sizeof(mac))
		handoff_fail("Ethernet MAC property", fdt_addr, sizeof(mac), len);

	/* Keep an explicitly provisioned property. Reject inherited BSP defaults. */
	if (configured[0] | configured[1] | configured[2] |
	    configured[3] | configured[4] | configured[5]) {
		if (configured[0] & 1)
			handoff_fail("Ethernet MAC multicast", fdt_addr, 0, configured[0]);
		handoff_puts("H1 GEM0 MAC provisioned in DT\r\n");
		return;
	}
	if ((mac[0] & 3) || !(low | high) ||
	    (low == 0x0c0b0a00 && high == 0x0e0d) ||
	    (low == 0xefcded00 && high == 0xccaa) ||
	    (low == 0x009b0800 && !high)) {
		handoff_puts("H1 GEM0 MAC requires provisioning\r\n");
		return;
	}

	ret = fdt_setprop_inplace(fdt, port, "local-mac-address", mac, sizeof(mac));
	if (ret)
		handoff_fail("Ethernet MAC fixup", fdt_addr, 0, ret);
	handoff_puts("H1 GEM0 MAC saved in DT\r\n");
}

void ds414j_pfe_handoff(u32 fdt);

static void handoff_drain_rx(struct handoff_snapshot *sample);

void ds414j_pfe_handoff(u32 fdt)
{
#ifdef CONFIG_SYNOLOGY_DS414J_BOOT_DIAGNOSTICS
	struct boot_diag_sample b1 = {}, b2_sample = {};
#endif
	const struct handoff_transition sys = { AXI_RESET_1, 0, PFE_SYS_RESET };
	struct handoff_snapshot sample;
	unsigned int i;
	u32 timer;

	handoff_puts("H1 pre-decompression\r\n");
	if (fdt < 0x06000000 || fdt >= HANDOFF_IMAGE_END || (fdt & 7))
		handoff_fail("appended DTB address", fdt, 0x06000000, fdt);
	handoff_expect("appended DTB magic", fdt, 0xedfe0dd0);
	{
		u32 bytes = fdt_totalsize((void *)(unsigned long)fdt);

		if (bytes < sizeof(struct fdt_header) || bytes > HANDOFF_IMAGE_END - fdt)
			handoff_fail("appended DTB size", fdt, HANDOFF_IMAGE_END - fdt, bytes);
	}
	handoff_expect("SoC", SOC_ID, 0x010001a6);
	handoff_check_apb();
	handoff_expect("L2 control", L2_CTRL, 0);
	timer = handoff_read(TIMER_CONTROL);
	if ((timer & 0xff03) != 3 || timer == ~0U)
		handoff_fail("timer control", TIMER_CONTROL, 3, timer);
	handoff_wait(TIMER_HZ / 1000);

	handoff_check_unused();
	handoff_expect("TMU PHY0 route", 0x9c3100f0, 0xc0210030);
	handoff_expect("initial NCR", GEM0_NCR, b2[0].before);
	for (i = 2; i < COUNT(b2); i++)
		handoff_expect("initial control", b2[i].addr, b2[i].before);
	handoff_check_rings();
#ifdef CONFIG_SYNOLOGY_DS414J_BOOT_DIAGNOSTICS
	boot_diag_sample_early(&b1);
#endif
	handoff_preserve_mac(fdt);

	handoff_change("GEM0 RX", &b2[0]);
	handoff_wait(TIMER_HZ);
	handoff_drain_rx(&sample);
	handoff_check_idle();
	handoff_sample(&sample);
	handoff_wait(TIMER_HZ);
	handoff_check_sample(&sample);
	handoff_check_rings();
	handoff_check_idle();
	handoff_puts("H1 RX closed, B2 witnesses stable\r\n");

	handoff_change("GEM0 TX", &b2[1]);
	handoff_check_idle();
	for (i = 2; i < COUNT(b2); i++)
		handoff_change("B2 stop", &b2[i]);

	handoff_wait(TIMER_HZ / 50);
	handoff_check_unused();
	for (i = 1; i < COUNT(b2); i++)
		handoff_expect("final control", b2[i].addr, b2[i].after);
	handoff_check_rings();
	handoff_check_sample(&sample);
	handoff_check_idle();
	handoff_puts("H1 B2 PASS, CLASS_PE_STATUS=");
	handoff_hex(handoff_read(CLASS_PE_STATUS));
	handoff_puts(" RX_CURR=");
	handoff_hex(handoff_read(COPY + 0x40));
	handoff_puts(" TX_CURR=");
	handoff_hex(handoff_read(COPY + 0x08));
	handoff_puts("\r\n");

	handoff_check_apb();
	/* After this write the PFE MMIO window is inaccessible. */
	handoff_change("SYS assert", &sys);
	handoff_puts("H1 SYS held before decompression\r\n");
	handoff_barrier();
#ifdef CONFIG_SYNOLOGY_DS414J_BOOT_DIAGNOSTICS
	boot_diag_sample_early(&b2_sample);
	/* Defer the extra UART output until both samples are complete. */
	boot_diag_print_early("SMP2b B1", &b1);
	boot_diag_print_early("SMP2b B2", &b2_sample);
#endif
}

#define LEGACY_RX_CTRL		(COPY + 0x20)
#define LEGACY_RX_CURR		(COPY + 0x40)
#define LEGACY_RX_STATUS		(COPY + 0x30)
#define LEGACY_RX_DMA_STATUS	(COPY + 0x4c)
#define LEGACY_POLL_CTRL		(COPY + 0x3c)
#define LEGACY_DMA_EN		BIT(0)
#define LEGACY_START		BIT(2)
#define LEGACY_LEGACY_RX_CTRL	(BD_OWN | BD_RX | BUFFER_BYTES)
#define LEGACY_RX_COMPLETE		(BIT(24) | BD_RX | BIT(18)) /* XFER, DIR, LIFM */
#define LEGACY_MIN_RX_LENGTH	(6 + 14) /* Barebox HIF prefix and Ethernet header */
#define LEGACY_BMU2_FULL		3072

struct rx_difference {
	u32 addr, expected, actual;
};

static bool rx_diff(struct rx_difference *diff, u32 addr, u32 expected)
{
	u32 actual = handoff_read(addr);

	if (expected == actual)
		return false;
	*diff = (struct rx_difference) { addr, expected, actual };
	return true;
}

static bool rx_returned(u32 ctrl)
{
	u32 len = ctrl & BD_LEN;

	return (ctrl & (BD_OWN | LEGACY_RX_COMPLETE)) == LEGACY_RX_COMPLETE &&
	       len >= LEGACY_MIN_RX_LENGTH && len <= BUFFER_BYTES;
}

static void rx_field(const char *name, u32 value)
{
	handoff_puts(name);
	handoff_hex(value);
}

static __always_inline void rx_publish(u32 bd, u32 start, u32 *published,
					 u32 *strobe, u32 *strobe_tick)
{
	handoff_store(bd + 4, 0);
	handoff_barrier();
	handoff_store(bd, LEGACY_LEGACY_RX_CTRL);
	handoff_barrier();
	*published = 1;

	/* Catch activity before the strobe without issuing a second write. */
	if (handoff_read(bd) == LEGACY_LEGACY_RX_CTRL &&
	    handoff_read(LEGACY_RX_CURR) == bd && handoff_read(LEGACY_RX_CTRL) == LEGACY_DMA_EN) {
		*strobe_tick = start - handoff_read(TIMER_COUNTER);
		handoff_store(LEGACY_RX_CTRL, LEGACY_DMA_EN | LEGACY_START);
		handoff_barrier();
		*strobe = 1;
	}
}

#define DRAIN_BMU1_FULL		256
#define DRAIN_POLL_BUDGET	(5 * TIMER_HZ)
#define DRAIN_CREDIT_BUDGET	(TIMER_HZ / 100)
#define DRAIN_MAX_CREDITS	512
#define DRAIN_STAGNANT_CREDITS	16
#define BD_WORDS		(BD_BYTES / sizeof(u32))

enum drain_stop {
	DRAIN_NATURAL,
	DRAIN_RECYCLED,
	DRAIN_TIMER,
	DRAIN_RESET,
	DRAIN_PROFILE,
	DRAIN_INVENTORY,
	DRAIN_CURSOR,
	DRAIN_DESCRIPTOR,
	DRAIN_CREDIT_TIMEOUT,
	DRAIN_TOTAL_TIMEOUT,
	DRAIN_PUBLICATION_LIMIT,
	DRAIN_STAGNATION,
};

struct drain_state {
	struct rx_difference diff;
	/* Offered BDs that CURR has not yet crossed. OWN may already be clear. */
	u64 crossable;
	u32 start, now, stopped_timer;
	u32 bmu1, bmu2, initial_bmu1, initial_bmu2;
	u32 own, initial_own, cursor, pending, submitted;
	u32 published, strobes, recycled, natural, wraps;
	u32 stagnant, pause_start;
	bool paused;
	enum drain_stop stop;
};

static bool drain_nominal(const struct drain_state *s)
{
	return s->bmu1 == DRAIN_BMU1_FULL && s->bmu2 == LEGACY_BMU2_FULL;
}

static bool drain_guard(struct drain_state *s)
{
	static const struct handoff_reg profile[] = {
		HANDOFF_APB_PROFILE,
	};
	u32 now = handoff_read(TIMER_COUNTER);
	u32 bmu1, bmu2;
	unsigned int i;

	if (s->now != now)
		s->stopped_timer = 0;
	else if (++s->stopped_timer >= TIMER_STALL_POLLS)
		s->stop = DRAIN_TIMER;
	s->now = now;
	if ((handoff_read(TIMER_CONTROL) & 0xff03) != 3)
		s->stop = DRAIN_TIMER;
	if (handoff_read(AXI_RESET_1))
		s->stop = DRAIN_RESET;
	if (s->stop)
		return false;
	if (s->start - now >= DRAIN_POLL_BUDGET) {
		s->stop = DRAIN_TOTAL_TIMEOUT;
		return false;
	}
	if (s->pending && s->submitted - now >= DRAIN_CREDIT_BUDGET) {
		s->stop = DRAIN_CREDIT_TIMEOUT;
		return false;
	}
	for (i = 1; i < COUNT(profile); i++)
		if (rx_diff(&s->diff, profile[i].addr, profile[i].value)) {
			s->stop = DRAIN_PROFILE;
			return false;
		}

	bmu1 = handoff_read(BMU1_REMAINING);
	bmu2 = handoff_read(BMU2_REMAINING);
	if (bmu1 < s->bmu1 || bmu1 > DRAIN_BMU1_FULL ||
	    bmu2 < s->bmu2 || bmu2 > LEGACY_BMU2_FULL) {
		s->stop = DRAIN_INVENTORY;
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

static bool drain_profile(struct drain_state *s)
{
	struct rx_difference *diff = &s->diff;
	unsigned int i;

	if (rx_diff(diff, L2_CTRL, 0) || rx_diff(diff, COPY, 0x10) ||
	    rx_diff(diff, COPY + 0x38, 0) ||
	    rx_diff(diff, GEM0_NCR, b2[0].after) ||
	    rx_diff(diff, BMU1_CTRL, 1) || rx_diff(diff, BMU2_CTRL, 1) ||
	    rx_diff(diff, COPY + 0x24, RX_RING) || rx_diff(diff, COPY + 0x10, TX_RING) ||
	    rx_diff(diff, 0x9c3100f0, 0xc0210030) || rx_diff(diff, 0x9c3100fc, 0xc0290030) ||
	    rx_diff(diff, 0x9c230004, 0) || rx_diff(diff, 0x9c340004, 0) ||
	    (handoff_read(0x9c220000) & 0xc) || (handoff_read(0x9c330000) & 0xc))
		goto changed;
	for (i = 2; i < COUNT(b2); i++) {
		if (b2[i].addr == LEGACY_RX_CTRL && s->pending &&
		    (handoff_read(LEGACY_RX_CTRL) & ~LEGACY_START) == LEGACY_DMA_EN)
			continue;
		if (rx_diff(diff, b2[i].addr, b2[i].before))
			goto changed;
	}
	for (i = 0; i < COUNT(nocopy_offsets); i++)
		if (rx_diff(diff, NOCOPY + nocopy_offsets[i], 0))
			goto changed;
	return true;

changed:
	s->stop = DRAIN_PROFILE;
	return false;
}

static bool drain_cursor_valid(u32 cursor, u32 ring)
{
	return cursor - ring < BD_COUNT * BD_BYTES && !(cursor & (BD_BYTES - 1));
}

/* Capture a coherent ownership baseline without assuming that RX is idle. */
static bool drain_anchor(struct drain_state *s, struct handoff_snapshot *base)
{
	while (drain_guard(s) && drain_profile(s)) {
		u32 cursor = handoff_read(LEGACY_RX_CURR);
		unsigned int i;

		if (!drain_cursor_valid(cursor, RX_RING)) {
			s->stop = DRAIN_CURSOR;
			return false;
		}
		for (i = 0; i < COUNT(witnesses); i++) {
			base->csr[i] = handoff_read(witnesses[i]);
			if (base->csr[i] == ~0U) {
				s->stop = DRAIN_PROFILE;
				return false;
			}
			if (witnesses[i] == COPY + 0x08 &&
			    !drain_cursor_valid(base->csr[i], TX_RING)) {
				s->stop = DRAIN_CURSOR;
				return false;
			}
		}
		for (i = 0; i < COUNT(base->rx); i++) {
			base->rx[i] = handoff_read(RX_RING + i * sizeof(u32));
			base->tx[i] = handoff_read(TX_RING + i * sizeof(u32));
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
				s->stop = DRAIN_DESCRIPTOR;
				return false;
			}
			if (!(ctrl & BD_OWN))
				continue;
			if ((ctrl & (BD_RX | BD_LEN)) != (BD_RX | BUFFER_BYTES)) {
				s->stop = DRAIN_DESCRIPTOR;
				return false;
			}
			s->own++;
			s->crossable |= 1ULL << i;
		}
		s->cursor = cursor;
		if (!drain_guard(s))
			return false;
		for (i = 0; i < COUNT(base->rx); i++)
			if (handoff_read(RX_RING + i * sizeof(u32)) != base->rx[i])
				break;
		if (i == COUNT(base->rx) && handoff_read(LEGACY_RX_CURR) == cursor) {
			s->initial_own = s->own;
			return true;
		}
	}
	return false;
}

static bool drain_scan(struct drain_state *s, struct handoff_snapshot *base, u32 *returned)
{
	u32 own = 0;
	unsigned int i;

	*returned = 0;
	for (i = 0; i < BD_COUNT; i++) {
		u32 bd = RX_RING + i * BD_BYTES;
		u32 *old = &base->rx[i * BD_WORDS];
		u32 ctrl = handoff_read(bd), status;
		u32 next = RX_RING + ((i + 1) % BD_COUNT) * BD_BYTES;

		if (!(ctrl & BD_OWN))
			handoff_barrier();
		status = handoff_read(bd + 4);
		if (rx_diff(&s->diff, bd + 8, RX_BUFFERS + i * BUFFER_BYTES) ||
		    rx_diff(&s->diff, bd + 12, next))
			goto changed;
		if (ctrl & BD_OWN) {
			if (ctrl != old[0])
				goto changed;
			own++;
		} else if (old[0] & BD_OWN) {
			if (bd == s->pending && !rx_returned(ctrl))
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
		if (rx_diff(&s->diff, TX_RING + i * sizeof(u32), base->tx[i]))
			goto changed;
	for (i = 0; i < COUNT(witnesses); i++) {
		u32 addr = witnesses[i];

		if ((addr == COPY + 0x08 || addr == COPY + 0x14 || addr == COPY + 0x48) &&
		    rx_diff(&s->diff, addr, base->csr[i]))
			goto changed;
		if ((addr == LEGACY_RX_STATUS || addr == LEGACY_RX_DMA_STATUS ||
		     addr == TMU_FIFO || addr == EGPI1_FIFO_DEBUG) && handoff_read(addr) == ~0U) {
			s->stop = DRAIN_PROFILE;
			return false;
		}
	}
	s->own = own;
	return true;

changed:
	s->stop = DRAIN_DESCRIPTOR;
	return false;
}

static bool drain_advance(struct drain_state *s, u32 cursor)
{
	/* CURR alone cannot show a whole lap between polls. All 64 returns can. */
	bool lap = cursor == s->cursor && s->crossable == ~0ULL && !s->own;

	if (!drain_cursor_valid(cursor, RX_RING))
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
	s->stop = DRAIN_CURSOR;
	return false;
}

static bool drain_can_publish(struct drain_state *s)
{
	if (s->stagnant < DRAIN_STAGNANT_CREDITS)
		return true;
	if (!s->paused) {
		s->paused = true;
		s->pause_start = s->now;
	} else if (s->pause_start - s->now >= DRAIN_CREDIT_BUDGET) {
		s->stop = DRAIN_STAGNATION;
	}
	return false;
}

static void drain_recycle(struct drain_state *s, struct handoff_snapshot *base)
{
	u32 bd = s->cursor, published = 0, strobe = 0, strobe_tick;
	unsigned int index = (bd - RX_RING) / BD_BYTES;
	u32 *old = &base->rx[index * BD_WORDS];
	u64 bit = 1ULL << index;

	if (s->pending || s->bmu2 == LEGACY_BMU2_FULL || !drain_can_publish(s) ||
	    (s->crossable & bit) || (old[0] & BD_OWN))
		return;
	if (s->published == DRAIN_MAX_CREDITS) {
		s->stop = DRAIN_PUBLICATION_LIMIT;
		return;
	}
	if (rx_diff(&s->diff, bd, old[0]) ||
	    rx_diff(&s->diff, bd + 4, old[1]) ||
	    rx_diff(&s->diff, LEGACY_RX_CURR, bd) ||
	    rx_diff(&s->diff, LEGACY_RX_CTRL, LEGACY_DMA_EN)) {
		s->stop = DRAIN_DESCRIPTOR;
		return;
	}
	if (!drain_guard(s) || s->bmu2 == LEGACY_BMU2_FULL)
		return;

	s->pending = bd;
	s->submitted = s->now;
	s->crossable |= bit;
	old[0] = LEGACY_LEGACY_RX_CTRL;
	old[1] = 0;
	rx_publish(bd, s->start, &published, &strobe, &strobe_tick);
	s->published += published;
	s->strobes += strobe;
	/* Copy can take OWN before the strobe. Retire it by the same checks. */
}

static void drain_run(struct drain_state *s, struct handoff_snapshot *base)
{
	bool nominal_seen = false;
	u32 bmu2 = s->bmu2;

	while (drain_guard(s) && drain_profile(s)) {
		u32 returned;
		u32 cursor = s->cursor, wraps = s->wraps;
		bool advanced;

		if (!drain_scan(s, base, &returned) ||
		    !drain_guard(s) ||
		    !drain_advance(s, handoff_read(LEGACY_RX_CURR)))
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
		if (drain_nominal(s) && !s->pending) {
			if (nominal_seen && !advanced && !returned) {
				s->stop = s->published ? DRAIN_RECYCLED : DRAIN_NATURAL;
				return;
			}
			nominal_seen = true;
			continue;
		}
		/* CURR can advance after a sweep has read the affected descriptors. */
		if (advanced)
			continue;
		drain_recycle(s, base);
		if (s->stop)
			return;
	}
}

static void handoff_drain_rx(struct handoff_snapshot *sample)
{
	struct drain_state s = {};
	unsigned int i;

	s.start = s.now = handoff_read(TIMER_COUNTER);
	if (drain_guard(&s)) {
		s.initial_bmu1 = s.bmu1;
		s.initial_bmu2 = s.bmu2;
		if (drain_nominal(&s)) {
			/* H1 keeps ownership and the stability decision on this path. */
			for (i = 0; i < BD_COUNT; i++)
				s.own += !!(handoff_read(RX_RING + i * BD_BYTES) & BD_OWN);
			s.initial_own = s.own;
			s.cursor = handoff_read(LEGACY_RX_CURR);
		} else if (drain_anchor(&s, sample)) {
			drain_run(&s, sample);
		}
	}
	rx_field("H2.3 drain reason=", s.stop);
	rx_field(" bmu1_initial=", s.initial_bmu1);
	rx_field(" bmu1_final=", s.bmu1);
	rx_field(" bmu2_initial=", s.initial_bmu2);
	rx_field(" bmu2_final=", s.bmu2);
	rx_field(" own_initial=", s.initial_own);
	rx_field(" own_final=", s.own);
	rx_field(" published=", s.published);
	rx_field(" strobes=", s.strobes);
	rx_field(" recycled=", s.recycled);
	rx_field(" natural=", s.natural);
	rx_field(" wraps=", s.wraps);
	rx_field(" curr=", s.cursor);
	rx_field(" pending=", s.pending);
	rx_field(" ticks=", s.start - s.now);
	handoff_puts("\r\n");

	if (s.stop > DRAIN_RECYCLED)
		handoff_fail("H2.3 drainage", s.diff.addr, s.diff.expected, s.diff.actual);
}
