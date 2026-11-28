// SPDX-License-Identifier: GPL-2.0-only

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/iopoll.h>

#include "pfe.h"

#define PFE_BUS_CBUS		0xc0000000
#define GEM0			0x200000
#define EGPI1			0x210000
#define GEM1			0x220000
#define EGPI2			0x230000
#define BMU1			0x240000
#define BMU2			0x250000
#define HIF_COPY		0x280000
#define HGPI			0x290000
#define PFE_LMEM		0x300000
#define TMU			0x310000
#define PFE_CLASS		0x320000
#define GEM2			0x330000
#define EGPI3			0x340000
#define HIF_NOCOPY		0x350000
#define UTIL			0x360000

#define CORE_CTRL		0x004
#define CORE_ENABLE		BIT(0)
#define CORE_RESET		BIT(1)

#define BMU_UCAST_CONFIG	0x008
#define BMU_UCAST_BASE		0x00c
#define BMU_BUF_SIZE		0x010
#define BMU_BUF_CNT		0x014
#define BMU_INT_ENABLE		0x024
#define BMU_ALLOC		0x030
#define BMU_FREE		0x034
#define BMU_CURR_BUF_CNT	0x03c
#define BMU_REM_BUF_CNT		0x048
#define BMU1_COUNT		256
#define LMEM_BUF_SHIFT		7

#define DDR_HEADER_BYTES	256
#define LMEM_HEADER_BYTES	16
#define PFE_HEADER_SIZES	((DDR_HEADER_BYTES << 16) | LMEM_HEADER_BYTES)
#define GPI_INQ			0x030
#define CLASS_INQ		0x010
#define TMU_INQ			0x008
#define TMU_TX_CTRL		0x104
#define TMU_TEQ_CTRL		0x034
#define TMU_TEQ_QCFG		0x038
#define TMU_TEQ_CFG2		0x054
#define TMU_TEQ_CFG3		0x058
#define TMU_CTRL		0x0e0
#define TMU_SW_RESET		BIT(0)
#define TMU_MEM_INIT		BIT(6)
#define TMU_MEM_INIT_DONE	BIT(7)
#define TMU_LMEM_INIT		BIT(8)
#define TMU_LMEM_INIT_DONE	BIT(9)
#define LOCAL_TIMEOUT_US	20000

static const unsigned int tmu_sched_ctrl[] = { 0x0b8, 0x138, 0x13c, 0x140 };

struct pfe_reg {
	unsigned int offset;
	u32 value;
};

struct pfe_pool {
	unsigned int offset;
	u32 base;
	u32 count;
	u32 shift;
};

static const struct pfe_pool pfe_pools[] = {
	{ BMU1, PFE_BUS_CBUS + PFE_LMEM, BMU1_COUNT, LMEM_BUF_SHIFT },
	{ BMU2, PFE_BMU2_DDR, PFE_BMU2_COUNT, PFE_DDR_BUF_SHIFT },
};

static void pfe_write_regs(void __iomem *base, const struct pfe_reg *regs,
			   size_t count)
{
	size_t i;

	for (i = 0; i < count; i++)
		writel(regs[i].value, base + regs[i].offset);
}

static int pfe_check_reg(struct comcerto_pfe *pfe, unsigned int offset,
			 u32 mask, u32 expected)
{
	u32 value = readl(pfe->cbus + offset);

	if ((value & mask) != expected)
		return dev_err_probe(pfe->dev, -EIO, "CBUS +%#x=%#x expected %#x (mask %#x)\n",
				     offset, value, expected, mask);
	return 0;
}

static int pfe_check_hif_pointers(struct comcerto_pfe *pfe, unsigned int base)
{
	static const unsigned int offsets[] = { 0x08, 0x10, 0x24, 0x40 };
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(offsets); i++) {
		ret = pfe_check_reg(pfe, base + offsets[i], U32_MAX, 0);
		if (ret)
			return ret;
	}
	return 0;
}

static const unsigned int hif_controls[] = { 0x04, 0x20, 0x38 };

static int pfe_check_hif_controls(struct comcerto_pfe *pfe, unsigned int base)
{
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(hif_controls); i++) {
		ret = pfe_check_reg(pfe, base + hif_controls[i], U32_MAX, 0);
		if (ret)
			return ret;
	}
	return 0;
}

int comcerto_pfe_hw_check_nocopy(struct comcerto_pfe *pfe)
{
	int ret;

	ret = pfe_check_hif_controls(pfe, HIF_NOCOPY);
	if (ret)
		return ret;
	return pfe_check_hif_pointers(pfe, HIF_NOCOPY);
}

int comcerto_pfe_hw_check_isolated(struct comcerto_pfe *pfe)
{
	static const unsigned int stopped[] = {
		EGPI1 + CORE_CTRL, EGPI2 + CORE_CTRL, EGPI3 + CORE_CTRL, HGPI + CORE_CTRL,
	};
	static const unsigned int mac[] = { GEM0, GEM1, GEM2 };
	int i, ret;

	dev_info(pfe->dev, "checking HIF_VERSION and HIF/GEM/GPI isolation\n");
	ret = pfe_check_reg(pfe, HIF_COPY, U32_MAX, 0x10);
	if (ret)
		return ret;

	ret = pfe_check_hif_controls(pfe, HIF_COPY);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(mac); i++) {
		ret = pfe_check_reg(pfe, mac[i], BIT(2) | BIT(3), 0);
		if (ret)
			return ret;
	}

	for (i = 0; i < ARRAY_SIZE(stopped); i++) {
		ret = pfe_check_reg(pfe, stopped[i], U32_MAX, 0);
		if (ret)
			return ret;
	}
	return comcerto_pfe_hw_check_nocopy(pfe);
}

static int pfe_check_stopped(struct comcerto_pfe *pfe)
{
	const unsigned int controls[] = {
		PFE_CLASS + CORE_CTRL, TMU + TMU_TX_CTRL, UTIL + CORE_CTRL,
	};
	int i, ret;

	ret = comcerto_pfe_hw_check_isolated(pfe);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(controls); i++) {
		ret = pfe_check_reg(pfe, controls[i], U32_MAX, 0);
		if (ret)
			return ret;
	}
	return 0;
}

int comcerto_pfe_hw_check_quiescent(struct comcerto_pfe *pfe)
{
	int ret;

	ret = pfe_check_stopped(pfe);
	if (ret)
		return ret;
	return pfe_check_hif_pointers(pfe, HIF_COPY);
}

int comcerto_pfe_hw_check_stopped(struct comcerto_pfe *pfe)
{
	int i, ret;

	ret = pfe_check_stopped(pfe);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(pfe_pools); i++) {
		ret = pfe_check_reg(pfe, pfe_pools[i].offset + CORE_CTRL, U32_MAX, 0);
		if (ret)
			return ret;
	}
	return 0;
}

static int pfe_configure_bmu(struct comcerto_pfe *pfe, const struct pfe_pool *pool)
{
	const struct pfe_reg config[] = {
		{ CORE_CTRL, 0 },
		{ BMU_UCAST_BASE, pool->base },
		{ BMU_UCAST_CONFIG, pool->count },
		{ BMU_BUF_SIZE, pool->shift },
		{ BMU_INT_ENABLE, 0 },
	};
	void __iomem *base = pfe->cbus + pool->offset;
	u32 ctrl;
	int ret;

	pfe_write_regs(base, config, ARRAY_SIZE(config));
	writel(CORE_RESET, base + CORE_CTRL);
	ret = readl_poll_timeout(base + CORE_CTRL, ctrl,
				 !(ctrl & CORE_RESET), 10, LOCAL_TIMEOUT_US);
	if (ret)
		return dev_err_probe(pfe->dev, ret, "BMU +%#x local reset timed out\n",
				     pool->offset);

	return pfe_check_reg(pfe, pool->offset + CORE_CTRL, U32_MAX, 0);
}

static int pfe_configure_class(struct comcerto_pfe *pfe)
{
	static const struct pfe_reg config[] = {
		{ 0x200, 1 },		/* PE/SYS clock ratio */
		{ 0x014, PFE_HEADER_SIZES },
		{ 0x244, BIT(LMEM_BUF_SHIFT) },
		{ 0x234, (PFE_CLASS_HASH_BITS << 16) | PFE_CLASS_ENTRY_BYTES },
		{ 0x25c, 0xd },		/* Hash mode and queue bus byte order */
		{ 0x23c, 0xb000 },	/* DSM profile without LRO */
		{ 0x238, PFE_CLASS_DDR },
		{ 0x060, 0x01000000 },	/* PE packet buffer pairs */
		{ 0x064, 0x03000200 },
		{ 0x020, 0x01800080 },
		{ 0x024, 0x03800280 },
		{ 0x114, PFE_BUS_CBUS + TMU + TMU_INQ },
		{ 0x204, 23 }, { 0x210, 23 },
		{ 0x20c, 24 }, { 0x214, 24 },
	};
	void __iomem *base = pfe->cbus + PFE_CLASS;
	int ret;

	writel(CORE_RESET, base + CORE_CTRL);
	writel(0, base + CORE_CTRL);
	pfe_write_regs(base, config, ARRAY_SIZE(config));

	ret = pfe_check_reg(pfe, PFE_CLASS + 0x238, U32_MAX, PFE_CLASS_DDR);
	if (ret)
		return ret;
	ret = pfe_check_reg(pfe, PFE_CLASS + 0x234, U32_MAX,
			    (PFE_CLASS_HASH_BITS << 16) | PFE_CLASS_ENTRY_BYTES);
	if (ret)
		return ret;
	ret = pfe_check_reg(pfe, PFE_CLASS + 0x114, U32_MAX, PFE_BUS_CBUS + TMU + TMU_INQ);
	if (!ret)
		dev_info(pfe->dev, "CLASS table, geometry and TMU ingress verified\n");
	return ret;
}

static int pfe_tmu_init_memory(struct comcerto_pfe *pfe, u32 command, u32 ready)
{
	void __iomem *ctrl = pfe->cbus + TMU + TMU_CTRL;
	u32 value;
	int ret;

	writel(command, ctrl);
	ret = readl_poll_timeout(ctrl, value, value != U32_MAX && (value & ready),
				 10, LOCAL_TIMEOUT_US);
	if (ret)
		return dev_err_probe(pfe->dev, ret, "TMU command %#x timed out (CTRL=%#x)\n",
				     command, value);
	dev_info(pfe->dev, "TMU command %#x completed (CTRL=%#x)\n", command, value);
	return 0;
}

static int pfe_configure_tmu(struct comcerto_pfe *pfe)
{
	static const struct pfe_reg config[] = {
		{ 0x014, 3 }, { 0x004, 750 },
		{ 0x0f0, PFE_BUS_CBUS + EGPI1 + GPI_INQ },
		{ 0x0f4, PFE_BUS_CBUS + EGPI2 + GPI_INQ },
		{ 0x0f8, PFE_BUS_CBUS + EGPI3 + GPI_INQ },
		{ 0x0fc, PFE_BUS_CBUS + HGPI + GPI_INQ },
		{ 0x134, PFE_BUS_CBUS + HIF_NOCOPY + 0x050 },
		{ 0x148, PFE_BUS_CBUS + UTIL + 0x010 },
		{ 0x100, PFE_BUS_CBUS + BMU2 + BMU_FREE },
		{ 0x114, 1 },		/* PE/SYS clock ratio */
		{ 0x0c0, PFE_TMU_LLM_DDR }, { 0x0c4, PFE_TMU_QUEUE_BYTES },
		{ 0x0b4, 5 }, { 0x144, BIT(PFE_DDR_BUF_SHIFT) },
	};
	void __iomem *base = pfe->cbus + TMU;
	unsigned int i, phy, queue;
	u32 limit;
	int ret;

	writel(TMU_SW_RESET, base + TMU_CTRL);
	pfe_write_regs(base, config, ARRAY_SIZE(config));
	for (i = 0; i < ARRAY_SIZE(tmu_sched_ctrl); i++)
		writel(0, base + tmu_sched_ctrl[i]);
	writel(0, base + TMU_CTRL);

	ret = pfe_tmu_init_memory(pfe, TMU_MEM_INIT, TMU_MEM_INIT_DONE);
	if (ret)
		goto stop;
	ret = pfe_tmu_init_memory(pfe, TMU_LMEM_INIT, TMU_LMEM_INIT_DONE);
	if (ret)
		goto stop;

	for (phy = 0; phy < PFE_TMU_COUNT; phy++) {
		for (queue = 0; queue < PFE_TMU_QUEUES; queue++) {
			limit = phy == 3 ? 127 : (queue ? 80 : 511);
			writel((phy << 8) | queue, base + TMU_TEQ_CTRL);
			writel(BIT(22), base + TMU_TEQ_QCFG);
			writel(limit << 18, base + TMU_TEQ_CFG2);
			writel(0, base + TMU_TEQ_CFG3);
		}
	}

	/* DSM routes the host control queue around tail drop. */
	writel(0x305, base + TMU_TEQ_CTRL);
	writel(0, base + TMU_TEQ_QCFG);
	writel(5, base + 0x030);

stop:
	writel(0, base + TMU_CTRL);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(tmu_sched_ctrl); i++) {
		ret = pfe_check_reg(pfe, TMU + tmu_sched_ctrl[i], GENMASK(9, 0), 0);
		if (ret)
			return ret;
	}
	ret = pfe_check_reg(pfe, TMU + 0x0c0, U32_MAX, PFE_TMU_LLM_DDR);
	if (ret)
		return ret;
	ret = pfe_check_reg(pfe, TMU + 0x0c4, U32_MAX, PFE_TMU_QUEUE_BYTES);
	if (ret)
		return ret;
	ret = pfe_check_reg(pfe, TMU + 0x0f0, U32_MAX, PFE_BUS_CBUS + EGPI1 + GPI_INQ);
	if (!ret)
		dev_info(pfe->dev, "TMU LLM geometry and PHY0 route verified\n");
	return ret;
}

static int pfe_configure_gpi(struct comcerto_pfe *pfe, unsigned int offset,
			     u32 aseq)
{
	const struct pfe_reg config[] = {
		{ 0x014, PFE_BUS_CBUS + BMU1 + BMU_ALLOC },
		{ 0x018, PFE_BUS_CBUS + BMU1 + BMU_FREE },
		{ 0x01c, PFE_BUS_CBUS + BMU2 + BMU_ALLOC },
		{ 0x020, PFE_BUS_CBUS + BMU2 + BMU_FREE },
		{ 0x024, PFE_BUS_CBUS + PFE_CLASS + CLASS_INQ },
		{ 0x034, DDR_HEADER_BYTES }, { 0x038, LMEM_HEADER_BYTES },
		{ 0x060, 0 }, { 0x064, 0 },
		{ 0x00c, PFE_HEADER_SIZES },
		{ 0x010, BIT(PFE_DDR_BUF_SHIFT + 16) | BIT(LMEM_BUF_SHIFT) },
		{ 0x008, 0x00400003 },	/* LMEM retries and eligible pools */
		{ 0x04c, 0xbc }, { 0x050, aseq },
		{ 0x068, 1 },		/* RX checksum configuration */
	};
	void __iomem *base = pfe->cbus + offset;

	writel(CORE_RESET, base + CORE_CTRL);
	writel(0, base + CORE_CTRL);
	pfe_write_regs(base, config, ARRAY_SIZE(config));
	return pfe_check_reg(pfe, offset + 0x024, U32_MAX,
			     PFE_BUS_CBUS + PFE_CLASS + CLASS_INQ);
}

int comcerto_pfe_hw_configure(struct comcerto_pfe *pfe)
{
	static const unsigned int gpi[] = { EGPI1, EGPI2, EGPI3, HGPI };
	int i, ret;

	dev_info(pfe->dev, "initializing CLASS table and TMU LLM DDR\n");
	memset_io(pfe->class_table, 0, PFE_CLASS_BYTES);
	memset_io(pfe->tmu_llm, 0, PFE_TMU_LLM_BYTES);
	wmb();

	for (i = 0; i < ARRAY_SIZE(pfe_pools); i++) {
		ret = pfe_configure_bmu(pfe, &pfe_pools[i]);
		if (ret)
			return ret;
	}

	ret = pfe_configure_class(pfe);
	if (ret)
		return ret;
	ret = pfe_configure_tmu(pfe);
	if (ret)
		return ret;

	/* SYS reset supplied the UTIL reset. DSM only sets the ratio here. */
	writel(1, pfe->cbus + UTIL + 0x200);
	ret = pfe_check_reg(pfe, UTIL + 0x200, U32_MAX, 1);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(gpi); i++) {
		ret = pfe_configure_gpi(pfe, gpi[i], i ? 0x40 : 0x50);
		if (ret)
			return ret;
	}
	dev_info(pfe->dev, "UTIL ratio and EGPI1/2/3 and HGPI CLASS routes verified\n");
	return 0;
}

int comcerto_pfe_hw_check_pools(struct comcerto_pfe *pfe)
{
	const struct pfe_pool *pool;
	void __iomem *base;
	u32 remaining, count, curr_count;
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(pfe_pools); i++) {
		pool = &pfe_pools[i];
		base = pfe->cbus + pool->offset;
		ret = pfe_check_reg(pfe, pool->offset + BMU_UCAST_BASE, U32_MAX, pool->base);
		if (ret)
			return ret;
		ret = pfe_check_reg(pfe, pool->offset + BMU_UCAST_CONFIG, U32_MAX,
				     pool->count);
		if (ret)
			return ret;
		ret = pfe_check_reg(pfe, pool->offset + BMU_BUF_SIZE, U32_MAX, pool->shift);
		if (ret)
			return ret;
		ret = pfe_check_reg(pfe, pool->offset + BMU_INT_ENABLE, U32_MAX, 0);
		if (ret)
			return ret;

		/* Observe the full pool in the enabled state, with no consumers. */
		writel(CORE_ENABLE, base + CORE_CTRL);
		ret = pfe_check_reg(pfe, pool->offset + CORE_CTRL, U32_MAX, CORE_ENABLE);
		if (!ret) {
			ret = readl_poll_timeout(base + BMU_REM_BUF_CNT, remaining,
						 remaining == pool->count, 10, LOCAL_TIMEOUT_US);
			count = readl(base + BMU_BUF_CNT);
			curr_count = readl(base + BMU_CURR_BUF_CNT);
			dev_info(pfe->dev, "BMU%d pool base=%08x cfg=%u shift=%u remaining=%u buf_cnt=%u current=%u\n",
				 i + 1, pool->base, pool->count, pool->shift, remaining,
				 count, curr_count);
		}
		writel(0, base + CORE_CTRL);
		if (pfe_check_reg(pfe, pool->offset + CORE_CTRL, U32_MAX, 0))
			return -EIO;
		if (ret)
			return dev_err_probe(pfe->dev, ret, "BMU%d full pool not observed\n", i + 1);
	}

	return 0;
}

#ifdef CONFIG_COMCERTO_PFE_B4_5A
static const struct pfe_reg pe_controls[] = {
	{ UTIL + CORE_CTRL, CORE_ENABLE },
	{ TMU + TMU_TX_CTRL, GENMASK(PFE_TMU_COUNT - 1, 0) },
	{ PFE_CLASS + CORE_CTRL, CORE_ENABLE },
};

static int pfe_set_engine(struct comcerto_pfe *pfe, unsigned int reg, u32 enable)
{
	writel(enable, pfe->cbus + reg);

	return pfe_check_reg(pfe, reg, U32_MAX, enable);
}

int comcerto_pfe_hw_enable_pe(struct comcerto_pfe *pfe)
{
	const struct pfe_pool *pool;
	u32 remaining;
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(pfe_pools); i++) {
		pool = &pfe_pools[i];
		ret = pfe_set_engine(pfe, pool->offset + CORE_CTRL, CORE_ENABLE);
		if (ret)
			return ret;
		ret = readl_poll_timeout(pfe->cbus + pool->offset + BMU_REM_BUF_CNT,
					 remaining, remaining == pool->count, 10, LOCAL_TIMEOUT_US);
		if (ret)
			return dev_err_probe(pfe->dev, ret, "BMU%d pool enable timed out\n", i + 1);
	}

	ret = comcerto_pfe_hw_observe_pools(pfe, true);
	if (ret)
		return ret;

	/* All firmware and descriptor stores precede the execution controls. */
	wmb();
	for (i = 0; i < ARRAY_SIZE(pe_controls); i++) {
		ret = pfe_set_engine(pfe, pe_controls[i].offset, pe_controls[i].value);
		if (ret)
			return ret;
	}

	dev_info(pfe->dev, "B4.5a BMU1/2=1 UTIL=1 TMU=0xf CLASS=1 read back\n");
	return 0;
}

int comcerto_pfe_hw_check_pe(struct comcerto_pfe *pfe, bool running)
{
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(pe_controls); i++) {
		ret = pfe_check_reg(pfe, pe_controls[i].offset, U32_MAX,
				    running ? pe_controls[i].value : 0);
		if (ret)
			return ret;
	}
	for (i = 0; i < ARRAY_SIZE(tmu_sched_ctrl); i++) {
		ret = pfe_check_reg(pfe, TMU + tmu_sched_ctrl[i], GENMASK(9, 0), 0);
		if (ret)
			return ret;
	}
	return 0;
}

int comcerto_pfe_hw_disable_pe(struct comcerto_pfe *pfe)
{
	int i, ret;

	for (i = ARRAY_SIZE(pe_controls) - 1; i >= 0; i--) {
		ret = pfe_set_engine(pfe, pe_controls[i].offset, 0);
		if (ret)
			return ret;
	}
	return 0;
}

int comcerto_pfe_hw_disable_bmu(struct comcerto_pfe *pfe)
{
	int i, ret;

	for (i = ARRAY_SIZE(pfe_pools) - 1; i >= 0; i--) {
		ret = pfe_set_engine(pfe, pfe_pools[i].offset + CORE_CTRL, 0);
		if (ret)
			return ret;
	}
	return 0;
}

int comcerto_pfe_hw_observe_pools(struct comcerto_pfe *pfe, bool expect_full)
{
	const struct pfe_pool *pool;
	void __iomem *base;
	u32 remaining, count, current_count, ctrl;
	unsigned int i;
	int ret = 0;

	for (i = 0; i < ARRAY_SIZE(pfe_pools); i++) {
		pool = &pfe_pools[i];
		base = pfe->cbus + pool->offset;
		ctrl = readl(base + CORE_CTRL);
		remaining = readl(base + BMU_REM_BUF_CNT);
		count = readl(base + BMU_BUF_CNT);
		current_count = readl(base + BMU_CURR_BUF_CNT);
		dev_info(pfe->dev, "B4.5a BMU%d ctrl=%#x remaining=%u buf_cnt=%u current=%u\n",
			 i + 1, ctrl, remaining, count, current_count);
		if (expect_full && (ctrl != CORE_ENABLE || remaining != pool->count ||
				    count || current_count))
			ret = dev_err_probe(pfe->dev, -EIO, "BMU%d full idle pool not observed\n",
					    i + 1);
	}
	return ret;
}
#endif

#ifdef CONFIG_COMCERTO_PFE_HIF_ACTIVE
static bool pfe_pool_full(void __iomem *base, unsigned int count)
{
	return readl(base + BMU_REM_BUF_CNT) == count && !readl(base + BMU_BUF_CNT) &&
	       !readl(base + BMU_CURR_BUF_CNT);
}

bool comcerto_pfe_hw_pools_full(struct comcerto_pfe *pfe)
{
	return pfe_pool_full(pfe->cbus + BMU1, pfe_pools[0].count) &&
	       pfe_pool_full(pfe->cbus + BMU2, pfe_pools[1].count);
}

int comcerto_pfe_hw_wait_pools(struct comcerto_pfe *pfe)
{
	bool full;
	int ret;

	ret = read_poll_timeout(pfe_pool_full, full, full, 1000, 100000, false,
				pfe->cbus + BMU1, pfe_pools[0].count);
	if (!ret)
		ret = read_poll_timeout(pfe_pool_full, full, full, 1000, 100000, false,
					pfe->cbus + BMU2, pfe_pools[1].count);
	if (ret)
		comcerto_pfe_hw_observe_pools(pfe, false);
	return ret ?: comcerto_pfe_hw_observe_pools(pfe, true);
}

int comcerto_pfe_hw_copy_schedulers(struct comcerto_pfe *pfe, bool enable)
{
	u32 mask = GENMASK(9, 0);
	unsigned int i;
	int ret, error = 0;

	/* PHY0 feeds EGPI1 and PHY3 feeds HGPI. Keep PHY1 and PHY2 closed. */
	if (enable) {
		ret = pfe_check_reg(pfe, TMU + 0x0f0, U32_MAX, PFE_BUS_CBUS + EGPI1 + GPI_INQ);
		ret = ret ?: pfe_check_reg(pfe, TMU + 0x0fc, U32_MAX,
					  PFE_BUS_CBUS + HGPI + GPI_INQ);
		if (ret)
			return ret;
	}
	for (i = 0; i < ARRAY_SIZE(tmu_sched_ctrl); i++) {
		u32 value = enable && (i == 0 || i == 3) ? mask : 0;
		unsigned int reg = TMU + tmu_sched_ctrl[i];

		writel(value, pfe->cbus + reg);
		ret = pfe_check_reg(pfe, reg, mask, value);
		if (ret)
			error = ret;
	}
	return error;
}

int comcerto_pfe_hw_copy_gpi(struct comcerto_pfe *pfe, bool host, bool enable)
{
	unsigned int reg = (host ? HGPI : EGPI1) + CORE_CTRL;

	return pfe_set_engine(pfe, reg, enable ? CORE_ENABLE : 0);
}
#endif
