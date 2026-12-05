// SPDX-License-Identifier: GPL-2.0-only

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/if_ether.h>
#include <linux/if_vlan.h>
#include <linux/unaligned.h>
#include <linux/skbuff.h>
#include <linux/slab.h>

#ifdef CONFIG_COMCERTO_DS414J_SMP6
#include <linux/dma-map-ops.h>
#include <linux/mm.h>

#include <asm/cp15.h>
#include <asm/pgtable.h>
#endif

#include "pfe.h"

#define HIF_COPY		0x280000
#define HIF_TX_CTRL		0x04
#define HIF_TX_CURR_BD		0x08
#define HIF_TX_BDP		0x10
#define HIF_TX_STATUS		0x14
#define HIF_RX_CTRL		0x20
#define HIF_RX_BDP		0x24
#define HIF_RX_STATUS		0x30
#define HIF_INT_SRC		0x34
#define HIF_INT_ENABLE		0x38
#define HIF_POLL_CTRL		0x3c
#define HIF_RX_CURR_BD		0x40
#define HIF_TX_DMA_STATUS	0x48
#define HIF_RX_DMA_STATUS	0x4c
#define HIF_DMA_ENABLE		BIT(0)
#define HIF_START		BIT(2)
#define HIF_POLL_CYCLES		0x04000400

#define PFE_HIF_BUFFER_BYTES	SZ_2K
#define PFE_HIF_BD_ALIGN		16
#define PFE_HIF_BD_IRQ		(IS_ENABLED(CONFIG_COMCERTO_PFE_B4_6C) ? BIT(17) : 0)
#define PFE_HIF_BD_RX		BIT(20)
#define PFE_HIF_BD_OWN		BIT(31)
#define PFE_HIF_BD_LEN		GENMASK(15, 0)

struct pfe_hif_desc {
	__le32 ctrl;
	__le32 status;
	__le32 data;
	__le32 next;
};

/* The Barebox wire prefix occupies the first six bytes of a Copy buffer. */
struct pfe_hif_header {
	u8 port;
	u8 reserved[5];
};

#define PFE_HIF_RING_BYTES	(PFE_HIF_RING_COUNT * sizeof(struct pfe_hif_desc))
#define PFE_HIF_BANK_BYTES	(PFE_HIF_RING_COUNT * PFE_HIF_BUFFER_BYTES)

static_assert(sizeof(struct pfe_hif_desc) == PFE_HIF_BD_ALIGN);
static_assert(offsetof(struct pfe_hif_desc, next) == 12);
static_assert(sizeof(struct pfe_hif_header) == PFE_HIF_HEADER_BYTES);
static_assert(PFE_HIF_BUFFER_BYTES - sizeof(struct pfe_hif_header) >= 1518);
static_assert(PFE_HIF_BUFFER_BYTES <= PFE_HIF_BD_LEN);

struct pfe_hif_ring {
	struct pfe_hif_desc *desc;
	dma_addr_t desc_dma;
	void *buffers;
	dma_addr_t buffers_dma;
};

struct pfe_hif {
	struct pfe_hif_ring rx;
	struct pfe_hif_ring tx;
	bool published;
	bool dma_attempted;
	unsigned int rx_slots;
	unsigned int rx_next;
	unsigned int tx_head;
	unsigned int tx_tail;
	unsigned int tx_pending;
	unsigned int tx_bytes[PFE_HIF_RING_COUNT];
};

static bool pfe_hif_dma_valid(dma_addr_t addr, size_t bytes, size_t align)
{
	u64 start = addr;
	u64 end = start + bytes - 1;

	/* DS414j has identity DDR bus addresses and two contiguous no-map ranges. */
	return start && IS_ALIGNED(start, align) && end >= start &&
	       end <= DMA_BIT_MASK(32) &&
	       (end < PFE_MSP_DDR || start >= PFE_CLASS_DDR + PFE_CLASS_BYTES);
}

static int pfe_hif_ring_alloc(struct device *dev, struct pfe_hif_ring *ring)
{
	ring->desc = dma_alloc_coherent(dev, PFE_HIF_RING_BYTES, &ring->desc_dma,
					GFP_KERNEL);
	if (!ring->desc)
		return -ENOMEM;
	ring->buffers = dma_alloc_coherent(dev, PFE_HIF_BANK_BYTES, &ring->buffers_dma,
					   GFP_KERNEL);
	if (!ring->buffers)
		return -ENOMEM;

	if (!pfe_hif_dma_valid(ring->desc_dma, PFE_HIF_RING_BYTES, PFE_HIF_BD_ALIGN) ||
	    !pfe_hif_dma_valid(ring->buffers_dma, PFE_HIF_BANK_BYTES, PFE_HIF_BUFFER_BYTES))
		return dev_err_probe(dev, -ERANGE,
				     "Copy HIF invalid DMA spans: ring %pad, buffers %pad\n",
				     &ring->desc_dma, &ring->buffers_dma);

	memset(ring->buffers, 0, PFE_HIF_BANK_BYTES);
	return 0;
}

#ifdef CONFIG_COMCERTO_DS414J_SMP6
struct pfe_hif_mapping {
	unsigned long start;
	dma_addr_t dma;
	u32 prrr;
	u32 nmrr;
	pteval_t attrs;
	unsigned int pages;
};

static bool pfe_hif_pte_nc(pteval_t hw, u32 prrr, u32 nmrr)
{
	/* With SCTLR.TRE set, TEX[0]:C:B indexes PRRR and both NMRR fields. */
	unsigned int index = ((hw & PTE_EXT_TEX(1)) ? 4 : 0) |
			     ((hw & PTE_CACHEABLE) ? 2 : 0) |
			     ((hw & PTE_BUFFERABLE) ? 1 : 0);
	unsigned int shift = 2 * index;

	return (hw & PTE_TYPE_SMALL) && ((prrr >> shift) & 3) == 2 &&
	       !((nmrr >> shift) & 0x00030003);
}

static int pfe_hif_check_pte(pte_t *pte, unsigned long addr, void *data)
{
	struct pfe_hif_mapping *mapping = data;
	pte_t sw = ptep_get(pte);
	pteval_t hw = READ_ONCE(*(pteval_t *)(pte + PTE_HWTABLE_PTRS));
	pteval_t attrs = hw & (PTE_EXT_TEX(7) | PTE_CACHEABLE |
			       PTE_BUFFERABLE | PTE_EXT_SHARED);
	dma_addr_t expected = mapping->dma + (addr - mapping->start);

	/* The DS414j DDR bus address is the physical address. */
	if (!pte_present(sw) || (hw & PAGE_MASK) != expected ||
	    !pfe_hif_pte_nc(hw, mapping->prrr, mapping->nmrr) ||
	    (mapping->pages && attrs != mapping->attrs))
		return -EINVAL;
	mapping->attrs = attrs;
	mapping->pages++;
	return 0;
}

static int pfe_hif_check_mapping(struct device *dev, const char *name,
				 const void *cpu, dma_addr_t dma, size_t bytes,
				 u32 prrr, u32 nmrr)
{
	struct pfe_hif_mapping mapping = {
		.start = (unsigned long)cpu,
		.dma = dma,
		.prrr = prrr,
		.nmrr = nmrr,
	};
	unsigned long size = PAGE_ALIGN(bytes);
	int ret;

	if (!IS_ALIGNED(mapping.start, PAGE_SIZE) || !IS_ALIGNED(dma, PAGE_SIZE))
		return dev_err_probe(dev, -EINVAL, "SMP6 DMA %s unaligned mapping\n",
				     name);

	/* The private allocations remain live and unpublished throughout the walk. */
	ret = apply_to_existing_page_range(&init_mm, mapping.start, size,
					   pfe_hif_check_pte, &mapping);
	if (ret || mapping.pages != size / PAGE_SIZE)
		return dev_err_probe(dev, -EINVAL,
				     "SMP6 DMA %s mapping rejected after %u/%lu pages\n",
				     name, mapping.pages, size / PAGE_SIZE);

	dev_info(dev, "SMP6 DMA %s NC pages=%u bytes=%zu attrs=%03x DMA=%pad\n",
		 name, mapping.pages, bytes, mapping.attrs, &dma);
	return 0;
}

static int pfe_hif_check_mappings(struct device *dev, const struct pfe_hif *hif)
{
	u32 sctlr, prrr, nmrr;
	int ret;

	/* The two cores use the same ARMv7 short-descriptor setup. */
	get_cpu();
	sctlr = get_cr();
	asm volatile("mrc p15, 0, %0, c10, c2, 0" : "=r" (prrr));
	asm volatile("mrc p15, 0, %0, c10, c2, 1" : "=r" (nmrr));
	put_cpu();

	if (dev_is_dma_coherent(dev) || !(sctlr & CR_TRE))
		return dev_err_probe(dev, -EINVAL,
				     "SMP6 DMA needs noncoherent device and SCTLR.TRE (SCTLR=%08x)\n",
				     sctlr);
	dev_info(dev, "SMP6 DMA noncoherent device SCTLR=%08x PRRR=%08x NMRR=%08x\n",
		 sctlr, prrr, nmrr);

	ret = pfe_hif_check_mapping(dev, "RX-ring", hif->rx.desc, hif->rx.desc_dma,
				    PFE_HIF_RING_BYTES, prrr, nmrr);
	if (!ret)
		ret = pfe_hif_check_mapping(dev, "RX-bank", hif->rx.buffers,
					    hif->rx.buffers_dma, PFE_HIF_BANK_BYTES, prrr, nmrr);
	if (!ret)
		ret = pfe_hif_check_mapping(dev, "TX-ring", hif->tx.desc, hif->tx.desc_dma,
					    PFE_HIF_RING_BYTES, prrr, nmrr);
	if (!ret)
		ret = pfe_hif_check_mapping(dev, "TX-bank", hif->tx.buffers,
					    hif->tx.buffers_dma, PFE_HIF_BANK_BYTES, prrr, nmrr);
	if (!ret)
		dev_info(dev, "SMP6 DMA PASS: four Copy allocations NC before BDP\n");
	return ret;
}
#endif

static void pfe_hif_ring_free(struct device *dev, struct pfe_hif_ring *ring)
{
	if (ring->buffers)
		dma_free_coherent(dev, PFE_HIF_BANK_BYTES, ring->buffers, ring->buffers_dma);
	if (ring->desc)
		dma_free_coherent(dev, PFE_HIF_RING_BYTES, ring->desc, ring->desc_dma);
}

static dma_addr_t pfe_hif_next(const struct pfe_hif_ring *ring, unsigned int i)
{
	return ring->desc_dma +
	       ((i + 1) % PFE_HIF_RING_COUNT) * sizeof(*ring->desc);
}

static void pfe_hif_ring_init(struct pfe_hif_ring *ring, u32 ctrl)
{
	struct pfe_hif_desc *desc;
	unsigned int i;

	for (i = 0; i < PFE_HIF_RING_COUNT; i++) {
		desc = &ring->desc[i];
		desc->ctrl = cpu_to_le32(ctrl);
		desc->status = 0;
		desc->data = cpu_to_le32(ring->buffers_dma + i * PFE_HIF_BUFFER_BYTES);
		desc->next = cpu_to_le32(pfe_hif_next(ring, i));
	}
}

static int pfe_hif_ring_verify(struct device *dev, const struct pfe_hif_ring *ring,
			       const char *name, u32 expected_ctrl)
{
	const struct pfe_hif_desc *desc;
	u32 ctrl, status, data, next;
	unsigned int i;

	for (i = 0; i < PFE_HIF_RING_COUNT; i++) {
		desc = &ring->desc[i];
		ctrl = le32_to_cpu(READ_ONCE(desc->ctrl));
		status = le32_to_cpu(READ_ONCE(desc->status));
		data = le32_to_cpu(READ_ONCE(desc->data));
		next = le32_to_cpu(READ_ONCE(desc->next));
		if (ctrl != expected_ctrl || (ctrl & PFE_HIF_BD_OWN) || status ||
		    data != ring->buffers_dma + i * PFE_HIF_BUFFER_BYTES ||
		    next != pfe_hif_next(ring, i))
			return dev_err_probe(dev, -EIO,
					     "Copy HIF %s BD %u: CTRL=%08x STATUS=%08x DATA=%08x NEXT=%08x\n",
					     name, i, ctrl, status, data, next);
	}
	return 0;
}

static int pfe_hif_check_bases(struct comcerto_pfe *pfe, u32 rx, u32 tx)
{
	void __iomem *base = pfe->cbus + HIF_COPY;
	u32 rx_bdp, rx_cur, tx_bdp, tx_cur;

	rx_bdp = readl(base + HIF_RX_BDP);
	rx_cur = readl(base + HIF_RX_CURR_BD);
	tx_bdp = readl(base + HIF_TX_BDP);
	tx_cur = readl(base + HIF_TX_CURR_BD);
	dev_info(pfe->dev, "Copy HIF RX BDP=%08x CURR_BD=%08x, TX BDP=%08x CURR_BD=%08x\n",
		 rx_bdp, rx_cur, tx_bdp, tx_cur);
	if (rx_bdp != rx || rx_cur != rx || tx_bdp != tx || tx_cur != tx)
		return dev_err_probe(pfe->dev, -EIO,
				     "Copy HIF descriptor pointers expected RX=%08x TX=%08x\n",
				     rx, tx);
	return 0;
}

static int pfe_hif_verify_rings(struct comcerto_pfe *pfe)
{
	struct pfe_hif *hif = pfe->hif;
	int ret;

	if (!hif || !hif->published)
		return -EINVAL;

	ret = pfe_hif_check_bases(pfe, hif->rx.desc_dma, hif->tx.desc_dma);
	if (ret)
		return ret;

	dma_rmb();
	ret = pfe_hif_ring_verify(pfe->dev, &hif->rx, "RX",
				  PFE_HIF_BD_RX | PFE_HIF_BUFFER_BYTES);
	if (ret)
		return ret;
	return pfe_hif_ring_verify(pfe->dev, &hif->tx, "TX", 0);
}

int comcerto_pfe_hif_verify_idle(struct comcerto_pfe *pfe)
{
	int ret;

	ret = comcerto_pfe_hw_check_isolated(pfe);
	if (ret)
		return ret;
	return pfe_hif_verify_rings(pfe);
}

static int pfe_hif_verify_prepared(struct comcerto_pfe *pfe)
{
	int ret;

	ret = comcerto_pfe_hw_check_stopped(pfe);
	if (ret)
		return ret;
	return pfe_hif_verify_rings(pfe);
}

int comcerto_pfe_hif_prepare(struct comcerto_pfe *pfe)
{
	void __iomem *base = pfe->cbus + HIF_COPY;
	struct device *dev = pfe->dev;
	const u32 rx_ctrl = PFE_HIF_BD_RX | PFE_HIF_BUFFER_BYTES;
	struct pfe_hif *hif;
	int ret;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return dev_err_probe(dev, ret, "Copy HIF requires 32-bit DMA addresses\n");

	hif = devm_kzalloc(dev, sizeof(*hif), GFP_KERNEL);
	if (!hif)
		return -ENOMEM;
	pfe->hif = hif;
	ret = pfe_hif_ring_alloc(dev, &hif->rx);
	if (ret)
		return ret;
	ret = pfe_hif_ring_alloc(dev, &hif->tx);
	if (ret)
		return ret;

#ifdef CONFIG_COMCERTO_DS414J_SMP6
	ret = pfe_hif_check_mappings(dev, hif);
	if (ret)
		return ret;
#endif

	pfe_hif_ring_init(&hif->rx, rx_ctrl);
	pfe_hif_ring_init(&hif->tx, 0);
	ret = pfe_hif_ring_verify(dev, &hif->rx, "RX", rx_ctrl);
	if (ret)
		return ret;
	ret = pfe_hif_ring_verify(dev, &hif->tx, "TX", 0);
	if (ret)
		return ret;
	ret = comcerto_pfe_hw_check_stopped(pfe);
	if (ret)
		return ret;
	ret = pfe_hif_check_bases(pfe, 0, 0);
	if (ret)
		return ret;

	dev_info(dev, "Copy HIF DMA32, %u BDs/direction, %u bytes/buffer, OWN=0\n",
		 PFE_HIF_RING_COUNT, PFE_HIF_BUFFER_BYTES);
	dev_info(dev, "Copy HIF DMA RX ring=%pad buffers=%pad, TX ring=%pad buffers=%pad\n",
		 &hif->rx.desc_dma, &hif->rx.buffers_dma, &hif->tx.desc_dma, &hif->tx.buffers_dma);
	/* Order descriptor and buffer stores before exposing the DMA addresses. */
	dma_wmb();
	hif->published = true;
	writel(lower_32_bits(hif->rx.desc_dma), base + HIF_RX_BDP);
	writel(lower_32_bits(hif->tx.desc_dma), base + HIF_TX_BDP);

	ret = pfe_hif_verify_prepared(pfe);
	if (ret)
		return ret;
	msleep(20);
	return pfe_hif_verify_prepared(pfe);
}

int comcerto_pfe_hif_detach(struct comcerto_pfe *pfe)
{
	void __iomem *base = pfe->cbus + HIF_COPY;
	struct pfe_hif *hif = pfe->hif;
	int ret;

	if (!hif || !hif->published)
		return 0;
	if (hif->dma_attempted)
		return -EBUSY;

	/* These channels were never enabled. Active DMA needs a drain first. */
	if (readl(base + HIF_RX_CTRL) || readl(base + HIF_TX_CTRL) ||
	    readl(base + HIF_INT_ENABLE))
		return -EBUSY;
	writel(0, base + HIF_RX_BDP);
	writel(0, base + HIF_TX_BDP);
	ret = pfe_hif_check_bases(pfe, 0, 0);
	if (!ret)
		hif->published = false;
	return ret;
}

void comcerto_pfe_hif_release(struct comcerto_pfe *pfe)
{
	struct pfe_hif *hif = pfe->hif;

	if (!hif)
		return;
	if (comcerto_pfe_hif_detach(pfe)) {
		dev_crit(pfe->dev, "Copy HIF detach unconfirmed, retaining DMA allocations until reset\n");
		return;
	}

	pfe_hif_ring_free(pfe->dev, &hif->tx);
	pfe_hif_ring_free(pfe->dev, &hif->rx);
	pfe->hif = NULL;
}


#ifdef CONFIG_COMCERTO_PFE_HIF_ACTIVE
static int pfe_hif_set_channel(struct comcerto_pfe *pfe, unsigned int reg, bool enable)
{
	void __iomem *ctrl = pfe->cbus + HIF_COPY + reg;
	u32 value = enable ? HIF_DMA_ENABLE : 0;

	writel(value | (enable ? HIF_START : 0), ctrl);
	if ((readl(ctrl) & ~HIF_START) != value)
		return dev_err_probe(pfe->dev, -EIO, "Copy HIF CTRL +%#x readback failed\n", reg);
	return 0;
}

int comcerto_pfe_hif_arm_rx(struct comcerto_pfe *pfe, unsigned int count)
{
	struct pfe_hif *hif = pfe->hif;
	void __iomem *base = pfe->cbus + HIF_COPY;
	u32 ctrl = PFE_HIF_BD_OWN | PFE_HIF_BD_RX | PFE_HIF_BD_LAST_FRAME |
		   PFE_HIF_BD_IRQ | PFE_HIF_BUFFER_BYTES;
	unsigned int i;
	int ret;

	if (!count || count > PFE_HIF_RING_COUNT)
		return -EINVAL;
	if (hif->dma_attempted)
		return -EBUSY;
	ret = comcerto_pfe_hif_verify_idle(pfe);
	if (ret)
		return ret;

	writel(HIF_POLL_CYCLES, base + HIF_POLL_CTRL);
	if (readl(base + HIF_POLL_CTRL) != HIF_POLL_CYCLES)
		return -EIO;

	hif->rx_slots = count;
	hif->dma_attempted = true;
	if (IS_ENABLED(CONFIG_COMCERTO_PFE_B4_5B_1)) {
		memset(hif->rx.buffers, PFE_HIF_RX_SENTINEL, count * PFE_HIF_BUFFER_BYTES);
		dev_info(pfe->dev, "B4.5b.1 RX sentinel=%02x in %u buffers of %u bytes\n",
			 PFE_HIF_RX_SENTINEL, count, PFE_HIF_BUFFER_BYTES);
	}
	dma_wmb();
	for (i = 0; i < count; i++)
		WRITE_ONCE(hif->rx.desc[i].ctrl, cpu_to_le32(ctrl));
	dma_wmb();
	dev_info(pfe->dev, "Copy HIF RX offered %u BDs CTRL=%08x\n", count, ctrl);
	return pfe_hif_set_channel(pfe, HIF_RX_CTRL, true);
}

int comcerto_pfe_hif_stop_tx(struct comcerto_pfe *pfe)
{
	return pfe_hif_set_channel(pfe, HIF_TX_CTRL, false);
}

int comcerto_pfe_hif_stop_rx(struct comcerto_pfe *pfe)
{
	return pfe_hif_set_channel(pfe, HIF_RX_CTRL, false);
}

/* Callers serialize each ring and hold received data until recycle. */
#ifdef CONFIG_COMCERTO_PFE_B4_7C
bool comcerto_pfe_hif_ether_len_valid(const void *data, size_t len)
{
	if (len < ETH_HLEN || len > VLAN_ETH_FRAME_LEN)
		return false;
	if (len <= ETH_FRAME_LEN)
		return true;

	/* The extra four bytes are only available for a single 802.1Q tag. */
	return get_unaligned_be16((const u8 *)data + 2 * ETH_ALEN) == ETH_P_8021Q &&
	       !eth_type_vlan(get_unaligned((const __be16 *)((const u8 *)data +
							     2 * ETH_ALEN + VLAN_HLEN)));
}
#endif

static void *pfe_hif_tx_buffer(struct pfe_hif *hif, size_t len)
{
	struct pfe_hif_desc *desc = &hif->tx.desc[hif->tx_head];

	if (!hif->dma_attempted || len < ETH_HLEN ||
	    len > (IS_ENABLED(CONFIG_COMCERTO_PFE_B4_7C) ? VLAN_ETH_FRAME_LEN : ETH_FRAME_LEN))
		return ERR_PTR(-EINVAL);
	if (hif->tx_pending == PFE_HIF_RING_COUNT)
		return ERR_PTR(-EBUSY);
	if (le32_to_cpu(READ_ONCE(desc->ctrl)) & PFE_HIF_BD_OWN)
		return ERR_PTR(-EIO);

	return hif->tx.buffers + hif->tx_head * PFE_HIF_BUFFER_BYTES;
}

static int pfe_hif_tx_publish(struct comcerto_pfe *pfe, struct pfe_hif_header *header,
			      u8 port, size_t len)
{
	struct pfe_hif *hif = pfe->hif;
	struct pfe_hif_desc *desc = &hif->tx.desc[hif->tx_head];
	unsigned int wire_len = max_t(size_t, len, ETH_ZLEN);
	u32 ctrl = PFE_HIF_BD_OWN | PFE_HIF_BD_LAST_FRAME | PFE_HIF_BD_IRQ |
		   (wire_len + sizeof(*header));

	*header = (struct pfe_hif_header){ .port = port };
	memset((u8 *)(header + 1) + len, 0, wire_len - len);
	if (IS_ENABLED(CONFIG_COMCERTO_PFE_B4_5B_1))
		print_hex_dump(KERN_INFO, "B4.5b.1 TX HIF: ", DUMP_PREFIX_OFFSET,
			       16, 1, header, sizeof(*header) + wire_len, false);

	hif->tx_bytes[hif->tx_head] = len;
	WRITE_ONCE(desc->status, 0);
	dma_wmb();
	WRITE_ONCE(desc->ctrl, cpu_to_le32(ctrl));
	dma_wmb();
	if (IS_ENABLED(CONFIG_COMCERTO_PFE_B4_5B))
		dev_info(pfe->dev, "B4.5b TX submitted BD=%u CTRL=%08x port=%u frame=%u\n",
			 hif->tx_head, ctrl, port, wire_len);
	hif->tx_head = (hif->tx_head + 1) % PFE_HIF_RING_COUNT;
	hif->tx_pending++;
	return pfe_hif_set_channel(pfe, HIF_TX_CTRL, true);
}

int comcerto_pfe_hif_tx_submit(struct comcerto_pfe *pfe, u8 port,
			      const void *data, size_t len)
{
	struct pfe_hif_header *header = pfe_hif_tx_buffer(pfe->hif, len);

	if (IS_ERR(header))
		return PTR_ERR(header);
	if (port > 2)
		return -EINVAL;
	memcpy(header + 1, data, len);
	return pfe_hif_tx_publish(pfe, header, port, len);
}

#ifdef CONFIG_COMCERTO_PFE_B4_6B
int comcerto_pfe_hif_tx_skb(struct comcerto_pfe *pfe, const struct sk_buff *skb)
{
	struct pfe_hif_header *header = pfe_hif_tx_buffer(pfe->hif, skb->len);

	if (IS_ERR(header))
		return PTR_ERR(header);
	if (skb_copy_bits(skb, 0, header + 1, skb->len))
		return -EINVAL;
	if (IS_ENABLED(CONFIG_COMCERTO_PFE_B4_7C) &&
	    !comcerto_pfe_hif_ether_len_valid(header + 1, skb->len))
		return -EINVAL;
	return pfe_hif_tx_publish(pfe, header, 0, skb->len);
}
#endif

unsigned int comcerto_pfe_hif_tx_pending(struct comcerto_pfe *pfe)
{
	return pfe->hif->tx_pending;
}

int comcerto_pfe_hif_tx_complete(struct comcerto_pfe *pfe, unsigned int *bytes)
{
	struct pfe_hif *hif = pfe->hif;
	struct pfe_hif_desc *desc = &hif->tx.desc[hif->tx_tail];
	u32 ctrl, status;

	if (!hif->tx_pending)
		return -ENOENT;
	ctrl = le32_to_cpu(READ_ONCE(desc->ctrl));
	if (ctrl & PFE_HIF_BD_OWN)
		return -EAGAIN;
	dma_rmb();
	status = le32_to_cpu(READ_ONCE(desc->status));
	if (bytes)
		*bytes = hif->tx_bytes[hif->tx_tail];
	if (IS_ENABLED(CONFIG_COMCERTO_PFE_B4_5B))
		dev_info(pfe->dev, "B4.5b TX completed BD=%u CTRL=%08x STATUS=%08x\n",
			 hif->tx_tail, ctrl, status);
	WRITE_ONCE(desc->status, 0);
	WRITE_ONCE(desc->ctrl, 0);
	hif->tx_tail = (hif->tx_tail + 1) % PFE_HIF_RING_COUNT;
	hif->tx_pending--;
	if (bytes && (status || !(ctrl & PFE_HIF_BD_PKT_XFER))) {
		dev_warn_ratelimited(pfe->dev, "Copy HIF TX completion CTRL=%08x STATUS=%08x\n",
				     ctrl, status);
		return -EBADMSG;
	}
	return 0;
}

int comcerto_pfe_hif_rx_peek(struct comcerto_pfe *pfe, struct pfe_hif_frame *frame)
{
	struct pfe_hif *hif = pfe->hif;
	const struct pfe_hif_desc *desc = &hif->rx.desc[hif->rx_next];
	const struct pfe_hif_header *header;
	u32 len;

	if (hif->rx_next >= hif->rx_slots)
		return -ENOSPC;
	frame->ctrl = le32_to_cpu(READ_ONCE(desc->ctrl));
	if (frame->ctrl & PFE_HIF_BD_OWN)
		return -EAGAIN;
	dma_rmb();
	frame->status = le32_to_cpu(READ_ONCE(desc->status));
	len = frame->ctrl & PFE_HIF_BD_LEN;
	if ((frame->ctrl & (PFE_HIF_BD_RX | PFE_HIF_BD_LAST_FRAME)) !=
	    (PFE_HIF_BD_RX | PFE_HIF_BD_LAST_FRAME) ||
	    len < sizeof(*header) + ETH_HLEN || len > PFE_HIF_BUFFER_BYTES)
		return -EBADMSG;

	header = hif->rx.buffers + hif->rx_next * PFE_HIF_BUFFER_BYTES;
	frame->port = header->port;
	frame->len = len - sizeof(*header);
	frame->buffer = (const u8 *)header;
	frame->capacity = PFE_HIF_BUFFER_BYTES;
	frame->data = (const u8 *)(header + 1);
	return 0;
}

int comcerto_pfe_hif_rx_recycle(struct comcerto_pfe *pfe)
{
	struct pfe_hif *hif = pfe->hif;
	struct pfe_hif_desc *desc = &hif->rx.desc[hif->rx_next];
	u32 ctrl = PFE_HIF_BD_OWN | PFE_HIF_BD_RX | PFE_HIF_BD_IRQ | PFE_HIF_BUFFER_BYTES;

	if (hif->rx_next >= hif->rx_slots ||
	    (le32_to_cpu(READ_ONCE(desc->ctrl)) & PFE_HIF_BD_OWN))
		return -EINVAL;
	WRITE_ONCE(desc->status, 0);
	dma_wmb();
	WRITE_ONCE(desc->ctrl, cpu_to_le32(ctrl));
	dma_wmb();
	if (IS_ENABLED(CONFIG_COMCERTO_PFE_B4_5B))
		dev_info(pfe->dev, "B4.5b RX recycled BD=%u CTRL=%08x\n", hif->rx_next, ctrl);
	hif->rx_next = (hif->rx_next + 1) % PFE_HIF_RING_COUNT;
	return pfe_hif_set_channel(pfe, HIF_RX_CTRL, true);
}

#ifdef CONFIG_COMCERTO_PFE_B4_6C
#define HIF_IRQ_ENABLE	(PFE_HIF_IRQ_SUMMARY | PFE_HIF_IRQ_RX_PKT | PFE_HIF_IRQ_TX_PKT)
#define HIF_IRQ_SOURCES	GENMASK(4, 0)

/* These predicates test OWN only. The consumer issues dma_rmb(). */
bool comcerto_pfe_hif_tx_ready(struct comcerto_pfe *pfe)
{
	struct pfe_hif *hif = pfe->hif;

	return hif->tx_pending &&
	       !(le32_to_cpu(READ_ONCE(hif->tx.desc[hif->tx_tail].ctrl)) & PFE_HIF_BD_OWN);
}

bool comcerto_pfe_hif_rx_ready(struct comcerto_pfe *pfe)
{
	struct pfe_hif *hif = pfe->hif;

	return hif->rx_next < hif->rx_slots &&
	       !(le32_to_cpu(READ_ONCE(hif->rx.desc[hif->rx_next].ctrl)) & PFE_HIF_BD_OWN);
}

#ifdef CONFIG_COMCERTO_PFE_B4_7A
/* Sample the contiguous CPU-owned run. DMA can progress during the sample. */
unsigned int comcerto_pfe_hif_rx_ready_count(struct comcerto_pfe *pfe)
{
	struct pfe_hif *hif = pfe->hif;
	unsigned int count, index = hif->rx_next;

	for (count = 0; count < hif->rx_slots; count++) {
		if (le32_to_cpu(READ_ONCE(hif->rx.desc[index].ctrl)) & PFE_HIF_BD_OWN)
			break;
		index = (index + 1) % hif->rx_slots;
	}
	return count;
}
#endif

u32 comcerto_pfe_hif_irq_status(struct comcerto_pfe *pfe)
{
	return readl(pfe->cbus + HIF_COPY + HIF_INT_SRC) & HIF_IRQ_SOURCES;
}

void comcerto_pfe_hif_irq_ack(struct comcerto_pfe *pfe, u32 status)
{
	void __iomem *src = pfe->cbus + HIF_COPY + HIF_INT_SRC;

	if (status & HIF_IRQ_SOURCES) {
		writel(status & HIF_IRQ_SOURCES, src);
		readl(src);
	}
}

int comcerto_pfe_hif_irq_set(struct comcerto_pfe *pfe, bool enable)
{
	void __iomem *mask = pfe->cbus + HIF_COPY + HIF_INT_ENABLE;
	u32 value = enable ? HIF_IRQ_ENABLE : 0;

	writel(value, mask);
	return readl(mask) == value ? 0 : -EIO;
}
#endif

bool comcerto_pfe_hif_was_active(struct comcerto_pfe *pfe)
{
	return pfe->hif && pfe->hif->dma_attempted;
}

struct pfe_hif_channel_regs {
	u32 ctrl;
	u32 bdp;
	u32 cursor;
	u32 status;
	u32 dma_status;
};

struct pfe_hif_registers {
	struct pfe_hif_channel_regs tx;
	struct pfe_hif_channel_regs rx;
	u32 irq_mask;
	u32 irq_status;
};

static void pfe_hif_read_regs(struct comcerto_pfe *pfe, struct pfe_hif_registers *regs,
			      const char *phase)
{
	void __iomem *base = pfe->cbus + HIF_COPY;

	regs->tx.ctrl = readl(base + HIF_TX_CTRL);
	regs->tx.bdp = readl(base + HIF_TX_BDP);
	regs->tx.cursor = readl(base + HIF_TX_CURR_BD);
	regs->tx.status = readl(base + HIF_TX_STATUS);
	regs->tx.dma_status = readl(base + HIF_TX_DMA_STATUS);
	regs->rx.ctrl = readl(base + HIF_RX_CTRL);
	regs->rx.bdp = readl(base + HIF_RX_BDP);
	regs->rx.cursor = readl(base + HIF_RX_CURR_BD);
	regs->rx.status = readl(base + HIF_RX_STATUS);
	regs->rx.dma_status = readl(base + HIF_RX_DMA_STATUS);
	regs->irq_mask = readl(base + HIF_INT_ENABLE);
	regs->irq_status = readl(base + HIF_INT_SRC);

	dev_info(pfe->dev, "B4.5b %s TX ctrl=%08x bdp=%08x curr=%08x status=%08x dma=%08x\n",
		 phase, regs->tx.ctrl, regs->tx.bdp, regs->tx.cursor, regs->tx.status,
		 regs->tx.dma_status);
	dev_info(pfe->dev, "B4.5b %s RX ctrl=%08x bdp=%08x curr=%08x status=%08x dma=%08x irq-mask=%08x irq-src=%08x\n",
		 phase, regs->rx.ctrl, regs->rx.bdp, regs->rx.cursor, regs->rx.status,
		 regs->rx.dma_status, regs->irq_mask, regs->irq_status);
}

void comcerto_pfe_hif_sample(struct comcerto_pfe *pfe, const char *phase)
{
	struct pfe_hif_registers regs;

	pfe_hif_read_regs(pfe, &regs, phase);
}

struct pfe_hif_snapshot {
	struct pfe_hif_registers regs;
	struct pfe_hif_desc tx[PFE_HIF_RING_COUNT];
	struct pfe_hif_desc rx[PFE_HIF_RING_COUNT];
};

static bool pfe_hif_cursor_valid(const struct pfe_hif_ring *ring, u32 addr)
{
	return addr >= ring->desc_dma && addr - ring->desc_dma < PFE_HIF_RING_BYTES &&
	       IS_ALIGNED(addr, PFE_HIF_BD_ALIGN);
}

#ifdef CONFIG_COMCERTO_PFE_B4_7B
static bool pfe_hif_cursors_match(const struct pfe_hif *hif, u32 rx, u32 tx)
{
	return rx == hif->rx.desc_dma + hif->rx_next * PFE_HIF_BD_ALIGN &&
	       tx == hif->tx.desc_dma + hif->tx_head * PFE_HIF_BD_ALIGN;
}

/* Caller has verified a stable closed HIF and still has all ingress gated. */
int comcerto_pfe_hif_resume_rx(struct comcerto_pfe *pfe)
{
	void __iomem *base = pfe->cbus + HIF_COPY;
	int ret;

	dma_wmb();
	ret = pfe_hif_set_channel(pfe, HIF_RX_CTRL, true);
	if (ret)
		return ret;

	if (!pfe_hif_cursors_match(pfe->hif, readl(base + HIF_RX_CURR_BD),
				   readl(base + HIF_TX_CURR_BD)))
		return dev_err_probe(pfe->dev, -EIO, "Copy HIF cursor moved on RX resume with ingress gated\n");
	return 0;
}
#endif

static int pfe_hif_snapshot(struct comcerto_pfe *pfe, struct pfe_hif_snapshot *sample,
			    const char *phase)
{
	struct pfe_hif *hif = pfe->hif;
	unsigned int i, own_rx = 0, own_tx = 0;

	pfe_hif_read_regs(pfe, &sample->regs, phase);
	dma_rmb();
	memcpy(sample->tx, hif->tx.desc, sizeof(sample->tx));
	memcpy(sample->rx, hif->rx.desc, sizeof(sample->rx));
	for (i = 0; i < PFE_HIF_RING_COUNT; i++) {
		own_rx += !!(le32_to_cpu(sample->rx[i].ctrl) & PFE_HIF_BD_OWN);
		own_tx += !!(le32_to_cpu(sample->tx[i].ctrl) & PFE_HIF_BD_OWN);

		if (sample->rx[i].data != cpu_to_le32(hif->rx.buffers_dma + i * PFE_HIF_BUFFER_BYTES) ||
		    sample->tx[i].data != cpu_to_le32(hif->tx.buffers_dma + i * PFE_HIF_BUFFER_BYTES) ||
		    sample->rx[i].next != cpu_to_le32(pfe_hif_next(&hif->rx, i)) ||
		    sample->tx[i].next != cpu_to_le32(pfe_hif_next(&hif->tx, i)))
			return dev_err_probe(pfe->dev, -EIO, "Copy HIF BD chain changed at %u\n", i);
		if (!hif->tx_pending && (sample->tx[i].ctrl || sample->tx[i].status))
			return dev_err_probe(pfe->dev, -EIO, "Copy HIF reclaimed TX BD %u changed\n", i);
		if (i >= hif->rx_slots &&
		    (sample->rx[i].ctrl != cpu_to_le32(PFE_HIF_BD_RX | PFE_HIF_BUFFER_BYTES) ||
		     sample->rx[i].status))
			return dev_err_probe(pfe->dev, -EIO, "Copy HIF unoffered RX BD %u changed\n", i);
#ifdef CONFIG_COMCERTO_PFE_B4_7B
		if ((le32_to_cpu(sample->rx[i].ctrl) & ~PFE_HIF_BD_LAST_FRAME) !=
		    (PFE_HIF_BD_OWN | PFE_HIF_BD_RX | PFE_HIF_BD_IRQ | PFE_HIF_BUFFER_BYTES) ||
		    sample->rx[i].status)
			return dev_err_probe(pfe->dev, -EIO, "Copy HIF RX BD %u not posted cleanly\n", i);
#endif
	}
	dev_info(pfe->dev, "B4.5b %s OWN RX=%u TX=%u pending-TX=%u\n",
		 phase, own_rx, own_tx, hif->tx_pending);
	if (own_rx > hif->rx_slots || own_tx || hif->tx_pending ||
	    sample->regs.tx.ctrl || sample->regs.rx.ctrl || sample->regs.irq_mask ||
	    sample->regs.tx.bdp != hif->tx.desc_dma || sample->regs.rx.bdp != hif->rx.desc_dma ||
	    !pfe_hif_cursor_valid(&hif->tx, sample->regs.tx.cursor) ||
	    !pfe_hif_cursor_valid(&hif->rx, sample->regs.rx.cursor))
		return -EIO;
#ifdef CONFIG_COMCERTO_PFE_B4_7B
	if (hif->rx_slots != PFE_HIF_RING_COUNT || hif->tx_head != hif->tx_tail ||
	    sample->regs.irq_status ||
	    readl(pfe->cbus + HIF_COPY + HIF_POLL_CTRL) != HIF_POLL_CYCLES ||
	    !pfe_hif_cursors_match(hif, sample->regs.rx.cursor, sample->regs.tx.cursor))
		return dev_err_probe(pfe->dev, -EIO,
				     "Copy HIF resume preconditions failed (RX next=%u TX head=%u tail=%u)\n",
				     hif->rx_next, hif->tx_head, hif->tx_tail);
	dev_info(pfe->dev, "B4.7b %s cursor match: RX next=%u TX head/tail=%u\n",
		 phase, hif->rx_next, hif->tx_head);
#endif
	return 0;
}

int comcerto_pfe_hif_verify_closed(struct comcerto_pfe *pfe)
{
	struct pfe_hif_snapshot *samples;
	int ret;

	ret = comcerto_pfe_hw_check_isolated(pfe);
	if (ret)
		return ret;
	samples = kmalloc_array(2, sizeof(*samples), GFP_KERNEL);
	if (!samples)
		return -ENOMEM;
	ret = pfe_hif_snapshot(pfe, &samples[0], "closed-1");
	if (!ret) {
		msleep(20);
		ret = pfe_hif_snapshot(pfe, &samples[1], "closed-2");
		if (!ret && memcmp(&samples[0], &samples[1], sizeof(*samples)))
			ret = dev_err_probe(pfe->dev, -EIO, "Copy HIF changed after disable\n");
	}
	kfree(samples);
	return ret;
}
#endif
