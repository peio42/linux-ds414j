// SPDX-License-Identifier: GPL-2.0-only

#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/linkmode.h>
#include <linux/mdio-comcerto.h>
#include <linux/of.h>
#include <linux/of_mdio.h>
#include <linux/of_net.h>
#include <linux/platform_device.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#include "pfe.h"

#define GEM0			0x200000
#define GEM_HASH_LOW		0x080
#define GEM_HASH_HIGH		0x084
#define GEM_TX_FRAMES		0x108
#define GEM_RX_FRAMES		0x158
#define GEM_RX_FCS_ERRORS	0x190
#define GEM_SA1_LOW		0x088
#define GEM_SA1_HIGH		0x08c
#define GEM_SA_STRIDE		8
#define GEM_SECONDARY_ADDRS	3
#define GEM_CONTROL		0x7a0
#define GEM_CONTROL_RGMII	BIT(2)
#define GEM_NCFGR_100		BIT(0)
#define GEM_NCFGR_FDX		BIT(1)
#define GEM_NCR_RX		BIT(2)
#define GEM_NCR_TX		BIT(3)
#define GEM_NCFGR_COPY_ALL	BIT(4)
#define GEM_NCFGR_NO_BCAST	BIT(5)
#define GEM_NCFGR_LEN1536	BIT(8)
#define GEM_NCFGR_MCAST_HASH	BIT(6)
#define GEM_NCFGR_FILTER	(GEM_NCFGR_COPY_ALL | GEM_NCFGR_NO_BCAST | GEM_NCFGR_MCAST_HASH)
#define GEM_NCFGR_1000		BIT(10)
#define GEM_NCFGR_WIDTH64	BIT(21)
/* Bits 17 (remove RX FCS) and 26 (ignore RX FCS errors) stay clear. */
#define GEM_BASE_CFG		(GEM_NCFGR_WIDTH64 | FIELD_PREP(GEM_NCFGR_MDC, GEM_MDC_DIV_224) | \
				 (IS_ENABLED(CONFIG_COMCERTO_PFE_B4_7C) ? GEM_NCFGR_LEN1536 : 0))
#define RTL8211E_ID		0x001cc915

#define PFE_POLL_BUDGET		32
#define PFE_TX_DRAIN_MS		250

#ifdef CONFIG_COMCERTO_PFE_B4_7A
enum pfe_net_stat {
	PFE_STAT_NAPI_POLLS,
	PFE_STAT_NAPI_RX_BUDGET,
	PFE_STAT_NAPI_TX_REPOLL,
	PFE_STAT_RX_READY_MAX,
	PFE_STAT_TX_PENDING_MAX,
	PFE_STAT_TX_RING_STOPS,
	PFE_STAT_TX_RING_WAKES,
	PFE_STAT_COUNT,
};

static const char * const pfe_net_stat_names[PFE_STAT_COUNT] = {
	[PFE_STAT_NAPI_POLLS] = "napi_polls",
	[PFE_STAT_NAPI_RX_BUDGET] = "napi_rx_budget_hits",
	[PFE_STAT_NAPI_TX_REPOLL] = "napi_tx_repolls",
	[PFE_STAT_RX_READY_MAX] = "rx_ready_max_sampled",
	[PFE_STAT_TX_PENDING_MAX] = "tx_pending_max",
	[PFE_STAT_TX_RING_STOPS] = "tx_ring_stops",
	[PFE_STAT_TX_RING_WAKES] = "tx_ring_wakes",
};
#endif

#ifdef CONFIG_COMCERTO_PFE_B4_7B
enum pfe_net_state {
	PFE_NET_NEVER_OPENED,
	PFE_NET_ACTIVE,
	PFE_NET_STOPPED,
	PFE_NET_RESET_REQUIRED,
};
#endif

#ifdef CONFIG_COMCERTO_PFE_B4_7C
struct pfe_rx_filter {
	u32 mode;
	u32 hash[2];
	u8 unicast[GEM_SECONDARY_ADDRS][ETH_ALEN];
};
#endif

struct pfe_net {
	struct comcerto_pfe *pfe;
	struct phy_device *phy;
	phy_interface_t interface;
#ifdef CONFIG_COMCERTO_PFE_B4_7C_1
	bool phy_modes_limited;
#endif
#ifdef CONFIG_COMCERTO_PFE_B4_6B
	struct net_device *ndev;
#ifdef CONFIG_COMCERTO_PFE_B4_6C
	struct napi_struct napi;
	int irq;
	u64 irq_rx;
	u64 irq_tx;
	bool irq_armed;
	bool irq_broken;
#else
	struct delayed_work poll;
#endif
	spinlock_t lock; /* TX producer/consumer, statistics and link gates */
	struct rtnl_link_stats64 stats;
#ifdef CONFIG_COMCERTO_PFE_B4_7C
	struct pfe_rx_filter rx_filter;
#else
	u32 rx_filter;
#endif
	bool ready;
	bool closing;
	bool fault;
	bool rx_fragment;
#ifdef CONFIG_COMCERTO_PFE_B4_7A
	u64 measure[PFE_STAT_COUNT];
	bool tx_ring_stopped;
#endif
#ifdef CONFIG_COMCERTO_PFE_B4_7B
	/* Administrative transitions are serialized by the netdev core. */
	enum pfe_net_state state;
	unsigned int open_count;
	bool rmon_sampled;
#endif
#endif
};

static int pfe_net_write_addr(void __iomem *gem, unsigned int slot, const u8 *addr)
{
	u32 low = get_unaligned_le32(addr);
	u32 high = get_unaligned_le16(addr + 4);
	unsigned int offset = slot * GEM_SA_STRIDE;

	writel(low, gem + GEM_SA1_LOW + offset);
	writel(high, gem + GEM_SA1_HIGH + offset);
	if (readl(gem + GEM_SA1_LOW + offset) != low ||
	    readl(gem + GEM_SA1_HIGH + offset) != high)
		return -EIO;
	return 0;
}

static int pfe_net_gem_config(void __iomem *gem, u32 link_cfg)
{
	u32 cfg = GEM_BASE_CFG | link_cfg;

	if (readl(gem + GEM_NCR) != GEM_NCR_MPE)
		return -EIO;
	writel(cfg, gem + GEM_NCFGR);
	return readl(gem + GEM_NCFGR) == cfg ? 0 : -EIO;
}

#ifdef CONFIG_COMCERTO_PFE_B4_6B
static int pfe_net_gem_gate(struct comcerto_pfe *pfe, u32 gates)
{
	void __iomem *gem = pfe->cbus + GEM0;
	u32 ncr = GEM_NCR_MPE | gates;

	writel(ncr, gem + GEM_NCR);
	return readl(gem + GEM_NCR) == ncr ? 0 : -EIO;
}

/* Called with the TX lock held, including from the PHY state machine. */
static void pfe_net_block(struct pfe_net *port)
{
	port->ready = false;
	netif_stop_queue(port->ndev);
	netif_dormant_on(port->ndev);
}

static void pfe_net_wake_queue(struct pfe_net *port)
{
#ifdef CONFIG_COMCERTO_PFE_B4_7A
	if (port->tx_ring_stopped) {
		port->measure[PFE_STAT_TX_RING_WAKES]++;
		port->tx_ring_stopped = false;
	}
#endif
	netif_wake_queue(port->ndev);
}

static void pfe_net_fault(struct pfe_net *port, const char *cause)
{
	void __iomem *gem = port->pfe->cbus + GEM0;

	pfe_net_block(port);
	if (IS_ENABLED(CONFIG_COMCERTO_PFE_B4_7C_1))
		netif_carrier_off(port->ndev);
	pfe_net_gem_gate(port->pfe, readl(gem + GEM_NCR) & GEM_NCR_TX);
	if (!port->fault)
		netdev_err(port->ndev, "%s; stop interface and power-cycle\n", cause);
	port->fault = true;
}

#ifdef CONFIG_COMCERTO_PFE_B4_7C
/* The caller has gated GEM RX and holds the port lock. */
static int pfe_net_program_filter(void __iomem *gem, const struct pfe_rx_filter *filter)
{
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(filter->unicast); i++) {
		ret = pfe_net_write_addr(gem, i + 1, filter->unicast[i]);
		if (ret)
			return ret;
	}
	writel(filter->hash[0], gem + GEM_HASH_LOW);
	writel(filter->hash[1], gem + GEM_HASH_HIGH);
	if (readl(gem + GEM_HASH_LOW) != filter->hash[0] ||
	    readl(gem + GEM_HASH_HIGH) != filter->hash[1])
		return -EIO;
	return 0;
}

static int pfe_net_speed_config(const struct phy_device *phy, u32 *cfg)
{
	if (phy->duplex != DUPLEX_FULL)
		return -EINVAL;

	switch (phy->speed) {
	case SPEED_10:
		*cfg = GEM_NCFGR_FDX;
		return 0;
	case SPEED_100:
		*cfg = GEM_NCFGR_FDX | GEM_NCFGR_100;
		return 0;
	case SPEED_1000:
		*cfg = GEM_NCFGR_FDX | GEM_NCFGR_1000;
		return 0;
	default:
		return -EINVAL;
	}
}
#endif

static void pfe_net_datapath_link(struct pfe_net *port, struct phy_device *phy)
{
	struct comcerto_pfe *pfe = port->pfe;
	void __iomem *gem = pfe->cbus + GEM0;
	u32 cfg;
#ifndef CONFIG_COMCERTO_PFE_B4_7C
	u32 tx;
#endif

	guard(spinlock_irqsave)(&port->lock);
	if (port->closing) {
		if (IS_ENABLED(CONFIG_COMCERTO_PFE_B4_7C_1))
			netif_carrier_off(port->ndev);
		return;
	}
	pfe_net_block(port);
#ifdef CONFIG_COMCERTO_PFE_B4_7C
	/* Leave Copy/egress in place while the RGMII link is reconfigured. */
	if (pfe_net_gem_gate(pfe, 0))
		goto bad_config;
	if (!phy->link || port->fault) {
		if (IS_ENABLED(CONFIG_COMCERTO_PFE_B4_7C_1))
			netif_carrier_off(port->ndev);
		return;
	}
	if (pfe_net_speed_config(phy, &cfg)) {
		/* phylib reports its link before calling adjust_link. */
		if (IS_ENABLED(CONFIG_COMCERTO_PFE_B4_7C_1))
			netif_carrier_off(port->ndev);
		netdev_warn(port->ndev, "%s unsupported negotiated mode %d/%d\n",
			    PFE_NET_PROFILE, phy->speed, phy->duplex);
		return;
	}
	if (pfe_net_program_filter(gem, &port->rx_filter) ||
	    pfe_net_gem_config(gem, cfg | port->rx_filter.mode) ||
	    pfe_net_gem_gate(pfe, GEM_NCR_RX | GEM_NCR_TX))
		goto bad_config;
#else
	/* A PHY flap leaves the rings and TX consumers in place. */
	tx = readl(gem + GEM_NCR) & GEM_NCR_TX;
	if (!phy->link || port->fault) {
		if (pfe_net_gem_gate(pfe, tx))
			pfe_net_fault(port, "GEM RX gate readback failed");
		return;
	}
	if (phy->speed != SPEED_1000 || phy->duplex != DUPLEX_FULL) {
		if (pfe_net_gem_gate(pfe, 0))
			pfe_net_fault(port, "GEM gate readback failed");
		netdev_warn(port->ndev, "%s datapath requires 1000/full\n", PFE_NET_PROFILE);
		return;
	}

	cfg = GEM_NCFGR_1000 | GEM_NCFGR_FDX | port->rx_filter;
	if ((!tx && pfe_net_gem_config(gem, cfg)) ||
	    readl(gem + GEM_NCFGR) != (GEM_BASE_CFG | cfg) ||
	    pfe_net_gem_gate(pfe, GEM_NCR_RX | GEM_NCR_TX)) {
		pfe_net_gem_gate(pfe, tx);
		pfe_net_fault(port, "GEM activation or configuration readback failed");
		return;
	}
#endif
	port->ready = true;
	netif_dormant_off(port->ndev);
	if (IS_ENABLED(CONFIG_COMCERTO_PFE_B4_7C_1))
		netif_carrier_on(port->ndev);
	if (comcerto_pfe_hif_tx_pending(pfe) < PFE_HIF_RING_COUNT)
		pfe_net_wake_queue(port);
	netdev_info(port->ndev, "%s GEM data enabled, NCFGR=%08x\n", PFE_NET_PROFILE, readl(gem + GEM_NCFGR));
#ifdef CONFIG_COMCERTO_PFE_B4_7C
	return;

bad_config:
	pfe_net_gem_gate(pfe, 0);
	pfe_net_fault(port, "GEM speed, filter or activation readback failed");
#endif
}

#ifdef CONFIG_COMCERTO_PFE_B4_7C
/* Cadence GEM hashes by XOR of every sixth bit, in Ethernet bit order. */
static unsigned int pfe_net_hash_index(const u8 *addr)
{
	unsigned int i, hash = 0;

	for (i = 0; i < ETH_ALEN * 8; i++)
		hash ^= ((addr[i / 8] >> (i % 8)) & 1U) << (i % 6);
	return hash;
}

static void pfe_net_set_rx_mode(struct net_device *ndev)
{
	struct pfe_net *port = netdev_priv(ndev);
	void __iomem *gem = port->pfe->cbus + GEM0;
	struct pfe_rx_filter filter = {};
	struct netdev_hw_addr *ha;
	unsigned int i = 0;
	u32 gates, cfg;

	if ((ndev->flags & IFF_PROMISC) || netdev_uc_count(ndev) > GEM_SECONDARY_ADDRS)
		filter.mode |= GEM_NCFGR_COPY_ALL;
	if (!(ndev->flags & IFF_BROADCAST) && !(filter.mode & GEM_NCFGR_COPY_ALL))
		filter.mode |= GEM_NCFGR_NO_BCAST;

	netdev_for_each_uc_addr(ha, ndev) {
		if (i == ARRAY_SIZE(filter.unicast))
			break;
		ether_addr_copy(filter.unicast[i++], ha->addr);
	}
	if (ndev->flags & IFF_ALLMULTI) {
		filter.hash[0] = U32_MAX;
		filter.hash[1] = U32_MAX;
	} else {
		netdev_for_each_mc_addr(ha, ndev) {
			unsigned int bit = pfe_net_hash_index(ha->addr);

			filter.hash[bit / 32] |= BIT(bit % 32);
		}
	}
	if (filter.hash[0] || filter.hash[1])
		filter.mode |= GEM_NCFGR_MCAST_HASH;

	guard(spinlock_irqsave)(&port->lock);
	port->rx_filter = filter;
	if (!port->ready || port->closing)
		return;

	gates = readl(gem + GEM_NCR) & (GEM_NCR_RX | GEM_NCR_TX);
	cfg = (readl(gem + GEM_NCFGR) & ~GEM_NCFGR_FILTER) | filter.mode;
	if (pfe_net_gem_gate(port->pfe, gates & GEM_NCR_TX) ||
	    pfe_net_program_filter(gem, &filter))
		goto failed;
	writel(cfg, gem + GEM_NCFGR);
	if (readl(gem + GEM_NCFGR) == cfg && !pfe_net_gem_gate(port->pfe, gates))
		return;

failed:
	pfe_net_fault(port, "GEM receive filter readback failed");
}
#else
static void pfe_net_set_rx_mode(struct net_device *ndev)
{
	struct pfe_net *port = netdev_priv(ndev);
	void __iomem *gem = port->pfe->cbus + GEM0;
	u32 filter = 0, cfg;

	if (ndev->flags & IFF_PROMISC)
		filter |= GEM_NCFGR_COPY_ALL;
	if ((ndev->flags & IFF_ALLMULTI) || !netdev_mc_empty(ndev))
		filter |= GEM_NCFGR_MCAST_HASH;

	guard(spinlock_irqsave)(&port->lock);
	port->rx_filter = filter;
	/* TX can remain enabled during a PHY flap. */
	if (port->closing || !(readl(gem + GEM_NCR) & GEM_NCR_TX))
		return;
	cfg = (readl(gem + GEM_NCFGR) & ~GEM_NCFGR_FILTER) | filter;
	writel(cfg, gem + GEM_NCFGR);
	if (readl(gem + GEM_NCFGR) != cfg)
		pfe_net_fault(port, "GEM filter readback failed");
}

#endif

static netdev_tx_t pfe_net_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct pfe_net *port = netdev_priv(ndev);
	struct comcerto_pfe *pfe = port->pfe;
	unsigned int pending;
	int ret;

	scoped_guard(spinlock_irqsave, &port->lock) {
		pending = comcerto_pfe_hif_tx_pending(pfe);
		if (unlikely(!port->ready || !netif_carrier_ok(ndev) ||
			     pending == PFE_HIF_RING_COUNT)) {
			netif_stop_queue(ndev);
			return NETDEV_TX_BUSY;
		}
		ret = comcerto_pfe_hif_tx_skb(pfe, skb);
		if (unlikely(ret) && comcerto_pfe_hif_tx_pending(pfe) == pending)
			port->stats.tx_dropped++;
		if (unlikely(ret && ret != -EINVAL))
			pfe_net_fault(port, "Copy HIF TX submission failed");
		pending = comcerto_pfe_hif_tx_pending(pfe);
#ifdef CONFIG_COMCERTO_PFE_B4_7A
		port->measure[PFE_STAT_TX_PENDING_MAX] =
			max_t(u64, port->measure[PFE_STAT_TX_PENDING_MAX], pending);
#endif
		if (pending == PFE_HIF_RING_COUNT) {
#ifdef CONFIG_COMCERTO_PFE_B4_7A
			port->measure[PFE_STAT_TX_RING_STOPS]++;
			port->tx_ring_stopped = true;
#endif
			netif_stop_queue(ndev);
		}
	}

	/* A kick readback error can occur after OWN was handed over. */
	if (ret)
		dev_kfree_skb_any(skb);
	else
		dev_consume_skb_any(skb);
	return NETDEV_TX_OK;
}

static unsigned int pfe_net_reap_tx(struct pfe_net *port)
{
	struct comcerto_pfe *pfe = port->pfe;
	unsigned int bytes, pending;
	int i, ret;

	guard(spinlock_irqsave)(&port->lock);
	for (i = 0; i < PFE_POLL_BUDGET; i++) {
		ret = comcerto_pfe_hif_tx_complete(pfe, &bytes);
		if (ret == -EAGAIN || ret == -ENOENT)
			break;
		if (ret) {
			port->stats.tx_errors++;
			continue;
		}
		port->stats.tx_packets++;
		port->stats.tx_bytes += bytes;
	}
	pending = comcerto_pfe_hif_tx_pending(pfe);
	if (i && port->ready && netif_carrier_ok(port->ndev) &&
	    pending < PFE_HIF_RING_COUNT)
		pfe_net_wake_queue(port);
	return pending;
}

static int pfe_net_receive(struct pfe_net *port, bool deliver)
{
	struct net_device *ndev = port->ndev;
	struct pfe_hif_frame frame;
	struct sk_buff *skb = NULL;
	bool in_fragment = port->rx_fragment;
	bool valid;
	int ret;

	ret = comcerto_pfe_hif_rx_peek(port->pfe, &frame);
	if (ret && ret != -EBADMSG)
		return ret;

	valid = !ret && !in_fragment && !frame.status && !frame.port &&
		(frame.ctrl & PFE_HIF_BD_PKT_XFER) &&
		frame.len >= ETH_ZLEN &&
		(IS_ENABLED(CONFIG_COMCERTO_PFE_B4_7C) ?
		 comcerto_pfe_hif_ether_len_valid(frame.data, frame.len) :
		 frame.len <= ETH_FRAME_LEN);
	port->rx_fragment = !(frame.ctrl & PFE_HIF_BD_LAST_FRAME);
	if (!valid && !in_fragment && net_ratelimit())
		netdev_warn(ndev, "Copy HIF RX rejected: CTRL=%08x STATUS=%08x port=%d len=%zu\n",
			    frame.ctrl, frame.status, ret ? -1 : frame.port, ret ? 0 : frame.len);
	if (valid && deliver) {
		skb = netdev_alloc_skb_ip_align(ndev, frame.len);
		if (skb)
			skb_put_data(skb, frame.data, frame.len);
	}
	ret = comcerto_pfe_hif_rx_recycle(port->pfe);
	scoped_guard(spinlock_irqsave, &port->lock) {
		if (!valid) {
			if (!in_fragment)
				port->stats.rx_errors++;
		} else if (!skb || ret) {
			port->stats.rx_dropped++;
		} else {
			port->stats.rx_packets++;
			port->stats.rx_bytes += frame.len;
		}
	}
	if (skb && !ret) {
		skb->protocol = eth_type_trans(skb, ndev);
		if (IS_ENABLED(CONFIG_COMCERTO_PFE_B4_6C))
			netif_receive_skb(skb);
		else
			netif_rx(skb);
	} else if (skb) {
		dev_kfree_skb_any(skb);
	}
	return ret;
}

static int pfe_net_poll_rx(struct pfe_net *port, bool deliver)
{
	int i, ret;

	for (i = 0; i < PFE_POLL_BUDGET; i++) {
		ret = pfe_net_receive(port, deliver);
		if (ret == -EAGAIN)
			break;
		if (ret)
			return ret;
	}
	return 0;
}

#ifdef CONFIG_COMCERTO_PFE_B4_6C
/* The lock covers both IRQ mask transitions and the post-NAPI recheck. */
static void pfe_net_irq_mask(struct pfe_net *port)
{
	port->irq_armed = false;
	if (comcerto_pfe_hif_irq_set(port->pfe, false) && !port->irq_broken) {
		port->irq_broken = true;
		disable_irq_nosync(port->irq);
		pfe_net_fault(port, "Copy HIF interrupt mask readback failed");
	}
}

static irqreturn_t pfe_net_irq(int irq, void *data)
{
	struct pfe_net *port = data;
	struct comcerto_pfe *pfe = port->pfe;
	u32 status;

	guard(spinlock_irqsave)(&port->lock);
	if (!port->irq_armed)
		return IRQ_NONE;
	status = comcerto_pfe_hif_irq_status(pfe);
	if (!(status & PFE_HIF_IRQ_SUMMARY))
		return IRQ_NONE;

	pfe_net_irq_mask(port);
	comcerto_pfe_hif_irq_ack(pfe, status);
	port->irq_rx += !!(status & PFE_HIF_IRQ_RX_PKT);
	port->irq_tx += !!(status & PFE_HIF_IRQ_TX_PKT);
	if (!port->closing && !port->fault)
		napi_schedule(&port->napi);
	return IRQ_HANDLED;
}

static int pfe_net_napi_poll(struct napi_struct *napi, int budget)
{
	struct pfe_net *port = container_of(napi, struct pfe_net, napi);
	struct comcerto_pfe *pfe = port->pfe;
	int work = 0, ret = 0;
	bool deliver, tx_repoll;

	scoped_guard(spinlock_irqsave, &port->lock) {
		if (port->closing) {
			if (budget)
				napi_complete_done(napi, 0);
			return 0;
		}
		deliver = port->ready && netif_carrier_ok(port->ndev);
#ifdef CONFIG_COMCERTO_PFE_B4_7A
		port->measure[PFE_STAT_NAPI_POLLS]++;
		if (budget)
			port->measure[PFE_STAT_RX_READY_MAX] =
				max_t(u64, port->measure[PFE_STAT_RX_READY_MAX],
				      comcerto_pfe_hif_rx_ready_count(pfe));
#endif
		/*
		 * Clear sampled events before reading OWN. This keeps later
		 * completions latched, subject to the final OWN recheck.
		 */
		if (budget && !port->irq_armed)
			comcerto_pfe_hif_irq_ack(pfe, comcerto_pfe_hif_irq_status(pfe));
	}
	pfe_net_reap_tx(port);
	if (!budget)
		return 0;
	while (work < budget) {
		ret = pfe_net_receive(port, deliver);
		if (ret)
			break;
		work++;
	}

	guard(spinlock_irqsave)(&port->lock);
	if (ret && ret != -EAGAIN)
		pfe_net_fault(port, "Copy HIF RX recycling failed");
	tx_repoll = work < budget && !port->closing && !port->fault &&
		    comcerto_pfe_hif_tx_ready(pfe);
#ifdef CONFIG_COMCERTO_PFE_B4_7A
	port->measure[PFE_STAT_NAPI_RX_BUDGET] += work == budget;
	port->measure[PFE_STAT_NAPI_TX_REPOLL] += tx_repoll;
#endif
	if (work == budget || tx_repoll)
		return budget;

	/*
	 * Completing releases NAPI ownership. ndo_stop takes the same lock
	 * before changing closing and again after napi_disable(), so this
	 * last MMIO/descriptor access cannot overlap teardown.
	 */
	if (!napi_complete_done(napi, work) || port->closing || port->fault ||
	    port->irq_armed)
		return work;
	if (comcerto_pfe_hif_irq_set(pfe, true)) {
		pfe_net_irq_mask(port);
		pfe_net_fault(port, "Copy HIF interrupt enable readback failed");
		return work;
	}
	port->irq_armed = true;
	/* A completion can race W1C or land while the source is masked. */
	if ((comcerto_pfe_hif_rx_ready(pfe) || comcerto_pfe_hif_tx_ready(pfe)) &&
	    napi_schedule_prep(napi)) {
		pfe_net_irq_mask(port);
		__napi_schedule(napi);
	}
	return work;
}

static int pfe_net_napi_start(struct pfe_net *port)
{
	struct comcerto_pfe *pfe = port->pfe;
	int ret;

	if (comcerto_pfe_hif_irq_set(pfe, false))
		return -EIO;
	comcerto_pfe_hif_irq_ack(pfe, comcerto_pfe_hif_irq_status(pfe));
	ret = request_irq(port->irq, pfe_net_irq, IRQF_NO_AUTOEN,
			  "ds414j-pfe-copy", port);
	if (ret)
		return ret;
	napi_enable(&port->napi);
	scoped_guard(spinlock_irqsave, &port->lock) {
		ret = comcerto_pfe_hif_irq_set(pfe, true);
		if (!ret)
			port->irq_armed = true;
	}
	if (ret) {
		if (comcerto_pfe_hif_irq_set(pfe, false))
			port->irq_broken = true;
		free_irq(port->irq, port);
		napi_disable(&port->napi);
		return ret;
	}
	enable_irq(port->irq);
	netdev_info(port->ndev, "%s IRQ %d armed, INT_ENABLE=0x15, NAPI budget=%u\n",
		    PFE_NET_PROFILE, port->irq, PFE_POLL_BUDGET);
	return 0;
}

static void pfe_net_napi_stop(struct pfe_net *port)
{
	/* free_irq() synchronizes the last handler and disconnects the line. */
	free_irq(port->irq, port);
	napi_disable(&port->napi);

	scoped_guard(spinlock_irqsave, &port->lock) {
		/* Wait for any final mask/recheck after NAPI ownership release. */
	}
	netdev_info(port->ndev, "%s IRQ/NAPI synchronized, RX causes=%llu TX causes=%llu\n",
		    PFE_NET_PROFILE, port->irq_rx, port->irq_tx);
}
#else
static void pfe_net_poll(struct work_struct *work)
{
	struct pfe_net *port = container_of(to_delayed_work(work), struct pfe_net, poll);
	bool deliver;
	int ret;

	scoped_guard(spinlock_irqsave, &port->lock) {
		if (port->closing)
			return;
		deliver = port->ready && netif_carrier_ok(port->ndev);
	}
	pfe_net_reap_tx(port);
	ret = pfe_net_poll_rx(port, deliver);

	guard(spinlock_irqsave)(&port->lock);
	if (ret)
		pfe_net_fault(port, "Copy HIF RX recycling failed");
	if (!port->closing)
		schedule_delayed_work(&port->poll, 1);
}

#endif

static void pfe_net_get_stats(struct net_device *ndev, struct rtnl_link_stats64 *stats)
{
	struct pfe_net *port = netdev_priv(ndev);

	guard(spinlock_irqsave)(&port->lock);
	*stats = port->stats;
}

static void pfe_net_gem_sample(struct pfe_net *port, const char *phase)
{
	void __iomem *gem = port->pfe->cbus + GEM0;
	u32 tx = readl(gem + GEM_TX_FRAMES);
	u32 rx = readl(gem + GEM_RX_FRAMES);
	u32 fcs = readl(gem + GEM_RX_FCS_ERRORS);

	/* RMON reads can consume counters. Keep them separate from netdev stats. */
	netdev_info(port->ndev, "%s %s GEM raw RMON: TX_FRAMES=%u RX_FRAMES=%u RX_FCS_ERRORS=%u\n",
		    PFE_NET_PROFILE, phase, tx, rx, fcs);
}

static int pfe_net_drain_tx(struct pfe_net *port)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(PFE_TX_DRAIN_MS);
	unsigned int pending;
	int ret;

	do {
		pending = pfe_net_reap_tx(port);
		ret = pfe_net_poll_rx(port, false);
		if (ret || !pending)
			return ret;
		usleep_range(1000, 2000);
	} while (time_before(jiffies, deadline));

	scoped_guard(spinlock_irqsave, &port->lock)
		port->stats.tx_errors += pending;
	netdev_err(port->ndev, "Copy HIF TX drain timed out with %u descriptors pending\n",
		   pending);
	return -ETIMEDOUT;
}

static int pfe_net_drain_pools(struct pfe_net *port)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(PFE_TX_DRAIN_MS);
	int ret;

	do {
		ret = pfe_net_poll_rx(port, false);
		if (ret)
			return ret;
		if (comcerto_pfe_hw_pools_full(port->pfe) &&
		    (!IS_ENABLED(CONFIG_COMCERTO_PFE_B4_7B) ||
		     (!port->rx_fragment && !comcerto_pfe_hif_rx_ready(port->pfe))))
			return 0;
		usleep_range(1000, 2000);
	} while (time_before(jiffies, deadline));

	netdev_err(port->ndev, "BMU pools or Copy RX drain timed out\n");
	return -ETIMEDOUT;
}

static int pfe_net_datapath_stop(struct pfe_net *port, bool drain)
{
	struct comcerto_pfe *pfe = port->pfe;
	void __iomem *gem = pfe->cbus + GEM0;
	struct rtnl_link_stats64 stats;
	int error, ret;

	error = pfe_net_gem_gate(pfe, readl(gem + GEM_NCR) & GEM_NCR_TX);
	if (drain) {
		if (IS_ENABLED(CONFIG_COMCERTO_PFE_B4_7B))
			netdev_info(port->ndev, "%s stop entered with pending-TX=%u\n",
				    PFE_NET_PROFILE, comcerto_pfe_hif_tx_pending(pfe));
		ret = pfe_net_drain_tx(port);
		error = error ?: ret;
	}
	ret = comcerto_pfe_hif_stop_tx(pfe);
	error = error ?: ret;
	if (drain) {
		ret = pfe_net_drain_pools(port);
		error = error ?: ret;
	}
	ret = pfe_net_gem_gate(pfe, 0);
	error = error ?: ret;
	ret = comcerto_pfe_hw_copy_gpi(pfe, false, false);
	error = error ?: ret;
	ret = comcerto_pfe_hw_copy_schedulers(pfe, false);
	error = error ?: ret;
	ret = comcerto_pfe_hw_copy_gpi(pfe, true, false);
	error = error ?: ret;
	ret = comcerto_pfe_hif_stop_rx(pfe);
	error = error ?: ret;
#ifdef CONFIG_COMCERTO_PFE_B4_6C
	ret = comcerto_pfe_hif_irq_set(pfe, false);
	error = error ?: ret;
	comcerto_pfe_hif_irq_ack(pfe, comcerto_pfe_hif_irq_status(pfe));
	if (port->irq_broken || comcerto_pfe_hif_irq_status(pfe))
		error = error ?: -EIO;
#endif
	ret = comcerto_pfe_hif_verify_closed(pfe);
	error = error ?: ret;
	ret = comcerto_pfe_hw_observe_pools(pfe, true);
	error = error ?: ret;
#ifdef CONFIG_COMCERTO_PFE_B4_7B
	if (port->fault || port->rx_fragment)
		error = error ?: -EIO;
	port->state = error ? PFE_NET_RESET_REQUIRED : PFE_NET_STOPPED;
	/* A close cancels backpressure. Only a regular wake is counted. */
	port->tx_ring_stopped = false;
#else
	pfe_net_gem_sample(port, "after-stop");
#endif
	pfe_net_get_stats(port->ndev, &stats);
	netdev_info(port->ndev, "%s stopped: TX packets=%llu errors=%llu dropped=%llu, RX packets=%llu errors=%llu dropped=%llu\n",
		    PFE_NET_PROFILE, stats.tx_packets, stats.tx_errors, stats.tx_dropped,
		    stats.rx_packets, stats.rx_errors, stats.rx_dropped);
	if (error) {
		pfe->copy_stop_failed = true;
		netdev_crit(port->ndev, "%s stop unconfirmed (%d), DMA retained, cold power cycle required\n",
			    PFE_NET_PROFILE, error);
	} else {
		netdev_info(port->ndev, "%s STOP PASS: Copy disabled and stable, pools full, DMA retained\n",
			    PFE_NET_PROFILE);
	}
	return error;
}

#ifdef CONFIG_COMCERTO_PFE_B4_7B
static int pfe_net_resume_check(struct pfe_net *port, int ret)
{
	if (ret && port->state == PFE_NET_STOPPED) {
		port->state = PFE_NET_RESET_REQUIRED;
		port->pfe->copy_stop_failed = true;
		netdev_crit(port->ndev, "%s retained state could not be confirmed (%d), reset required\n",
			    PFE_NET_PROFILE, ret);
	}
	return ret;
}
#endif

static int pfe_net_datapath_start(struct pfe_net *port)
{
	struct comcerto_pfe *pfe = port->pfe;
#ifndef CONFIG_COMCERTO_PFE_B4_7C
	void __iomem *gem = pfe->cbus + GEM0;
#endif
	int ret;

	netif_stop_queue(port->ndev);
#ifdef CONFIG_COMCERTO_PFE_B4_7B
	if (!port->rmon_sampled) {
		pfe_net_gem_sample(port, "before-first-start");
		port->rmon_sampled = true;
	}
#else
	pfe_net_gem_sample(port, "before-start");
#endif
#ifndef CONFIG_COMCERTO_PFE_B4_7C
	/* Enable the multicast hash as a coarse filter when requested. */
	writel(U32_MAX, gem + GEM_HASH_LOW);
	writel(U32_MAX, gem + GEM_HASH_HIGH);
	if (readl(gem + GEM_HASH_LOW) != U32_MAX ||
	    readl(gem + GEM_HASH_HIGH) != U32_MAX)
		return -EIO;
#endif
	ret = comcerto_pfe_hw_check_pe(pfe, true);
	ret = ret ?: comcerto_pfe_hw_observe_pools(pfe, true);
#ifdef CONFIG_COMCERTO_PFE_B4_7B
	if (ret)
		return pfe_net_resume_check(port, ret);
	if (port->state == PFE_NET_STOPPED)
		ret = comcerto_pfe_hif_resume_rx(pfe);
	else
		ret = comcerto_pfe_hif_arm_rx(pfe, PFE_HIF_RING_COUNT);
	if (ret && comcerto_pfe_hif_was_active(pfe))
		port->fault = true;
#else
	ret = ret ?: comcerto_pfe_hif_arm_rx(pfe, PFE_HIF_RING_COUNT);
#endif
	ret = ret ?: comcerto_pfe_hw_copy_schedulers(pfe, true);
	ret = ret ?: comcerto_pfe_hw_copy_gpi(pfe, true, true);
	ret = ret ?: comcerto_pfe_hw_copy_gpi(pfe, false, true);
	ret = ret ?: comcerto_pfe_hw_check_nocopy(pfe);
#ifdef CONFIG_COMCERTO_PFE_B4_7B
	if (!ret) {
		guard(spinlock_irqsave)(&port->lock);
		port->closing = false;
	}
#endif
#ifdef CONFIG_COMCERTO_PFE_B4_6C
	ret = ret ?: pfe_net_napi_start(port);
#endif
	if (ret) {
		if (comcerto_pfe_hif_was_active(pfe)) {
#ifdef CONFIG_COMCERTO_PFE_B4_7B
			scoped_guard(spinlock_irqsave, &port->lock)
				port->closing = true;
			/* PHY and the netdev queue have never started this cycle. */
			pfe_net_datapath_stop(port, false);
#else
			pfe_net_datapath_stop(port, true);
#endif
		}
		return ret;
	}

#ifdef CONFIG_COMCERTO_PFE_B4_7B
	port->open_count++;
	netdev_info(port->ndev, "%s open %u: %s\n", PFE_NET_PROFILE, port->open_count,
		    port->state == PFE_NET_STOPPED ? "retained rings resumed" : "rings first armed");
	port->state = PFE_NET_ACTIVE;
#endif
	comcerto_pfe_hif_sample(pfe, "net-start");
#ifndef CONFIG_COMCERTO_PFE_B4_6C
	schedule_delayed_work(&port->poll, 1);
	netdev_info(port->ndev, "B4.6b polling armed with %u RX descriptors, budget %u per direction\n",
		    PFE_HIF_RING_COUNT, PFE_POLL_BUDGET);
#endif
	return 0;
}
#endif

static void pfe_net_adjust_link(struct net_device *ndev)
{
	struct pfe_net *port = netdev_priv(ndev);
	struct phy_device *phy = ndev->phydev;
#ifdef CONFIG_COMCERTO_PFE_B4_6B
	pfe_net_datapath_link(port, phy);
	phy_print_status(phy);
#else
	void __iomem *gem = port->pfe->cbus + GEM0;
	u32 cfg = 0;

	if (!phy->link) {
		phy_print_status(phy);
		return;
	}

	switch (phy->speed) {
	case SPEED_10:
		break;
	case SPEED_100:
		cfg = GEM_NCFGR_100;
		break;
	case SPEED_1000:
		cfg = GEM_NCFGR_1000;
		break;
	default:
		goto bad_link;
	}
	if (phy->duplex == DUPLEX_FULL)
		cfg |= GEM_NCFGR_FDX;
	else if (phy->duplex != DUPLEX_HALF)
		goto bad_link;

	if (pfe_net_gem_config(gem, cfg))
		goto bad_link;
	phy_print_status(phy);
	netdev_info(ndev, "GEM NCFGR=%08x, RX/TX disabled\n", readl(gem + GEM_NCFGR));
	return;

bad_link:
	netif_carrier_off(ndev);
	netdev_err(ndev, "cannot configure GEM link at %d Mb/s duplex=%d\n",
		   phy->speed, phy->duplex);
#endif
}

#ifdef CONFIG_COMCERTO_PFE_B4_7C
static void pfe_net_limit_phy_modes(struct phy_device *phy)
{
	phy_remove_link_mode(phy, ETHTOOL_LINK_MODE_10baseT_Half_BIT);
	phy_remove_link_mode(phy, ETHTOOL_LINK_MODE_100baseT_Half_BIT);
	phy_remove_link_mode(phy, ETHTOOL_LINK_MODE_1000baseT_Half_BIT);
	phy_remove_link_mode(phy, ETHTOOL_LINK_MODE_Pause_BIT);
	phy_remove_link_mode(phy, ETHTOOL_LINK_MODE_Asym_Pause_BIT);
}

#ifdef CONFIG_COMCERTO_PFE_B4_7C_1
static int pfe_net_set_link_ksettings(struct net_device *ndev,
				      const struct ethtool_link_ksettings *cmd)
{
	const unsigned long *adv = cmd->link_modes.advertising;
	struct phy_device *phy = ndev->phydev;

	if (!phy)
		return -ENODEV;
	if (cmd->base.autoneg != AUTONEG_ENABLE ||
	    !linkmode_subset(adv, phy->supported) ||
	    (!linkmode_test_bit(ETHTOOL_LINK_MODE_10baseT_Full_BIT, adv) &&
	     !linkmode_test_bit(ETHTOOL_LINK_MODE_100baseT_Full_BIT, adv) &&
	     !linkmode_test_bit(ETHTOOL_LINK_MODE_1000baseT_Full_BIT, adv)))
		return -EINVAL;

	return phy_ethtool_set_link_ksettings(ndev, cmd);
}
#endif

static int pfe_net_set_mac_address(struct net_device *ndev, void *data)
{
	struct pfe_net *port = netdev_priv(ndev);
	void __iomem *gem = port->pfe->cbus + GEM0;
	const struct sockaddr *address = data;
	int ret;

	ret = eth_prepare_mac_addr_change(ndev, data);
	if (ret)
		return ret;
	if (readl(gem + GEM_NCR) != GEM_NCR_MPE)
		return -EIO;

	ret = pfe_net_write_addr(gem, 0, address->sa_data);
	if (ret) {
		if (pfe_net_write_addr(gem, 0, ndev->dev_addr))
			netdev_err(ndev, "GEM station address rollback failed\n");
		return ret;
	}
	eth_commit_mac_addr_change(ndev, data);
	return 0;
}

static netdev_features_t pfe_net_fix_features(struct net_device *ndev,
					      netdev_features_t features)
{
	return features & ~(NETIF_F_SOFT_FEATURES | NETIF_F_SOFT_FEATURES_OFF);
}
#endif

static int pfe_net_open(struct net_device *ndev)
{
	struct pfe_net *port = netdev_priv(ndev);
	struct comcerto_pfe *pfe = port->pfe;
	void __iomem *gem = pfe->cbus + GEM0;
	int ret;

	if (READ_ONCE(pfe->shutting_down))
		return -ESHUTDOWN;
#ifdef CONFIG_COMCERTO_PFE_B4_7B
	switch (port->state) {
	case PFE_NET_NEVER_OPENED:
		ret = comcerto_pfe_hif_verify_idle(pfe);
		break;
	case PFE_NET_STOPPED:
		ret = pfe_net_resume_check(port, comcerto_pfe_hif_verify_closed(pfe));
		break;
	case PFE_NET_RESET_REQUIRED:
		netdev_err(ndev, "%s reopen refused: reset required\n", PFE_NET_PROFILE);
		return -EIO;
	case PFE_NET_ACTIVE:
	default:
		return -EBUSY;
	}
#else
#ifdef CONFIG_COMCERTO_PFE_B4_6B
	if (comcerto_pfe_hif_was_active(pfe)) {
		netdev_err(ndev, "Copy HIF ring reuse after stop requires reset\n");
		return -EBUSY;
	}
#endif
	ret = comcerto_pfe_hif_verify_idle(pfe);
#endif
	if (ret)
		return ret;
	if (readl(gem + GEM_NCR) != GEM_NCR_MPE) {
#ifdef CONFIG_COMCERTO_PFE_B4_7B
		return pfe_net_resume_check(port, -EIO);
#else
		return -EIO;
#endif
	}

	ret = pfe_net_write_addr(gem, 0, ndev->dev_addr);
	if (ret)
		return ret;

	/* The Realtek driver has registered by the time userspace opens eth0. */
	if (!port->phy->drv || port->phy->drv->phy_id != RTL8211E_ID) {
		netdev_err(ndev, "RTL8211E driver is not bound to PHY1\n");
		return -ENODEV;
	}
	ret = phy_connect_direct(ndev, port->phy, pfe_net_adjust_link, port->interface);
	if (ret)
		return ret;

#ifdef CONFIG_COMCERTO_PFE_B4_6B
	ret = pfe_net_datapath_start(port);
	if (ret) {
		phy_disconnect(ndev->phydev);
		return ret;
	}
#endif
#ifdef CONFIG_COMCERTO_PFE_B4_7C_1
	/* The bound PHY retains its link settings across detach/attach. */
	if (!port->phy_modes_limited) {
		mutex_lock(&ndev->phydev->lock);
		pfe_net_limit_phy_modes(ndev->phydev);
		linkmode_clear_bit(ETHTOOL_LINK_MODE_Pause_BIT, ndev->phydev->advertising);
		linkmode_clear_bit(ETHTOOL_LINK_MODE_Asym_Pause_BIT, ndev->phydev->advertising);
		mutex_unlock(&ndev->phydev->lock);
		port->phy_modes_limited = true;
	}
#elif defined(CONFIG_COMCERTO_PFE_B4_7C)
	pfe_net_limit_phy_modes(ndev->phydev);
#endif
	phy_attached_info(ndev->phydev);
	phy_start(ndev->phydev);
	if (!IS_ENABLED(CONFIG_COMCERTO_PFE_B4_6B))
		netif_start_queue(ndev);
	return 0;
}

static int pfe_net_stop(struct net_device *ndev)
{
	struct pfe_net *port = netdev_priv(ndev);
#ifdef CONFIG_COMCERTO_PFE_B4_7B
	int ret;
#endif

#ifdef CONFIG_COMCERTO_PFE_B4_6B
	scoped_guard(spinlock_irqsave, &port->lock) {
		port->closing = true;
		pfe_net_block(port);
		if (IS_ENABLED(CONFIG_COMCERTO_PFE_B4_7C_1))
			netif_carrier_off(ndev);
#ifdef CONFIG_COMCERTO_PFE_B4_6C
		pfe_net_irq_mask(port);
#endif
	}
#endif
	netif_tx_disable(ndev);
#ifdef CONFIG_COMCERTO_PFE_B4_7B
	/* Keep the PHY attached while completing TX already owned by HIF. */
	pfe_net_napi_stop(port);
	ret = pfe_net_datapath_stop(port, true);
#endif
	phy_stop(ndev->phydev);
	phy_disconnect(ndev->phydev);
	netif_carrier_off(ndev);
#ifdef CONFIG_COMCERTO_PFE_B4_7B
	return ret;
#elif defined(CONFIG_COMCERTO_PFE_B4_6B)
#ifdef CONFIG_COMCERTO_PFE_B4_6C
	pfe_net_napi_stop(port);
#else
	cancel_delayed_work_sync(&port->poll);
#endif
	return pfe_net_datapath_stop(port, true);
#else
	return comcerto_pfe_hif_verify_idle(port->pfe);
#endif
}

#ifndef CONFIG_COMCERTO_PFE_B4_6B
static netdev_tx_t pfe_net_reject_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	dev_core_stats_tx_dropped_inc(ndev);
	if (net_ratelimit())
		netdev_warn(ndev, "TX dropped, PFE datapath disabled\n");
	dev_kfree_skb_any_reason(skb, SKB_DROP_REASON_DEV_READY);
	return NETDEV_TX_OK;
}

#endif

static const struct net_device_ops pfe_net_ops = {
	.ndo_open = pfe_net_open,
	.ndo_stop = pfe_net_stop,
#ifdef CONFIG_COMCERTO_PFE_B4_6B
	.ndo_start_xmit = pfe_net_xmit,
	.ndo_get_stats64 = pfe_net_get_stats,
	.ndo_set_rx_mode = pfe_net_set_rx_mode,
#else
	.ndo_start_xmit = pfe_net_reject_xmit,
#endif
#ifdef CONFIG_COMCERTO_PFE_B4_7C
	.ndo_set_mac_address = pfe_net_set_mac_address,
	.ndo_fix_features = pfe_net_fix_features,
#else
	.ndo_set_mac_address = eth_mac_addr,
#endif
	.ndo_validate_addr = eth_validate_addr,
};

static void pfe_net_get_drvinfo(struct net_device *ndev, struct ethtool_drvinfo *info)
{
	strscpy(info->driver, "comcerto-pfe", sizeof(info->driver));
	strscpy(info->bus_info, dev_name(ndev->dev.parent), sizeof(info->bus_info));
}

#ifdef CONFIG_COMCERTO_PFE_B4_7A
static int pfe_net_get_sset_count(struct net_device *ndev, int set)
{
	return set == ETH_SS_STATS ? PFE_STAT_COUNT : -EOPNOTSUPP;
}

static void pfe_net_get_strings(struct net_device *ndev, u32 set, u8 *data)
{
	size_t i;

	if (set == ETH_SS_STATS)
		for (i = 0; i < ARRAY_SIZE(pfe_net_stat_names); i++)
			ethtool_puts(&data, pfe_net_stat_names[i]);
}

static void pfe_net_get_ethtool_stats(struct net_device *ndev, struct ethtool_stats *stats,
				     u64 *data)
{
	struct pfe_net *port = netdev_priv(ndev);

	guard(spinlock_irqsave)(&port->lock);
	memcpy(data, port->measure, sizeof(port->measure));
}
#endif

static const struct ethtool_ops pfe_net_ethtool_ops = {
	.get_drvinfo = pfe_net_get_drvinfo,
	.get_link = ethtool_op_get_link,
	.get_link_ksettings = phy_ethtool_get_link_ksettings,
#ifdef CONFIG_COMCERTO_PFE_B4_7C_1
	.set_link_ksettings = pfe_net_set_link_ksettings,
#endif
#ifdef CONFIG_COMCERTO_PFE_B4_7A
	.get_sset_count = pfe_net_get_sset_count,
	.get_strings = pfe_net_get_strings,
	.get_ethtool_stats = pfe_net_get_ethtool_stats,
#endif
};

static int pfe_net_register_mdio(struct comcerto_pfe *pfe, struct device_node *node)
{
	void __iomem *gem = pfe->cbus + GEM0;
	struct mii_bus *bus;
	int ret;

	/* The PFE parent owns the aperture and has already released SYS. */
	if (readl(gem + GEM_NCR) != 0)
		return -EIO;
	writel(GEM_CONTROL_RGMII, gem + GEM_CONTROL);
	writel(GEM_BASE_CFG, gem + GEM_NCFGR);
	if (readl(gem + GEM_CONTROL) != GEM_CONTROL_RGMII ||
	    readl(gem + GEM_NCFGR) != GEM_BASE_CFG)
		return -EIO;
	writel(GEM_NCR_MPE, gem + GEM_NCR);
	if (readl(gem + GEM_NCR) != GEM_NCR_MPE)
		return -EIO;

	bus = devm_mdiobus_alloc(pfe->dev);
	if (!bus)
		return -ENOMEM;
	bus->name = "Comcerto PFE GEM0 MDIO";
	bus->parent = pfe->dev;
	bus->priv = gem;
	bus->read = comcerto_mdio_read;
	bus->write = comcerto_mdio_write;
	strscpy(bus->id, dev_name(pfe->dev), sizeof(bus->id));

	ret = devm_of_mdiobus_register(pfe->dev, bus, node);
	if (!ret)
		dev_info(pfe->dev, "GEM0 RGMII management enabled, MDC /224 (<= %u Hz)\n",
			 GEM_MDC_MAX_HZ);
	return ret;
}

static void pfe_net_phy_put(void *data)
{
	struct phy_device *phy = data;

	put_device(&phy->mdio.dev);
}

int comcerto_pfe_net_register(struct comcerto_pfe *pfe)
{
	struct device_node *port_node __free(device_node) =
		of_get_child_by_name(pfe->dev->of_node, "ethernet-port");
	struct device_node *mdio_node __free(device_node) = NULL;
	struct device_node *phy_node __free(device_node) = NULL;
	struct net_device *ndev;
	struct pfe_net *port;
	struct phy_device *phy;
	phy_interface_t interface;
	u8 mac[ETH_ALEN];
	int ret;

	if (!port_node)
		return -EINVAL;
	ret = of_get_phy_mode(port_node, &interface);
	if (ret || interface != PHY_INTERFACE_MODE_RGMII_ID)
		return -EINVAL;
	mdio_node = of_get_child_by_name(port_node, "mdio");
	phy_node = of_parse_phandle(port_node, "phy-handle", 0);
	if (!mdio_node || !phy_node || phy_node->parent != mdio_node ||
	    of_mdio_parse_addr(pfe->dev, phy_node) != 1)
		return -EINVAL;

	ret = comcerto_pfe_hif_verify_idle(pfe);
	if (ret)
		return ret;
	ret = pfe_net_register_mdio(pfe, mdio_node);
	if (ret)
		return dev_err_probe(pfe->dev, ret, "cannot register native GEM0 MDIO\n");

	phy = of_phy_find_device(phy_node);
	if (!phy)
		return dev_err_probe(pfe->dev, -ENODEV, "PHY at MDIO address 1 missing\n");
	ret = devm_add_action_or_reset(pfe->dev, pfe_net_phy_put, phy);
	if (ret)
		return ret;
	if (phy->phy_id != RTL8211E_ID)
		return dev_err_probe(pfe->dev, -ENODEV, "unexpected PHY1 id %#08x\n", phy->phy_id);

	ndev = devm_alloc_etherdev(pfe->dev, sizeof(*port));
	if (!ndev)
		return -ENOMEM;
	port = netdev_priv(ndev);
	port->pfe = pfe;
	port->phy = phy;
	port->interface = interface;
	SET_NETDEV_DEV(ndev, pfe->dev);
	ndev->netdev_ops = &pfe_net_ops;
	ndev->ethtool_ops = &pfe_net_ethtool_ops;
#ifdef CONFIG_COMCERTO_PFE_B4_6B
	port->ndev = ndev;
	spin_lock_init(&port->lock);
#ifdef CONFIG_COMCERTO_PFE_B4_6C
	port->irq = platform_get_irq_byname(to_platform_device(pfe->dev), "hif");
	if (port->irq < 0)
		return port->irq;
	if (irq_get_trigger_type(port->irq) != IRQ_TYPE_LEVEL_HIGH)
		return dev_err_probe(pfe->dev, -EINVAL, "Copy HIF IRQ is not level high\n");
	netif_napi_add_weight(ndev, &port->napi, pfe_net_napi_poll, PFE_POLL_BUDGET);
#else
	INIT_DELAYED_WORK(&port->poll, pfe_net_poll);
#endif
	ndev->min_mtu = ETH_MIN_MTU;
	ndev->max_mtu = ETH_DATA_LEN;
	if (IS_ENABLED(CONFIG_COMCERTO_PFE_B4_7C))
		ndev->priv_flags |= IFF_UNICAST_FLT;
#else
	ndev->priv_flags |= IFF_NO_QUEUE;
	ndev->tx_queue_len = 0;
#endif
	netif_carrier_off(ndev);
	netif_dormant_on(ndev);

	ret = of_get_mac_address(port_node, mac);
	if (!ret) {
		eth_hw_addr_set(ndev, mac);
		if (IS_ENABLED(CONFIG_COMCERTO_PFE_B4_7C)) {
			ret = pfe_net_write_addr(pfe->cbus + GEM0, 0, mac);
			if (ret)
				return ret;
		}
	} else if (ret != -ENODEV && ret != -ENOENT && ret != -EOPNOTSUPP) {
		return ret;
	}

	ret = register_netdev(ndev);
	if (ret)
		return ret;
	pfe->netdev = ndev;
	if (!is_valid_ether_addr(ndev->dev_addr))
		netdev_warn(ndev, "NAS MAC unavailable, provision before open\n");
	else if (IS_ENABLED(CONFIG_COMCERTO_PFE_B4_7A))
		netdev_info(ndev, "MAC %pM from device tree\n", ndev->dev_addr);
	netdev_info(ndev, "%s ready: PHY1 ID=%08x rgmii-id, %s\n",
		    IS_ENABLED(CONFIG_COMCERTO_PFE_B4_6B) ? PFE_NET_PROFILE : "B4.6a", phy->phy_id,
		    IS_ENABLED(CONFIG_COMCERTO_PFE_B4_6C) ? "Copy HIF IRQ/NAPI" :
		    IS_ENABLED(CONFIG_COMCERTO_PFE_B4_6B) ? "polled Copy HIF" : "datapath disabled");
	return 0;
}

void comcerto_pfe_net_unregister(struct comcerto_pfe *pfe)
{
	if (!pfe->netdev)
		return;

	unregister_netdev(pfe->netdev);
#ifdef CONFIG_COMCERTO_PFE_B4_7B
	{
		struct pfe_net *port = netdev_priv(pfe->netdev);

		if (port->rmon_sampled)
			pfe_net_gem_sample(port, "before-final-teardown");
	}
#endif
	pfe->netdev = NULL;
	dev_info(pfe->dev, "%s net_device stopped before PFE teardown\n",
		 IS_ENABLED(CONFIG_COMCERTO_PFE_B4_6B) ? PFE_NET_PROFILE : "B4.6a");
}
