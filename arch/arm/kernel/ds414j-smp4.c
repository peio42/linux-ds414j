// SPDX-License-Identifier: GPL-2.0-only
#include <linux/init.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/mm.h>
#include <linux/of.h>
#include <linux/panic.h>
#include <linux/regmap.h>
#include <linux/smp.h>
#include <linux/workqueue.h>

#include <asm/barrier.h>
#include <asm/cacheflush.h>
#include <asm/cputype.h>
#include <asm/ds414j-smp2b.h>
#include <asm/ds414j-smp4.h>
#include <asm/ds414j-smp5.h>
#include <asm/smp.h>
#include <asm/smp_plat.h>

#define A9DP_RESET		0x78
#define A9DP_CLOCK		0x74
#define A9DP_POWER		0x2c
#define CPU1_RESET		BIT(2)
#define CPU1_CLOCK		BIT(2)
#define CPU1_CLAMP		BIT(6)
#define CPU1_POWER_DOWN		BIT(7)
#define DDR_REMAP_DISABLE	BIT(4)
#define A32_PARK		0xeafffffe

extern const u8 ds414j_secondary_vector[], ds414j_secondary_vector_end[];

struct ds414j_secondary_trace {
	u32 stage, mpidr, midr, sctlr;
};

static bool attempted, vector_published, reached_c;

#ifdef CONFIG_COMCERTO_DS414J_SMP5
struct ds414j_a9_record {
	u32 status, midr, mpidr, before, after, fault_pc;
} __aligned(DS414J_A9_RECORD_SIZE);

static_assert(sizeof(struct ds414j_a9_record) == DS414J_A9_RECORD_SIZE);
static_assert(offsetof(struct ds414j_a9_record, fault_pc) == DS414J_A9_FAULT_PC);

extern struct ds414j_a9_record ds414j_a9_records[2];

static bool ds414j_a9_report(unsigned int cpu, bool remote)
{
	const struct ds414j_a9_record *record = &ds414j_a9_records[cpu];
	u32 status, before, after;
	bool valid;

	/*
	 * CPU1 writes with its MMU and D-cache off. CPU0 never dirties this
	 * private line after the clean that precedes release.
	 */
	if (remote) {
		dsb(sy);
		asm volatile("mcr p15, 0, %0, c7, c6, 1" : : "r" (record) : "memory");
		dsb(sy);
	}
	status = READ_ONCE(record->status);
	dsb(sy);
	before = READ_ONCE(record->before);
	after = READ_ONCE(record->after);
	valid = status == DS414J_A9_PASS &&
		(after & DS414J_A9_REQUIRED) == DS414J_A9_REQUIRED &&
		READ_ONCE(record->midr) == 0x412fc091 &&
		(READ_ONCE(record->mpidr) & MPIDR_HWID_BITMASK) == 0x900 + cpu;
#ifdef CONFIG_COMCERTO_DS414J_NO742231
	valid = valid && !((before | after) & DS414J_A9_742231) &&
		!((before ^ after) & ~DS414J_A9_REQUIRED);
#endif
	pr_info("SMP5 A9 errata cpu=%u %s status=%u MIDR=%08x MPIDR=%08x before=%08x after=%08x mask=%08x fault_pc=%08x\n",
		cpu, valid ? "PASS" : "FAIL", status, READ_ONCE(record->midr),
		READ_ONCE(record->mpidr), before, after,
		DS414J_A9_REQUIRED, READ_ONCE(record->fault_pc));
	return valid;
}
#endif

static void __init ds414j_smp4_init_cpus(void)
{
	ds414j_smp_scu_select();
}

static void ds414j_smp4_report_trace(bool detail)
{
	const struct ds414j_secondary_trace *trace = __va(DS414J_SECONDARY_TRACE);
	u32 stage;

	/* The reserved line has no dirty bytes on CPU0 after publication. */
	dsb(sy);
	asm volatile("mcr p15, 0, %0, c7, c6, 1" : : "r" (trace) : "memory");
	dsb(sy);
	stage = READ_ONCE(trace->stage);
	dsb(sy);
	if (!detail) {
		pr_info("SMP4 CPU1 trace: stage=%u generic_c=%u\n",
			stage, READ_ONCE(reached_c));
		return;
	}
	pr_info("SMP4 CPU1 trace: stage=%u MPIDR=%08x MIDR=%08x SCTLR=%08x generic_c=%u\n",
		stage, READ_ONCE(trace->mpidr),
		READ_ONCE(trace->midr), READ_ONCE(trace->sctlr), READ_ONCE(reached_c));
}

static bool ds414j_smp4_ddr_ready(void)
{
	struct device_node *node;
	const void *low = __va(0);
	void __iomem *gpio;
	u32 bounds[2], misc;
	int ret;

	node = of_find_node_by_path("/reserved-memory/secondary-boot@0");
	if (!node)
		return false;
	ret = of_property_read_u32_array(node, "reg", bounds, ARRAY_SIZE(bounds));
	of_node_put(node);
	if (ret || bounds[0] || bounds[1] != PAGE_SIZE ||
	    !virt_addr_valid(low) || !PageReserved(virt_to_page(low)))
		return false;

	gpio = ioremap(SMP2B_GPIO_BASE + 0x34, sizeof(u32));
	if (!gpio)
		return false;
	misc = readl(gpio);
	iounmap(gpio);
	return misc != U32_MAX && (misc & DDR_REMAP_DISABLE);
}

static bool ds414j_smp4_transition(struct regmap *map, u32 reg, u32 mask,
				  u32 expected)
{
	unsigned int readback;

	if (regmap_update_bits(map, reg, mask, expected & mask))
		return false;
	dsb(sy);
	return !regmap_read(map, reg, &readback) && readback == expected;
}

static int ds414j_smp4_boot_cpu(unsigned int cpu, struct task_struct *idle)
{
	const size_t size = ds414j_secondary_vector_end - ds414j_secondary_vector;
	const phys_addr_t target = __pa_symbol(secondary_startup_arm);
	struct ds414j_secondary_trace *trace = __va(DS414J_SECONDARY_TRACE);
	struct regmap *map;
	unsigned int reset, power, clock;
	void *low = __va(0);

	if (cpu != 1 || cpu_logical_map(cpu) != DS414J_CPU1_HWID || attempted)
		return -EINVAL;
	attempted = true;

#ifdef CONFIG_COMCERTO_DS414J_SMP5
	if (!ds414j_a9_report(0, false))
		return -EIO;
	__sync_cache_range_w(&ds414j_a9_records[1], DS414J_A9_RECORD_SIZE);
#endif

	if (!ds414j_smp_scu_ready() || !ds414j_smp4_ddr_ready() ||
	    size > DS414J_SECONDARY_TRACE || (target & 3) || target > U32_MAX) {
		pr_err("SMP4 CPU1 refused: SCU, low DDR or vector precondition\n");
		return -EIO;
	}

	map = syscon_regmap_lookup_by_compatible("mindspeed,comcerto2000-clk-rst");
	if (IS_ERR(map))
		return PTR_ERR(map);
	if (regmap_read(map, A9DP_RESET, &reset) ||
	    regmap_read(map, A9DP_POWER, &power) ||
	    regmap_read(map, A9DP_CLOCK, &clock))
		return -EIO;
	pr_info("SMP4 CPU1 before release: reset=%08x power=%08x clock=%08x\n",
		reset, power, clock);
	if (reset == U32_MAX || power == U32_MAX || clock == U32_MAX ||
	    !(reset & CPU1_RESET) || (power & (CPU1_CLAMP | CPU1_POWER_DOWN)) ||
	    !(clock & CPU1_CLOCK))
		return -EIO;

	memcpy(low, ds414j_secondary_vector, size);
	WRITE_ONCE(*(u32 *)(low + DS414J_SECONDARY_TARGET), (u32)target);
	memset(trace, 0, sizeof(*trace));
	/* Separate code and witness cache lines; clean through the PoC. */
	__sync_cache_range_w(low, size);
	sync_cache_w(trace);
	dsb(sy);
	vector_published = true;
	pr_info("SMP4 CPU1 trampoline published: PA 0 -> %pa, trace PA 0x%x\n",
		&target, DS414J_SECONDARY_TRACE);

	/* From this point, a failed readback cannot establish that CPU1 stayed reset. */
	if (!ds414j_smp4_transition(map, A9DP_RESET, CPU1_RESET, reset & ~CPU1_RESET)) {
		ds414j_smp4_report_trace(true);
		panic("SMP4 CPU1 release ambiguous (reset); preserve secondary context");
	}
	pr_info("SMP4 CPU1 reset released: reset=%08x\n", reset & ~(unsigned int)CPU1_RESET);
	if (!ds414j_smp4_transition(map, A9DP_POWER, CPU1_CLAMP, power) ||
	    !ds414j_smp4_transition(map, A9DP_CLOCK, CPU1_CLOCK, clock)) {
		ds414j_smp4_report_trace(true);
		panic("SMP4 CPU1 release ambiguous (clamp/clock); preserve secondary context");
	}
	return 0;
}

static void ds414j_smp4_secondary_init(unsigned int cpu)
{
#ifdef CONFIG_COMCERTO_DS414J_SMP5
	if (cpu == 1 && !ds414j_a9_report(cpu, false))
		panic("SMP5 CPU1 errata precondition failed; no online transition");
#endif
	if (cpu == 1)
		WRITE_ONCE(reached_c, true);
}

static void ds414j_smp4_timeout(unsigned int cpu)
{
	ds414j_smp4_report_trace(true);
#ifdef CONFIG_COMCERTO_DS414J_SMP5
	ds414j_a9_report(cpu, true);
#endif
	/* Do not return into __cpu_up(): a late CPU may still use secondary_data. */
	panic("SMP4 CPU%u startup timed out; preserve secondary context, no retry", cpu);
}

static const struct smp_operations ds414j_smp4_ops __initconst = {
	.smp_init_cpus = ds414j_smp4_init_cpus,
	.smp_boot_secondary = ds414j_smp4_boot_cpu,
	.smp_secondary_init = ds414j_smp4_secondary_init,
	.smp_secondary_timeout = ds414j_smp4_timeout,
};
CPU_METHOD_OF_DECLARE(ds414j_smp4, "synology,ds414j-smp", &ds414j_smp4_ops);

static void ds414j_smp4_sample_cpu1(struct work_struct *work)
{
	void __iomem *priv = ioremap(SMP2B_PRIV_BASE, 0x1000);
	struct smp2b_sample s = {};
	unsigned int cpu;

	if (!priv)
		return;
	cpu = get_cpu();
	smp2b_read_cpu(&s);
	s.gicc_ctrl = readl_relaxed(priv + 0x100);
	s.gicc_pmr = readl_relaxed(priv + 0x104);
	s.gt_ctrl = readl_relaxed(priv + 0x208);
	SMP2B_READ_GT(&s, readl_relaxed, priv);
	put_cpu();
	iounmap(priv);
	pr_info("SMP4 CPU%u sample: MIDR=%08x MPIDR=%08x ACTLR=%08x SCTLR=%08x GICC_CTLR=%08x PMR=%08x GT_CTRL=%08x GT=%08x%08x valid=%u\n",
		cpu, s.midr, s.mpidr, s.actlr, s.sctlr, s.gicc_ctrl, s.gicc_pmr,
		s.gt_ctrl, s.gt_hi, s.gt_lo, s.gt_valid);
}
static DECLARE_WORK(ds414j_smp4_cpu1_work, ds414j_smp4_sample_cpu1);

static int __init ds414j_smp4_late(void)
{
	bool detail = !IS_ENABLED(CONFIG_COMCERTO_DS414J_SMP6) ||
		      IS_ENABLED(CONFIG_COMCERTO_DS414J_SMP2B);

#ifdef CONFIG_COMCERTO_DS414J_SMP5
	if (!attempted)
		ds414j_a9_report(0, false);
#endif
	if (vector_published) {
		ds414j_smp4_report_trace(detail || !cpu_online(1));
		pr_info("SMP4 CPU1 online=%u\n", cpu_online(1));
		if (detail && cpu_online(1))
			schedule_work_on(1, &ds414j_smp4_cpu1_work);
	}
	return 0;
}
late_initcall(ds414j_smp4_late);

bool ds414j_smp4_restart_prepare(void)
{
	u32 *low = __va(0);

	if (smp_processor_id() != 0 || num_online_cpus() != 1) {
		pr_emerg("SMP4 restart refused: CPU0 did not stop secondary CPUs\n");
		return false;
	}
	if (vector_published) {
		/* Do not leave a route to stale secondary_data across warm reset. */
		WRITE_ONCE(low[0], A32_PARK);
		WRITE_ONCE(low[DS414J_SECONDARY_TARGET / sizeof(*low)], 0);
		__sync_cache_range_w(low, DS414J_SECONDARY_TARGET + sizeof(*low));
		dsb(sy);
		pr_emerg("SMP4 restart: CPU1 offline, low vector parked\n");
	}
	return true;
}
