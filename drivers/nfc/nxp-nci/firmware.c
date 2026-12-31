// SPDX-License-Identifier: GPL-2.0-only
/*
 * Generic driver for NXP NCI NFC chips
 *
 * Copyright (C) 2014  NXP Semiconductors  All rights reserved.
 *
 * Author: Clément Perrochaud <clement.perrochaud@nxp.com>
 *
 * Derived from PN544 device driver:
 * Copyright (C) 2012  Intel Corporation. All rights reserved.
 */

#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/nfc.h>
#include <linux/unaligned.h>

#include "nxp-nci.h"

/* Crypto operations can take up to 30 seconds */
#define NXP_NCI_FW_ANSWER_TIMEOUT	msecs_to_jiffies(30000)

#define NXP_NCI_FW_CMD_RESET		0xF0
#define NXP_NCI_FW_CMD_GETVERSION	0xF1
#define NXP_NCI_FW_CMD_CHECKINTEGRITY	0xE0
#define NXP_NCI_FW_CMD_WRITE		0xC0
#define NXP_NCI_FW_CMD_READ		0xA2
#define NXP_NCI_FW_CMD_GETSESSIONSTATE	0xF2
#define NXP_NCI_FW_CMD_LOG		0xA7
#define NXP_NCI_FW_CMD_FORCE		0xD0
#define NXP_NCI_FW_CMD_GET_DIE_ID	0xF4

#define NXP_NCI_FW_CHUNK_FLAG	0x0400
#define NXP_NCI_FW_CHUNK_FLAG_SN220	0x2000

#define NXP_NCI_FW_RESULT_OK				0x00
#define NXP_NCI_FW_RESULT_INVALID_ADDR			0x01
#define NXP_NCI_FW_RESULT_GENERIC_ERROR			0x02
#define NXP_NCI_FW_RESULT_UNKNOWN_CMD			0x0B
#define NXP_NCI_FW_RESULT_ABORTED_CMD			0x0C
#define NXP_NCI_FW_RESULT_PLL_ERROR			0x0D
#define NXP_NCI_FW_RESULT_ADDR_RANGE_OFL_ERROR		0x1E
#define NXP_NCI_FW_RESULT_BUFFER_OFL_ERROR		0x1F
#define NXP_NCI_FW_RESULT_MEM_BSY			0x20
#define NXP_NCI_FW_RESULT_SIGNATURE_ERROR		0x21
#define NXP_NCI_FW_RESULT_FIRMWARE_VERSION_ERROR	0x24
#define NXP_NCI_FW_RESULT_PROTOCOL_ERROR		0x28
#define NXP_NCI_FW_RESULT_SFWU_DEGRADED			0x2A
#define NXP_NCI_FW_RESULT_PH_STATUS_FIRST_CHUNK		0x2D
#define NXP_NCI_FW_RESULT_PH_STATUS_NEXT_CHUNK		0x2E
#define NXP_NCI_FW_RESULT_PH_STATUS_INTERNAL_ERROR_5	0xC5

void nxp_nci_fw_work_complete(struct nxp_nci_info *info, int result)
{
	struct nxp_nci_fw_info *fw_info = &info->fw_info;
	int r;

	if (info->phy_ops->set_mode) {
		r = info->phy_ops->set_mode(info->phy_id, NXP_NCI_MODE_COLD);
		if (r < 0 && result == 0)
			result = -r;
	}

	info->mode = NXP_NCI_MODE_COLD;

	if (fw_info->fw) {
		release_firmware(fw_info->fw);
		fw_info->fw = NULL;
	}

	nfc_fw_download_done(info->ndev->nfc_dev, fw_info->name, (u32) -result);
}

/* crc_ccitt cannot be used since it is computed MSB first and not LSB first */
static u16 nxp_nci_fw_crc(u8 const *buffer, size_t len)
{
	u16 crc = 0xffff;

	while (len--) {
		crc = ((crc >> 8) | (crc << 8)) ^ *buffer++;
		crc ^= (crc & 0xff) >> 4;
		crc ^= (crc & 0xff) << 12;
		crc ^= (crc & 0xff) << 5;
	}

	return crc;
}

static int nxp_nci_fw_send_chunk(struct nxp_nci_info *info)
{
	struct nxp_nci_fw_info *fw_info = &info->fw_info;
	u16 header, crc;
	struct sk_buff *skb;
	size_t chunk_len;
	size_t remaining_len;
	int r;

	skb = nci_skb_alloc(info->ndev, info->max_payload, GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	chunk_len = info->max_payload - NXP_NCI_FW_HDR_LEN - NXP_NCI_FW_CRC_LEN;
	remaining_len = fw_info->frame_size - fw_info->written;

	if (remaining_len > chunk_len) {
		header = info->max_payload > 0xff ?
			 NXP_NCI_FW_CHUNK_FLAG_SN220 : NXP_NCI_FW_CHUNK_FLAG;
	} else {
		chunk_len = remaining_len;
		header = 0x0000;
	}

	header |= chunk_len & NXP_NCI_FW_FRAME_LEN_MASK;
	put_unaligned_be16(header, skb_put(skb, NXP_NCI_FW_HDR_LEN));

	skb_put_data(skb, fw_info->data + fw_info->written, chunk_len);

	crc = nxp_nci_fw_crc(skb->data, chunk_len + NXP_NCI_FW_HDR_LEN);
	put_unaligned_be16(crc, skb_put(skb, NXP_NCI_FW_CRC_LEN));

	r = info->phy_ops->write(info->phy_id, skb);
	if (r >= 0)
		r = chunk_len;

	kfree_skb(skb);

	return r;
}

static int nxp_nci_fw_send(struct nxp_nci_info *info)
{
	struct nxp_nci_fw_info *fw_info = &info->fw_info;
	long completion_rc;
	int r;

	reinit_completion(&fw_info->cmd_completion);

	if (fw_info->written == 0) {
		fw_info->frame_size = get_unaligned_be16(fw_info->data) &
				      NXP_NCI_FW_FRAME_LEN_MASK;
		fw_info->data += NXP_NCI_FW_HDR_LEN;
		fw_info->size -= NXP_NCI_FW_HDR_LEN;
	}

	if (fw_info->frame_size > fw_info->size)
		return -EMSGSIZE;

	r = nxp_nci_fw_send_chunk(info);
	if (r < 0)
		return r;

	fw_info->written += r;

	if (*fw_info->data == NXP_NCI_FW_CMD_RESET) {
		fw_info->cmd_result = 0;
		if (fw_info->fw)
			schedule_work(&fw_info->work);
	} else {
		/*
		 * The IRQ thread needs info_lock to read the response frame.
		 * Release it while waiting, or every firmware frame times out.
		 */
		mutex_unlock(&info->info_lock);
		completion_rc = wait_for_completion_interruptible_timeout(
			&fw_info->cmd_completion, NXP_NCI_FW_ANSWER_TIMEOUT);
		mutex_lock(&info->info_lock);
		if (completion_rc == 0)
			return -ETIMEDOUT;
	}

	return 0;
}

void nxp_nci_fw_work(struct work_struct *work)
{
	struct nxp_nci_info *info;
	struct nxp_nci_fw_info *fw_info;
	int r;

	fw_info = container_of(work, struct nxp_nci_fw_info, work);
	info = container_of(fw_info, struct nxp_nci_info, fw_info);

	mutex_lock(&info->info_lock);

	r = fw_info->cmd_result;
	if (r < 0)
		goto exit_work;

	if (fw_info->written == fw_info->frame_size) {
		fw_info->data += fw_info->frame_size;
		fw_info->size -= fw_info->frame_size;
		fw_info->written = 0;
	}

	if (fw_info->size > 0)
		r = nxp_nci_fw_send(info);

exit_work:
	if (r < 0 || fw_info->size == 0)
		nxp_nci_fw_work_complete(info, r);
	mutex_unlock(&info->info_lock);
}

static int nxp_nci_fw_write_raw(struct nxp_nci_info *info, const u8 *data,
				size_t len)
{
	struct sk_buff *skb;
	int r;

	skb = alloc_skb(len, GFP_KERNEL);
	if (!skb)
		return -ENOMEM;
	skb_put_data(skb, data, len);

	r = info->phy_ops->write(info->phy_id, skb);
	kfree_skb(skb);
	return r;
}

static int nxp_nci_fw_write_wait(struct nxp_nci_info *info, const u8 *data,
				 size_t len, struct sk_buff **rsp,
				 unsigned int timeout_ms)
{
	int r;

	reinit_completion(&info->dl_rsp_done);
	info->dl_rsp_skb = NULL;
	info->dl_rsp_wait = true;

	r = nxp_nci_fw_write_raw(info, data, len);
	if (r < 0) {
		info->dl_rsp_wait = false;
		return r;
	}

	if (!wait_for_completion_timeout(&info->dl_rsp_done,
					 msecs_to_jiffies(timeout_ms))) {
		info->dl_rsp_wait = false;
		return -ETIMEDOUT;
	}

	*rsp = info->dl_rsp_skb;
	info->dl_rsp_skb = NULL;
	return 0;
}

static int nxp_nci_fw_enter_dl(struct nxp_nci_info *info)
{
	/* NXP CORE_SET_CONFIG A0 07 = 0: VEN_CFG low before download reset. */
	static const u8 ven_cfg_low[] = {
		0x20, 0x02, 0x05, 0x01, 0xa0, 0x07, 0x01, 0x00
	};
	/* NCI CORE_RESET_CMD, reset type 0x80: enter firmware download mode. */
	static const u8 reset[] = { 0x20, 0x00, 0x01, 0x80 };
	/* Stock phDnldNfc sequence starts with F2 then F1. */
	static const u8 cmd_f2[] = { 0x00, 0x04, 0xf2, 0x00, 0x00, 0x00, 0xf5, 0x33 };
	static const u8 cmd_f1[] = { 0x00, 0x04, 0xf1, 0x00, 0x00, 0x00, 0x6e, 0xef };
	struct sk_buff *rsp;
	int r;

	/*
	 * Match the stock nq-nci power sequence: VEN low, VEN high, then
	 * wait 50 ms before talking NCI to the controller.
	 */
	r = info->phy_ops->set_mode(info->phy_id, NXP_NCI_MODE_COLD);
	if (r < 0)
		return r;
	info->mode = NXP_NCI_MODE_COLD;
	msleep(20);

	r = info->phy_ops->set_mode(info->phy_id, NXP_NCI_MODE_NCI);
	if (r < 0)
		return r;
	info->mode = NXP_NCI_MODE_NCI;
	msleep(50);

	/*
	 * Stock SN220 HAL (NFCC_DWNLD_WITH_NCI_CMD) does not reset/init the
	 * NCI core again here: it sends VEN_CFG low and CORE_RESET type 0x80
	 * through the normal NCI path and waits for each response.
	 */
	r = nxp_nci_fw_write_wait(info, ven_cfg_low, sizeof(ven_cfg_low),
				   &rsp, 1000);
	if (r < 0) {
		dev_err(info->pdev, "SN220 VEN_CFG low failed: %d\n", r);
		return r;
	}
	if (rsp) {
		dev_info(info->pdev, "SN220 VEN_CFG rsp %*ph\n",
			 rsp->len, rsp->data);
		kfree_skb(rsp);
	}

	r = nxp_nci_fw_write_wait(info, reset, sizeof(reset), &rsp, 1000);
	if (r < 0) {
		dev_err(info->pdev, "SN220 download reset failed: %d\n", r);
		return r;
	}
	if (rsp) {
		dev_info(info->pdev, "SN220 download reset rsp %*ph\n",
			 rsp->len, rsp->data);
		kfree_skb(rsp);
	}

	r = info->phy_ops->set_mode(info->phy_id, NXP_NCI_MODE_FW);
	if (r < 0)
		return r;
	info->mode = NXP_NCI_MODE_FW;

	r = nxp_nci_fw_write_wait(info, cmd_f2, sizeof(cmd_f2), &rsp, 1000);
	if (r < 0) {
		dev_err(info->pdev, "SN220 F2 query failed: %d\n", r);
		return r;
	}
	if (rsp) {
		dev_info(info->pdev, "SN220 F2 rsp %*ph\n",
			 rsp->len, rsp->data);
		kfree_skb(rsp);
	}

	r = nxp_nci_fw_write_wait(info, cmd_f1, sizeof(cmd_f1), &rsp, 1000);
	if (r < 0) {
		dev_err(info->pdev, "SN220 F1 query failed: %d\n", r);
		return r;
	}
	if (rsp) {
		dev_info(info->pdev, "SN220 F1 rsp %*ph\n",
			 rsp->len, rsp->data);
		kfree_skb(rsp);
	}

	msleep(10);
	return 0;
}

int nxp_nci_fw_download(struct nci_dev *ndev, const char *firmware_name)
{
	struct nxp_nci_info *info = nci_get_drvdata(ndev);
	struct nxp_nci_fw_info *fw_info = &info->fw_info;
	int r;

	mutex_lock(&info->info_lock);

	if (!info->phy_ops->set_mode || !info->phy_ops->write) {
		r = -ENOTSUPP;
		goto fw_download_exit;
	}

	if (!firmware_name || firmware_name[0] == '\0') {
		r = -EINVAL;
		goto fw_download_exit;
	}

	strscpy(fw_info->name, firmware_name);

	r = request_firmware(&fw_info->fw, firmware_name,
			     ndev->nfc_dev->dev.parent);
	if (r < 0)
		goto fw_download_exit;

	/*
	 * Drop info_lock while entering download mode: the IRQ thread needs
	 * it to consume the NCI reset response from the controller.
	 */
	mutex_unlock(&info->info_lock);
	r = nxp_nci_fw_enter_dl(info);
	mutex_lock(&info->info_lock);
	if (r < 0) {
		release_firmware(fw_info->fw);
		goto fw_download_exit;
	}

	r = info->phy_ops->set_mode(info->phy_id, NXP_NCI_MODE_FW);
	if (r < 0) {
		release_firmware(fw_info->fw);
		goto fw_download_exit;
	}

	info->mode = NXP_NCI_MODE_FW;

	fw_info->data = fw_info->fw->data;
	fw_info->size = fw_info->fw->size;
	fw_info->written = 0;
	fw_info->frame_size = 0;
	fw_info->cmd_result = 0;

	schedule_work(&fw_info->work);

fw_download_exit:
	mutex_unlock(&info->info_lock);
	return r;
}

static int nxp_nci_fw_read_status(u8 stat)
{
	switch (stat) {
	case NXP_NCI_FW_RESULT_OK:
		return 0;
	case NXP_NCI_FW_RESULT_INVALID_ADDR:
		return -EINVAL;
	case NXP_NCI_FW_RESULT_UNKNOWN_CMD:
		return -EINVAL;
	case NXP_NCI_FW_RESULT_ABORTED_CMD:
		return -EMSGSIZE;
	case NXP_NCI_FW_RESULT_ADDR_RANGE_OFL_ERROR:
		return -EADDRNOTAVAIL;
	case NXP_NCI_FW_RESULT_BUFFER_OFL_ERROR:
		return -ENOBUFS;
	case NXP_NCI_FW_RESULT_MEM_BSY:
		return -ENOKEY;
	case NXP_NCI_FW_RESULT_SIGNATURE_ERROR:
		return -EKEYREJECTED;
	case NXP_NCI_FW_RESULT_FIRMWARE_VERSION_ERROR:
		return -EALREADY;
	case NXP_NCI_FW_RESULT_PROTOCOL_ERROR:
		return -EPROTO;
	case NXP_NCI_FW_RESULT_SFWU_DEGRADED:
		return -EHWPOISON;
	case NXP_NCI_FW_RESULT_PH_STATUS_FIRST_CHUNK:
		return 0;
	case NXP_NCI_FW_RESULT_PH_STATUS_NEXT_CHUNK:
		return 0;
	case NXP_NCI_FW_RESULT_PH_STATUS_INTERNAL_ERROR_5:
		return -EINVAL;
	default:
		return -EIO;
	}
}

static u16 nxp_nci_fw_check_crc(struct sk_buff *skb)
{
	u16 crc, frame_crc;
	size_t len = skb->len - NXP_NCI_FW_CRC_LEN;

	crc = nxp_nci_fw_crc(skb->data, len);
	frame_crc = get_unaligned_be16(skb->data + len);

	return (crc ^ frame_crc);
}

void nxp_nci_fw_recv_frame(struct nci_dev *ndev, struct sk_buff *skb)
{
	struct nxp_nci_info *info = nci_get_drvdata(ndev);
	struct nxp_nci_fw_info *fw_info = &info->fw_info;

	complete(&fw_info->cmd_completion);

	if (skb) {
		print_hex_dump_debug("nxp-fw-rsp: ", DUMP_PREFIX_NONE, 16, 1,
				     skb->data, min(skb->len, 32), false);
		if (nxp_nci_fw_check_crc(skb) != 0x00)
			fw_info->cmd_result = -EBADMSG;
		else
			fw_info->cmd_result = nxp_nci_fw_read_status(*(u8 *)skb_pull(skb, NXP_NCI_FW_HDR_LEN));
		kfree_skb(skb);
	} else {
		fw_info->cmd_result = -EIO;
	}

	if (fw_info->fw)
		schedule_work(&fw_info->work);
}
EXPORT_SYMBOL(nxp_nci_fw_recv_frame);
