/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _COMCERTO_PFE_H
#define _COMCERTO_PFE_H

#include <linux/io.h>
#include <linux/mutex.h>
#include <linux/sizes.h>

/* Fixed DS414j PFE DDR bus addresses equal the physical DDR addresses. */
#define PFE_BMU2_DDR		0x03800000
#define PFE_BMU2_COUNT		3072
#define PFE_DDR_BUF_SHIFT	11
#define PFE_BMU2_BYTES		(PFE_BMU2_COUNT << PFE_DDR_BUF_SHIFT)

#define PFE_TMU_LLM_DDR		0x03fc0000
#define PFE_CLASS_COUNT		6
#define PFE_UTIL_COUNT		1
#define PFE_TMU_COUNT		4
#define PFE_TMU_QUEUES		16
#define PFE_TMU_QUEUE_BYTES	SZ_4K
#define PFE_TMU_LLM_BYTES	(PFE_TMU_COUNT * PFE_TMU_QUEUES * PFE_TMU_QUEUE_BYTES)

#define PFE_CLASS_DDR		0x04000000
#define PFE_CLASS_HASH_BITS	15
#define PFE_CLASS_ENTRY_BYTES	128
#define PFE_CLASS_BYTES		(PFE_CLASS_ENTRY_BYTES << PFE_CLASS_HASH_BITS)

#define PFE_UTIL_FW_DDR		0x03f80000
#define PFE_UTIL_FW_BYTES	SZ_128K
#define PFE_MSP_DDR		0x02c00000

#define PFE_PE_COUNT (PFE_CLASS_COUNT + PFE_TMU_COUNT + PFE_UTIL_COUNT)

struct pfe_pe_status {
	u32 state;
	u32 activity;
	u32 rx;
	u32 tx;
	u32 drop;
};

#define PFE_HIF_RING_COUNT	64
#define PFE_HIF_BD_LAST_FRAME	BIT(18)
#define PFE_HIF_BD_PKT_XFER	BIT(24)
#define PFE_HIF_HEADER_BYTES	6
#ifdef CONFIG_COMCERTO_PFE_B4_6C
#define PFE_NET_COMPAT		"synology,ds414j-pfe-b4.6c"
#else
#define PFE_NET_COMPAT		"synology,ds414j-pfe-b4.6a"
#endif

#if defined(CONFIG_COMCERTO_PFE_B4_7C_1)
#define PFE_NET_PROFILE		"B4.7c.1"
#elif defined(CONFIG_COMCERTO_PFE_B4_7C)
#define PFE_NET_PROFILE		"B4.7c"
#elif defined(CONFIG_COMCERTO_PFE_B4_7B)
#define PFE_NET_PROFILE		"B4.7b"
#elif defined(CONFIG_COMCERTO_PFE_B4_7A)
#define PFE_NET_PROFILE		"B4.7a"
#else
#define PFE_NET_PROFILE		(IS_ENABLED(CONFIG_COMCERTO_PFE_B4_6C) ? "B4.6c" : "B4.6b")
#endif
#define PFE_HIF_IRQ_SUMMARY	BIT(0)
#define PFE_HIF_IRQ_RX_PKT	BIT(2)
#define PFE_HIF_IRQ_TX_PKT	BIT(4)
#define PFE_HIF_RX_SENTINEL	0xd3

struct pfe_hif_frame {
	const u8 *buffer;
	size_t capacity;
	const u8 *data;
	size_t len;
	u32 ctrl;
	u32 status;
	u8 port;
};

struct pfe_gem_loopback {
	int saved_bmcr;
	bool phy_touched;
	bool gem_touched;
};

struct pfe_hif;
struct regmap;
struct net_device;
struct sk_buff;

struct comcerto_pfe {
	struct device *dev;
	struct regmap *clkrst;
	void __iomem *cbus;
	void __iomem *class_table;
	void __iomem *tmu_llm;
	struct pfe_hif *hif;
	struct net_device *netdev;
	bool pe_start_attempted;
	bool pe_stopped;
	struct mutex copy_lock;
	bool copy_test_attempted;
	bool shutting_down;
	bool copy_stop_failed;
};

int comcerto_pfe_hw_check_isolated(struct comcerto_pfe *pfe);
int comcerto_pfe_hw_check_nocopy(struct comcerto_pfe *pfe);
int comcerto_pfe_hw_check_stopped(struct comcerto_pfe *pfe);
int comcerto_pfe_hw_check_quiescent(struct comcerto_pfe *pfe);
int comcerto_pfe_hw_configure(struct comcerto_pfe *pfe);
int comcerto_pfe_hw_check_pools(struct comcerto_pfe *pfe);
int comcerto_pfe_hw_check_pe(struct comcerto_pfe *pfe, bool running);
int comcerto_pfe_hw_enable_pe(struct comcerto_pfe *pfe);
int comcerto_pfe_hw_disable_pe(struct comcerto_pfe *pfe);
int comcerto_pfe_hw_disable_bmu(struct comcerto_pfe *pfe);
int comcerto_pfe_hw_observe_pools(struct comcerto_pfe *pfe, bool expect_full);
int comcerto_pfe_load_firmware(struct comcerto_pfe *pfe);
void comcerto_pfe_fw_sample_status(struct comcerto_pfe *pfe,
				  struct pfe_pe_status *status, const char *phase);
int comcerto_pfe_hw_wait_pools(struct comcerto_pfe *pfe);
bool comcerto_pfe_hw_pools_full(struct comcerto_pfe *pfe);
int comcerto_pfe_hw_copy_schedulers(struct comcerto_pfe *pfe, bool enable);
int comcerto_pfe_hw_copy_gpi(struct comcerto_pfe *pfe, bool host, bool enable);
int comcerto_pfe_gem_prepare_loopback(struct comcerto_pfe *pfe,
				     struct pfe_gem_loopback *loopback);
int comcerto_pfe_gem_enable(struct comcerto_pfe *pfe, bool rx, bool tx);
int comcerto_pfe_gem_restore(struct comcerto_pfe *pfe, struct pfe_gem_loopback *loopback);
u32 comcerto_pfe_gem_sample(struct comcerto_pfe *pfe, const char *phase);
int comcerto_pfe_net_register(struct comcerto_pfe *pfe);
void comcerto_pfe_net_unregister(struct comcerto_pfe *pfe);
int comcerto_pfe_copy_test(struct comcerto_pfe *pfe);
bool comcerto_pfe_hif_was_active(struct comcerto_pfe *pfe);
int comcerto_pfe_hif_verify_closed(struct comcerto_pfe *pfe);
bool comcerto_pfe_hif_tx_ready(struct comcerto_pfe *pfe);
bool comcerto_pfe_hif_rx_ready(struct comcerto_pfe *pfe);
unsigned int comcerto_pfe_hif_rx_ready_count(struct comcerto_pfe *pfe);
u32 comcerto_pfe_hif_irq_status(struct comcerto_pfe *pfe);
void comcerto_pfe_hif_irq_ack(struct comcerto_pfe *pfe, u32 status);
int comcerto_pfe_hif_irq_set(struct comcerto_pfe *pfe, bool enable);
int comcerto_pfe_hif_arm_rx(struct comcerto_pfe *pfe, unsigned int count);
int comcerto_pfe_hif_resume_rx(struct comcerto_pfe *pfe);
int comcerto_pfe_hif_stop_tx(struct comcerto_pfe *pfe);
int comcerto_pfe_hif_stop_rx(struct comcerto_pfe *pfe);
int comcerto_pfe_hif_tx_submit(struct comcerto_pfe *pfe, u8 port,
			       const void *data, size_t len);
bool comcerto_pfe_hif_ether_len_valid(const void *data, size_t len);
int comcerto_pfe_hif_tx_skb(struct comcerto_pfe *pfe, const struct sk_buff *skb);
unsigned int comcerto_pfe_hif_tx_pending(struct comcerto_pfe *pfe);
int comcerto_pfe_hif_tx_complete(struct comcerto_pfe *pfe, unsigned int *bytes);
int comcerto_pfe_hif_rx_peek(struct comcerto_pfe *pfe, struct pfe_hif_frame *frame);
int comcerto_pfe_hif_rx_recycle(struct comcerto_pfe *pfe);
void comcerto_pfe_hif_sample(struct comcerto_pfe *pfe, const char *phase);
int comcerto_pfe_hif_verify_idle(struct comcerto_pfe *pfe);
int comcerto_pfe_hif_detach(struct comcerto_pfe *pfe);
int comcerto_pfe_pe_start(struct comcerto_pfe *pfe);
void comcerto_pfe_pe_stop(struct comcerto_pfe *pfe);
int comcerto_pfe_hif_prepare(struct comcerto_pfe *pfe);
void comcerto_pfe_hif_release(struct comcerto_pfe *pfe);

#endif
