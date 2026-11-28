// SPDX-License-Identifier: GPL-2.0-only

#include <linux/delay.h>
#include <linux/device.h>

#include "pfe.h"

#define PE_STATE_LOADED		0x2a2a2a2a	/* "****" */
#define PE_STATE_RUN		0x72756e20	/* "run " */
#define UTIL_STATE_RUN		0x52554e20	/* "RUN " */
#define PE_START_SAMPLE_MS	100
#define PE_STOP_SAMPLE_MS	50

static int pfe_pe_check_run(struct comcerto_pfe *pfe,
			    const struct pfe_pe_status *status)
{
	unsigned int i;
	u32 run;

	for (i = 0; i < PFE_PE_COUNT; i++) {
		run = i < PFE_CLASS_COUNT + PFE_TMU_COUNT ? PE_STATE_RUN : UTIL_STATE_RUN;
		if (status[i].state != run)
			return dev_err_probe(pfe->dev, -EIO,
					     "PE %u state=%08x, expected %08x\n",
					     i, status[i].state, run);
	}
	return 0;
}

static int pfe_pe_check_isolation(struct comcerto_pfe *pfe)
{
	int ret;

	ret = comcerto_pfe_hif_verify_idle(pfe);
	if (ret)
		return ret;
	dev_info(pfe->dev, "B4.5a HIF isolated, 128 descriptors unchanged and OWN=0\n");
	return 0;
}

static int pfe_pe_check_running(struct comcerto_pfe *pfe,
				const struct pfe_pe_status *status)
{
	int ret;

	ret = comcerto_pfe_hw_check_pe(pfe, true);
	if (ret)
		return ret;
	ret = pfe_pe_check_isolation(pfe);
	if (ret)
		return ret;
	ret = comcerto_pfe_hw_observe_pools(pfe, true);
	if (ret)
		return ret;
	return pfe_pe_check_run(pfe, status);
}

int comcerto_pfe_pe_start(struct comcerto_pfe *pfe)
{
	struct pfe_pe_status first[PFE_PE_COUNT], second[PFE_PE_COUNT];
	unsigned int i, moving = 0;
	int ret;

	ret = comcerto_pfe_hw_check_stopped(pfe);
	if (ret)
		return ret;
	ret = pfe_pe_check_isolation(pfe);
	if (ret)
		return ret;
	ret = comcerto_pfe_hw_check_pe(pfe, false);
	if (ret)
		return ret;
	comcerto_pfe_hw_observe_pools(pfe, false);

	comcerto_pfe_fw_sample_status(pfe, first, "before");
	for (i = 0; i < ARRAY_SIZE(first); i++) {
		if (first[i].state != PE_STATE_LOADED || first[i].activity ||
		    first[i].rx || first[i].tx || first[i].drop)
			return dev_err_probe(pfe->dev, -EIO, "PE %u loaded status mismatch\n", i);
	}

	pfe->pe_start_attempted = true;
	ret = comcerto_pfe_hw_enable_pe(pfe);
	if (ret)
		return ret;

	msleep(PE_START_SAMPLE_MS);
	comcerto_pfe_fw_sample_status(pfe, first, "running-1");
	ret = pfe_pe_check_running(pfe, first);
	if (ret)
		return ret;

	msleep(PE_START_SAMPLE_MS);
	comcerto_pfe_fw_sample_status(pfe, second, "running-2");
	ret = pfe_pe_check_running(pfe, second);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(first); i++)
		if (first[i].activity != second[i].activity)
			moving++;
	dev_info(pfe->dev, "B4.5a activity counter changed between running samples on %u/%u PE\n",
		 moving, PFE_PE_COUNT);
	return 0;
}

static int pfe_pe_stop(struct comcerto_pfe *pfe)
{
	struct pfe_pe_status first[PFE_PE_COUNT], second[PFE_PE_COUNT];
	unsigned int i;
	int ret;

	comcerto_pfe_fw_sample_status(pfe, first, "pre-stop");
	/* Disable upstream PEs first and keep the pools on for their consumers. */
	ret = comcerto_pfe_hw_disable_pe(pfe);
	if (ret)
		return ret;

	msleep(PE_STOP_SAMPLE_MS);
	comcerto_pfe_fw_sample_status(pfe, first, "stopped-1");
	msleep(PE_STOP_SAMPLE_MS);
	comcerto_pfe_fw_sample_status(pfe, second, "stopped-2");
	for (i = 0; i < ARRAY_SIZE(first); i++) {
		if (second[i].state == U32_MAX || memcmp(&first[i], &second[i], sizeof(first[i])))
			return dev_err_probe(pfe->dev, -EIO,
					     "PE %u status inaccessible or changed after disable\n", i);
	}

	ret = comcerto_pfe_hw_check_pe(pfe, false);
	if (ret)
		return ret;
	if (IS_ENABLED(CONFIG_COMCERTO_PFE_HIF_ACTIVE) && pfe->copy_stop_failed)
		return -EIO;
	if (IS_ENABLED(CONFIG_COMCERTO_PFE_HIF_ACTIVE) && comcerto_pfe_hif_was_active(pfe))
		ret = comcerto_pfe_hif_verify_closed(pfe);
	else
		ret = pfe_pe_check_isolation(pfe);
	if (ret)
		return ret;
	ret = comcerto_pfe_hw_observe_pools(pfe, true);
	if (ret)
		return ret;
	ret = comcerto_pfe_hw_disable_bmu(pfe);
	if (ret)
		return ret;
	ret = comcerto_pfe_hw_check_stopped(pfe);
	if (ret)
		return ret;
	comcerto_pfe_hw_observe_pools(pfe, false);

	if (IS_ENABLED(CONFIG_COMCERTO_PFE_HIF_ACTIVE) && comcerto_pfe_hif_was_active(pfe))
		return 0;
	return comcerto_pfe_hif_detach(pfe);
}

void comcerto_pfe_pe_stop(struct comcerto_pfe *pfe)
{
	int ret;

	if (pfe->pe_stopped)
		return;

	ret = pfe_pe_stop(pfe);
	if (ret) {
		dev_crit(pfe->dev, "B4.5a shutdown unconfirmed (%d), DMA retained, cold power cycle required\n",
			 ret);
		return;
	}

	/* Observed quiescence is not proof of completed bus transactions. */
	pfe->pe_stopped = true;
	if (IS_ENABLED(CONFIG_COMCERTO_PFE_HIF_ACTIVE) && comcerto_pfe_hif_was_active(pfe))
		dev_info(pfe->dev,
			 "%s shutdown PASS: Copy, PE and BMU disabled; BDP and DMA retained until reset\n",
			 IS_ENABLED(CONFIG_COMCERTO_PFE_B4_6B) ? PFE_NET_PROFILE : "B4.5b");
	else
		dev_info(pfe->dev, "B4.5a shutdown PASS: PE and BMU disabled, HIF detached, DMA retained until reset\n");
}
