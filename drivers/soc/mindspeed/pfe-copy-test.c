// SPDX-License-Identifier: GPL-2.0-only

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/if_ether.h>
#include <linux/iopoll.h>

#include "pfe.h"

#define COPY_TEST_TIMEOUT_US	250000

/* Ethernet ARP request, including a recognizable, fixed 18-byte pad. */
static const u8 copy_test_frame[ETH_ZLEN] = {
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x02, 0, 0, 0, 0, 1, 0x08, 0x06,
	0, 1, 0x08, 0, 6, 4, 0, 1, 0x02, 0, 0, 0, 0, 1, 192, 0, 2, 1,
	0, 0, 0, 0, 0, 0, 192, 0, 2, 2,
	0x44, 0x53, 0x34, 0x31, 0x34, 0x6a, 0x2d, 0x50, 0x46,
	0x45, 0x2d, 0x43, 0x4f, 0x50, 0x59, 0xa5, 0x5a, 0x01,
};

static void pfe_copy_dump_rx(struct comcerto_pfe *pfe, const struct pfe_hif_frame *frame)
{
	size_t expected = sizeof(copy_test_frame);
	size_t accounted = PFE_HIF_HEADER_BYTES + frame->len;
	size_t common = min(frame->len, expected);
	size_t end = min(frame->capacity, PFE_HIF_HEADER_BYTES + max(frame->len, expected) + 8);
	size_t i, matched = 0, sentinel = 0;

	print_hex_dump(KERN_INFO, "B4.5b.1 RX HIF: ", DUMP_PREFIX_OFFSET,
		       16, 1, frame->buffer, accounted, false);

	/* The separate trailer is a DMA buffer observation outside the frame. */
	if (end > accounted) {
		dev_info(pfe->dev, "B4.5b.1 RX outside reported frame: buffer offset=%zu bytes=%zu\n",
			 accounted, end - accounted);
		print_hex_dump(KERN_INFO, "B4.5b.1 RX outside: ", DUMP_PREFIX_OFFSET,
			       16, 1, frame->buffer + accounted, end - accounted, false);
	}

	for (i = 0; i < common; i++) {
		if (frame->data[i] != copy_test_frame[i])
			break;
	}
	dev_info(pfe->dev, "B4.5b.1 RX Ethernet prefix match=%zu/%zu reported=%zu expected=%zu\n",
		 i, common, frame->len, expected);
	if (i < common)
		dev_info(pfe->dev, "B4.5b.1 first content difference at Ethernet offset %zu: TX=%02x RX=%02x\n",
			 i, copy_test_frame[i], frame->data[i]);
	else if (frame->len < expected)
		dev_info(pfe->dev, "B4.5b.1 first missing reported Ethernet byte at offset %zu: TX=%02x\n",
			 i, copy_test_frame[i]);
	else if (frame->len > expected)
		dev_info(pfe->dev, "B4.5b.1 first extra reported Ethernet byte at offset %zu: RX=%02x\n",
			 i, frame->data[i]);

	if (frame->len < expected && PFE_HIF_HEADER_BYTES + expected <= frame->capacity) {
		for (i = frame->len; i < expected; i++) {
			matched += frame->data[i] == copy_test_frame[i];
			sentinel += frame->data[i] == PFE_HIF_RX_SENTINEL;
		}
		dev_info(pfe->dev, "B4.5b.1 RX unreported suffix: %zu/%zu TX bytes, %zu/%zu sentinel bytes\n",
			 matched, expected - frame->len, sentinel, expected - frame->len);
	}
}

static int pfe_copy_transfer(struct comcerto_pfe *pfe)
{
	struct pfe_hif_frame frame;
	int ret, poll;

	ret = comcerto_pfe_hif_tx_submit(pfe, 0, copy_test_frame, sizeof(copy_test_frame));
	if (ret)
		return dev_err_probe(pfe->dev, ret, "B4.5b TX submit failed\n");

	poll = read_poll_timeout(comcerto_pfe_hif_tx_complete, ret, ret != -EAGAIN,
				 500, COPY_TEST_TIMEOUT_US, false, pfe, NULL);
	if (poll || ret)
		return dev_err_probe(pfe->dev, poll ?: ret, "B4.5b TX ownership timeout or error\n");
	dev_info(pfe->dev, "B4.5b TX-DMA PASS: submitted BD returned to CPU\n");
	comcerto_pfe_hif_sample(pfe, "tx-complete");

	poll = read_poll_timeout(comcerto_pfe_hif_rx_peek, ret, ret != -EAGAIN,
				 500, COPY_TEST_TIMEOUT_US, false, pfe, &frame);
	if (poll || ret)
		return dev_err_probe(pfe->dev, poll ?: ret, "B4.5b RX ownership timeout or error\n");

	dev_info(pfe->dev, "B4.5b RX-DMA PASS: CTRL=%08x STATUS=%08x port=%u frame=%zu\n",
		 frame.ctrl, frame.status, frame.port, frame.len);
	comcerto_pfe_hif_sample(pfe, "rx-complete");
	if (IS_ENABLED(CONFIG_COMCERTO_PFE_B4_5B_1))
		pfe_copy_dump_rx(pfe, &frame);
	if (frame.port || frame.len != sizeof(copy_test_frame) ||
	    memcmp(frame.data, copy_test_frame, sizeof(copy_test_frame)))
		return dev_err_probe(pfe->dev, -EBADMSG, "B4.5b returned frame mismatch\n");

	ret = comcerto_pfe_hif_rx_recycle(pfe);
	if (ret)
		return ret;
	msleep(20);
	if (comcerto_pfe_hif_rx_peek(pfe, &frame) != -EAGAIN)
		return dev_err_probe(pfe->dev, -EIO, "B4.5b unexpected second RX completion\n");

	dev_info(pfe->dev, "B4.5b LOOPBACK PASS: port 0 and all 60 Ethernet bytes match\n");
	return 0;
}

static int pfe_copy_close(struct comcerto_pfe *pfe, struct pfe_gem_loopback *loopback,
			  bool gem_started)
{
	int error = 0, ret;

	if (gem_started) {
		ret = comcerto_pfe_gem_enable(pfe, false, true);
		error = ret ?: error;
	}
	if (comcerto_pfe_hif_was_active(pfe)) {
		ret = comcerto_pfe_hif_stop_tx(pfe);
		error = ret ?: error;

		/* Leave the consumers enabled during the bounded pool observation. */
		ret = comcerto_pfe_hw_wait_pools(pfe);
		error = ret ?: error;

		ret = comcerto_pfe_gem_enable(pfe, false, false);
		error = ret ?: error;
		ret = comcerto_pfe_hw_copy_gpi(pfe, false, false);
		error = ret ?: error;
		ret = comcerto_pfe_hw_copy_schedulers(pfe, false);
		error = ret ?: error;
		ret = comcerto_pfe_hw_copy_gpi(pfe, true, false);
		error = ret ?: error;
		ret = comcerto_pfe_hif_stop_rx(pfe);
		error = ret ?: error;
	}

	ret = comcerto_pfe_gem_restore(pfe, loopback);
	error = ret ?: error;
	if (!comcerto_pfe_hif_was_active(pfe))
		return error;

	ret = comcerto_pfe_hif_verify_closed(pfe);
	error = ret ?: error;
	ret = comcerto_pfe_hw_observe_pools(pfe, true);
	if (!ret)
		dev_info(pfe->dev, "B4.5b BMU PASS: both pools full after stopping Copy interfaces\n");
	error = ret ?: error;
	if (!error)
		dev_info(pfe->dev, "B4.5b STOP PASS: Copy engines disabled and stable, DMA retained\n");
	return error;
}

int comcerto_pfe_copy_test(struct comcerto_pfe *pfe)
{
	struct pfe_pe_status status[PFE_PE_COUNT];
	struct pfe_gem_loopback loopback = {};
	bool gem_started = false;
	u32 tx_before, tx_after;
	int ret, close_ret;

	ret = comcerto_pfe_hif_verify_idle(pfe);
	ret = ret ?: comcerto_pfe_hw_check_pe(pfe, true);
	ret = ret ?: comcerto_pfe_hw_observe_pools(pfe, true);
	if (ret)
		return ret;

	comcerto_pfe_fw_sample_status(pfe, status, "copy-before");
	comcerto_pfe_hif_sample(pfe, "before");
	ret = comcerto_pfe_gem_prepare_loopback(pfe, &loopback);
	if (ret)
		goto close;
	tx_before = comcerto_pfe_gem_sample(pfe, "before");
	ret = comcerto_pfe_hif_arm_rx(pfe, 2);
	ret = ret ?: comcerto_pfe_hw_copy_schedulers(pfe, true);
	ret = ret ?: comcerto_pfe_hw_copy_gpi(pfe, true, true);
	ret = ret ?: comcerto_pfe_hw_copy_gpi(pfe, false, true);
	ret = ret ?: comcerto_pfe_hw_check_nocopy(pfe);
	if (ret)
		goto close;
	gem_started = true;
	ret = comcerto_pfe_gem_enable(pfe, true, true);
	if (!ret)
		ret = pfe_copy_transfer(pfe);

	tx_after = comcerto_pfe_gem_sample(pfe, "after");
	if (!tx_before && tx_after == 1)
		dev_info(pfe->dev, "B4.5b GEM-TX PASS: one frame counted on the isolated MAC\n");
	comcerto_pfe_hif_sample(pfe, "after");
close:
	close_ret = pfe_copy_close(pfe, &loopback, gem_started);
	pfe->copy_stop_failed = !!close_ret;
	comcerto_pfe_fw_sample_status(pfe, status, "copy-after");

	if (ret || close_ret)
		return dev_err_probe(pfe->dev, ret ?: close_ret,
				     "B4.5b test failed (transfer=%d stop=%d), cold power cycle required\n",
				     ret, close_ret);
	dev_info(pfe->dev, "B4.5b PASS: one polled Copy HIF round trip verified\n");
	return 0;
}
