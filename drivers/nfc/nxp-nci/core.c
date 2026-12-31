// SPDX-License-Identifier: GPL-2.0-only
/*
 * Generic driver for NXP NCI NFC chips
 *
 * Copyright (C) 2014  NXP Semiconductors  All rights reserved.
 *
 * Authors: Clément Perrochaud <clement.perrochaud@nxp.com>
 *
 * Derived from PN544 device driver:
 * Copyright (C) 2012  Intel Corporation. All rights reserved.
 */

#include <linux/delay.h>
#include <linux/module.h>
#include <linux/nfc.h>

#include <net/nfc/nci_core.h>

#include "nxp-nci.h"

#define NXP_NCI_HDR_LEN	4

#define NXP_NCI_NFC_PROTOCOLS (NFC_PROTO_JEWEL_MASK | \
			       NFC_PROTO_MIFARE_MASK | \
			       NFC_PROTO_FELICA_MASK | \
			       NFC_PROTO_ISO14443_MASK | \
			       NFC_PROTO_ISO14443_B_MASK | \
			       NFC_PROTO_ISO15693_MASK | \
			       NFC_PROTO_NFC_DEP_MASK)

#define NXP_NCI_RF_PLL_UNLOCKED_NTF nci_opcode_pack(NCI_GID_RF_MGMT, 0x21)
#define NXP_NCI_RF_TXLDO_ERROR_NTF nci_opcode_pack(NCI_GID_RF_MGMT, 0x23)

#define NXP_NCI_NFCEE_ESE_ID	0xc0
#define NXP_NCI_NFCEE_UICC_IDS	{ 0x02, 0x80, 0x81 }
#define NCI_OP_NFCEE_POWER_LINK_CTRL_CMD nci_opcode_pack(NCI_GID_NFCEE_MGMT, 0x03)
#define NXP_NCI_NFCEE_POWER_LINK_ON	0x03

static int nxp_nci_open(struct nci_dev *ndev)
{
	struct nxp_nci_info *info = nci_get_drvdata(ndev);
	int r = 0;

	mutex_lock(&info->info_lock);

	if (info->mode != NXP_NCI_MODE_COLD) {
		r = -EBUSY;
		goto open_exit;
	}

	if (info->phy_ops->set_mode)
		r = info->phy_ops->set_mode(info->phy_id, NXP_NCI_MODE_NCI);

	info->mode = NXP_NCI_MODE_NCI;

open_exit:
	mutex_unlock(&info->info_lock);
	return r;
}

static int nxp_nci_close(struct nci_dev *ndev)
{
	struct nxp_nci_info *info = nci_get_drvdata(ndev);
	int r = 0;

	mutex_lock(&info->info_lock);

	if (info->phy_ops->set_mode)
		r = info->phy_ops->set_mode(info->phy_id, NXP_NCI_MODE_COLD);

	info->mode = NXP_NCI_MODE_COLD;

	mutex_unlock(&info->info_lock);
	return r;
}

static int nxp_nci_send(struct nci_dev *ndev, struct sk_buff *skb)
{
	struct nxp_nci_info *info = nci_get_drvdata(ndev);
	int r;

	if (!info->phy_ops->write) {
		kfree_skb(skb);
		return -EOPNOTSUPP;
	}

	if (info->mode != NXP_NCI_MODE_NCI) {
		kfree_skb(skb);
		return -EINVAL;
	}

	r = info->phy_ops->write(info->phy_id, skb);
	if (r < 0) {
		kfree_skb(skb);
		return r;
	}

	consume_skb(skb);
	return 0;
}

static int nxp_nci_rf_pll_unlocked_ntf(struct nci_dev *ndev,
				       struct sk_buff *skb)
{
	nfc_err(&ndev->nfc_dev->dev,
		"PLL didn't lock. Missing or unstable clock?\n");

	return 0;
}

static int nxp_nci_rf_txldo_error_ntf(struct nci_dev *ndev,
				      struct sk_buff *skb)
{
	nfc_err(&ndev->nfc_dev->dev,
		"RF transmitter couldn't start. Bad power and/or configuration?\n");

	return 0;
}

static void nxp_nci_se_io_cb(void *context, struct sk_buff *skb, int err)
{
	struct nxp_nci_info *info = context;
	se_io_cb_t cb = info->se_cb;
	void *cb_context = info->se_cb_context;

	info->se_cb = NULL;
	info->se_cb_context = NULL;

	if (cb)
		cb(cb_context, skb ? skb->data : NULL, skb ? skb->len : 0, err);

	kfree_skb(skb);
}

static int nxp_nci_se_conn_proto(struct nci_dev *ndev, u8 se_idx, u8 proto)
{
	struct core_conn_create_dest_spec_params *dest_params;
	struct dest_spec_params spec_params;
	int conn_id, r;

	spec_params.id = se_idx;
	spec_params.protocol = proto;

	conn_id = nci_get_conn_info_by_dest_type_params(ndev,
							NCI_DESTINATION_NFCEE,
							&spec_params);
	if (conn_id >= 0)
		return conn_id;

	dest_params = kzalloc(sizeof(*dest_params) + sizeof(spec_params),
			      GFP_KERNEL);
	if (!dest_params)
		return -ENOMEM;

	dest_params->type = NCI_DESTINATION_SPECIFIC_PARAM_NFCEE_TYPE;
	dest_params->length = sizeof(spec_params);
	memcpy(dest_params->value, &spec_params, sizeof(spec_params));

	r = nci_core_conn_create(ndev, NCI_DESTINATION_NFCEE, 1,
				 sizeof(*dest_params) + sizeof(spec_params),
				 dest_params);
	kfree(dest_params);
	if (r != NCI_STATUS_OK)
		return r < 0 ? r : -EPROTO;

	conn_id = nci_get_conn_info_by_dest_type_params(ndev,
							NCI_DESTINATION_NFCEE,
							&spec_params);
	return conn_id < 0 ? -EPROTO : conn_id;
}

static int nxp_nci_se_conn(struct nci_dev *ndev, u8 se_idx)
{
	int conn_id;

	conn_id = nxp_nci_se_conn_proto(ndev, se_idx, NCI_NFCEE_INTERFACE_APDU);
	if (conn_id < 0 && se_idx == NXP_NCI_NFCEE_ESE_ID)
		conn_id = nxp_nci_se_conn_proto(ndev, se_idx,
						NCI_NFCEE_INTERFACE_HCI_ACCESS);
	return conn_id;
}

static int nxp_nci_nfcee_power_link(struct nci_dev *ndev, u8 se_idx, u8 state)
{
	u8 payload[2] = { se_idx, state };
	int r;

	r = nci_core_cmd(ndev, NCI_OP_NFCEE_POWER_LINK_CTRL_CMD,
			 sizeof(payload), payload);
	nfc_info(&ndev->nfc_dev->dev,
		 "NFCEE 0x%x power/link state 0x%x: %d\n", se_idx, state, r);
	return r;
}

static int nxp_nci_mode_set(struct nci_dev *ndev, u8 se_idx, u8 mode)
{
	struct nxp_nci_info *info = nci_get_drvdata(ndev);
	int r;

	reinit_completion(&info->se_mode_set_done);
	r = nci_nfcee_mode_set(ndev, se_idx, mode);
	if (r)
		return r;

	/* NCI 2.0 completes NFCEE_MODE_SET with a notification. */
	if (!wait_for_completion_timeout(&info->se_mode_set_done,
					 msecs_to_jiffies(1000))) {
		nfc_err(&ndev->nfc_dev->dev, "NFCEE %u mode set timeout\n",
			se_idx);
		return -ETIMEDOUT;
	}

	if (info->se_mode_status != NCI_STATUS_OK)
		return -EPROTO;

	return 0;
}

static int nxp_nci_enable_se(struct nci_dev *ndev, u32 se_idx)
{
	int r;

	/* Stock SN100x HAL powers and links the NFCEE before enabling it. */
	if (se_idx == NXP_NCI_NFCEE_ESE_ID)
		nxp_nci_nfcee_power_link(ndev, se_idx,
					 NXP_NCI_NFCEE_POWER_LINK_ON);

	r = nxp_nci_mode_set(ndev, se_idx, NCI_NFCEE_ENABLE);
	if (r)
		return r;

	return nxp_nci_se_conn(ndev, se_idx);
}

static int nxp_nci_disable_se(struct nci_dev *ndev, u32 se_idx)
{
	return nxp_nci_mode_set(ndev, se_idx, NCI_NFCEE_DISABLE);
}

static int nxp_nci_se_io(struct nci_dev *ndev, u32 se_idx, u8 *apdu,
			 size_t apdu_length, se_io_cb_t cb, void *cb_context)
{
	struct nxp_nci_info *info = nci_get_drvdata(ndev);
	struct nci_conn_info *conn_info;
	struct sk_buff *skb;
	int conn_id, r;

	conn_id = nxp_nci_se_conn(ndev, se_idx);
	if (conn_id < 0)
		return conn_id;

	conn_info = nci_get_conn_info_by_conn_id(ndev, conn_id);
	if (!conn_info)
		return -EPROTO;

	if (test_and_set_bit(NCI_DATA_EXCHANGE, &ndev->flags))
		return -EBUSY;

	skb = nci_skb_alloc(ndev, NCI_DATA_HDR_SIZE + apdu_length, GFP_KERNEL);
	if (!skb) {
		clear_bit(NCI_DATA_EXCHANGE, &ndev->flags);
		return -ENOMEM;
	}

	skb_reserve(skb, NCI_DATA_HDR_SIZE);
	skb_put_data(skb, apdu, apdu_length);

	info->se_cb = cb;
	info->se_cb_context = cb_context;
	conn_info->data_exchange_cb = nxp_nci_se_io_cb;
	conn_info->data_exchange_cb_context = info;

	r = nci_send_data(ndev, conn_id, skb);
	if (r) {
		info->se_cb = NULL;
		info->se_cb_context = NULL;
		clear_bit(NCI_DATA_EXCHANGE, &ndev->flags);
	}

	return r;
}

static int nxp_nci_discover_se(struct nci_dev *ndev)
{
	/*
	 * NFCEE_DISCOVER_NTF is handled in nxp_nci_nfcee_discover_ntf(),
	 * which adds the elements as the notifications arrive. The core
	 * may return from nci_nfcee_discover() on the first notification,
	 * so this callback has nothing left to wait for.
	 */
	return 0;
}

static int nxp_nci_nfcee_discover_ntf(struct nci_dev *ndev,
				      struct sk_buff *skb)
{
	static const u8 uicc_ids[] = NXP_NCI_NFCEE_UICC_IDS;
	struct nxp_nci_info *info = nci_get_drvdata(ndev);
	u8 nfcee_id, status, num_protocols, i;
	bool apdu = false;
	int se_type = -1;

	if (skb->len < 3)
		return 0;

	print_hex_dump(KERN_INFO, "nxp nfcee discover ntf: ",
		       DUMP_PREFIX_OFFSET, 16, 1, skb->data, skb->len, false);

	nfcee_id = skb->data[0];
	status = skb->data[1];
	num_protocols = skb->data[2];

	if (skb->len < 3 + num_protocols)
		return 0;

	for (i = 0; i < num_protocols; i++) {
		if (skb->data[3 + i] == NCI_NFCEE_INTERFACE_APDU)
			apdu = true;
	}

	pr_debug("NFCEE id 0x%x status 0x%x protocols %u apdu %d\n",
		 nfcee_id, status, num_protocols, apdu);

	/* 0: disabled, 1: enabled; 2 and above: not present/failed. */
	if (status > 1)
		return 0;

	/*
	 * The SN220 reports its eSE as NFCEE 0xc0 and the UICC slots as
	 * 0x02/0x80/0x81 without listing APDU in supported_protocols.
	 * Other NXP firmware lists APDU explicitly.
	 */
	if (nfcee_id == NXP_NCI_NFCEE_ESE_ID) {
		se_type = NFC_SE_EMBEDDED;
	} else if (apdu) {
		for (i = 0; i < ARRAY_SIZE(uicc_ids); i++) {
			if (nfcee_id == uicc_ids[i]) {
				se_type = NFC_SE_UICC;
				break;
			}
		}
		if (se_type < 0)
			se_type = NFC_SE_EMBEDDED;
	} else {
		for (i = 0; i < ARRAY_SIZE(uicc_ids); i++) {
			if (nfcee_id == uicc_ids[i]) {
				se_type = NFC_SE_UICC;
				break;
			}
		}
	}

	if (se_type < 0)
		return 0;

	nfc_add_se(ndev->nfc_dev, nfcee_id, se_type);
	if (se_type == NFC_SE_EMBEDDED)
		info->se_present = 1;

	return 0;
}

/*
 * NXP NCI configuration blobs from the stock SN220 libnfc-mtp-SN220.conf
 * (project 24811). They enable the wired eSE and UICC1 links (A0 ED / A0 EC)
 * and apply the vendor RF profile. Without these the ROM firmware only
 * exposes the HCI-network hosts, not the APDU NFCEEs.
 */
static const u8 nxp_nci_core_conf[] = {
	0x13, 0x00, 0x02, 0x64, 0x00, 0x18, 0x01, 0x01, 0x21, 0x01, 0x00,
	0x28, 0x01, 0x00, 0x30, 0x01, 0x08, 0x31, 0x01, 0x03, 0x32, 0x01,
	0x20, 0x33, 0x00, 0x38, 0x01, 0x01, 0x3e, 0x01, 0x00, 0x50, 0x01,
	0x02, 0x54, 0x01, 0x06, 0x58, 0x01, 0x74, 0x5b, 0x01, 0x00, 0x68,
	0x01, 0x01, 0x80, 0x01, 0x01, 0x81, 0x01, 0x01, 0x82, 0x01, 0x0e,
	0x85, 0x01, 0x01,
};

static const u8 nxp_nci_core_conf_extn[] = {
	0x12, 0xa0, 0x09, 0x02, 0xe8, 0x03, 0xa1, 0x34, 0x01, 0x04, 0xa0,
	0x07, 0x01, 0x01, 0xa0, 0x0a, 0x01, 0x70, 0xa1, 0x9f, 0x01, 0x01,
	0xa1, 0x98, 0x01, 0x11, 0xa0, 0xec, 0x01, 0x01, 0xa0, 0xed, 0x01,
	0x01, 0xa0, 0xb8, 0x01, 0x00, 0xa0, 0x8e, 0x01, 0x01, 0xa0, 0x47,
	0x02, 0x00, 0x27, 0xa0, 0x11, 0x07, 0x04, 0x80, 0x32, 0x01, 0xc8,
	0x00, 0x00, 0xa0, 0x85, 0x04, 0x78, 0x88, 0xaa, 0x2c, 0xa0, 0x28,
	0x26, 0x03, 0x00, 0x00, 0x00, 0xfb, 0x50, 0x00, 0x00, 0xb0, 0xff,
	0x00, 0xa0, 0x00, 0x00, 0x60, 0xff, 0x00, 0xf0, 0x00, 0x00, 0x10,
	0xff, 0x00, 0x40, 0x01, 0x00, 0xc0, 0xfe, 0x00, 0xd0, 0x01, 0x00,
	0x08, 0x02, 0x00, 0xf8, 0xfd, 0x00, 0xa1, 0x48, 0x0a, 0x01, 0x00,
	0x04, 0x10, 0x03, 0x03, 0x4c, 0x04, 0xc8, 0x00, 0xa0, 0xc4, 0x0f,
	0x01, 0x5a, 0x00, 0x6e, 0x00, 0x1e, 0x00, 0x46, 0x00, 0x05, 0x0a,
	0x02, 0x05, 0x01, 0x05, 0xa1, 0x4a, 0x02, 0x65, 0x6d, 0xa1, 0xb5,
	0x0c, 0x01, 0x03, 0x08, 0x0c, 0x03, 0x18, 0x32, 0x06, 0x78, 0x30,
	0x6d, 0x00,
};

static const u8 nxp_nci_profile_extn[] = {
	0x01, 0xa0, 0x44, 0x01, 0x00,
};

static int nxp_nci_prop_rsp(struct nci_dev *ndev, struct sk_buff *skb)
{
	u8 status = skb->len ? skb->data[0] : NCI_STATUS_FAILED;

	pr_debug("NXP proprietary rsp status 0x%x\n", status);
	nci_req_complete(ndev, status);
	return 0;
}

static const struct nci_driver_ops nxp_nci_prop_ops[] = {
	{
		.opcode = nci_opcode_pack(NCI_GID_PROPRIETARY, 0x02),
		.rsp = nxp_nci_prop_rsp,
	},
};

static int nxp_nci_post_setup(struct nci_dev *ndev)
{
	int r;

	/* Stock SN100x HAL sends NXP_ACT_PROP_EXTN (2F 02 00) before the
	 * SN220 core configuration. Log failure but keep the NFC device usable
	 * so a firmware that does not implement it still initializes. */
	r = nci_prop_cmd(ndev, 0x02, 0, NULL);
	nfc_info(&ndev->nfc_dev->dev,
		 "NXP ACT proprietary extension command: %d\n", r);

	/* Stock SN100x order: vendor extension config / SE wired-mode config
	 * before NXP_CORE_CONF. The latter sets parameter 0x85
	 * (NFCC_CONFIG_CONTROL = 1), after which later config writes are
	 * controlled by the NFCC; sending it first would drop the eSE/UICC
	 * interface enable TLVs from NXP_CORE_CONF_EXTN. */
	r = nci_core_cmd(ndev, NCI_OP_CORE_SET_CONFIG_CMD,
			 sizeof(nxp_nci_core_conf_extn),
			 nxp_nci_core_conf_extn);
	if (r)
		goto error;
	r = nci_core_cmd(ndev, NCI_OP_CORE_SET_CONFIG_CMD,
			 sizeof(nxp_nci_core_conf), nxp_nci_core_conf);
	if (r)
		goto error;
	r = nci_core_cmd(ndev, NCI_OP_CORE_SET_CONFIG_CMD,
			 sizeof(nxp_nci_profile_extn),
			 nxp_nci_profile_extn);
	if (r)
		goto error;

	return 0;

error:
	nfc_err(&ndev->nfc_dev->dev, "NXP config failed: %d\n", r);
	return r;
}

static int nxp_nci_nfcee_mode_set_ntf(struct nci_dev *ndev,
				      struct sk_buff *skb)
{
	struct nxp_nci_info *info = nci_get_drvdata(ndev);

	info->se_mode_status = skb->len ? skb->data[0] : NCI_STATUS_FAILED;
	pr_debug("NFCEE mode set ntf status 0x%x\n", info->se_mode_status);
	complete(&info->se_mode_set_done);

	return 0;
}

static int nxp_nci_nfcee_power_link_rsp(struct nci_dev *ndev,
					struct sk_buff *skb)
{
	u8 status = skb->len ? skb->data[0] : NCI_STATUS_FAILED;

	pr_debug("NFCEE power/link rsp status 0x%x\n", status);
	nci_req_complete(ndev, status);
	return 0;
}

static const struct nci_driver_ops nxp_nci_core_ops[] = {
	{
		.opcode = NXP_NCI_RF_PLL_UNLOCKED_NTF,
		.ntf = nxp_nci_rf_pll_unlocked_ntf,
	},
	{
		.opcode = NXP_NCI_RF_TXLDO_ERROR_NTF,
		.ntf = nxp_nci_rf_txldo_error_ntf,
	},
	{
		.opcode = NCI_OP_NFCEE_DISCOVER_NTF,
		.ntf = nxp_nci_nfcee_discover_ntf,
	},
	{
		.opcode = nci_opcode_pack(NCI_GID_NFCEE_MGMT, 0x01),
		.ntf = nxp_nci_nfcee_mode_set_ntf,
	},
	{
		.opcode = NCI_OP_NFCEE_POWER_LINK_CTRL_CMD,
		.rsp = nxp_nci_nfcee_power_link_rsp,
	},
};

static const struct nci_ops nxp_nci_ops = {
	.open = nxp_nci_open,
	.close = nxp_nci_close,
	.send = nxp_nci_send,
	.fw_download = nxp_nci_fw_download,
	.post_setup = nxp_nci_post_setup,
	.discover_se = nxp_nci_discover_se,
	.enable_se = nxp_nci_enable_se,
	.disable_se = nxp_nci_disable_se,
	.se_io = nxp_nci_se_io,
	.prop_ops = nxp_nci_prop_ops,
	.n_prop_ops = ARRAY_SIZE(nxp_nci_prop_ops),
	.core_ops = nxp_nci_core_ops,
	.n_core_ops = ARRAY_SIZE(nxp_nci_core_ops),
};

int nxp_nci_probe(void *phy_id, struct device *pdev,
		  const struct nxp_nci_phy_ops *phy_ops,
		  unsigned int max_payload,
		  struct nci_dev **ndev)
{
	struct nxp_nci_info *info;
	int r;

	info = devm_kzalloc_obj(pdev, struct nxp_nci_info);
	if (!info)
		return -ENOMEM;

	info->phy_id = phy_id;
	info->pdev = pdev;
	info->phy_ops = phy_ops;
	info->max_payload = max_payload;
	INIT_WORK(&info->fw_info.work, nxp_nci_fw_work);
	init_completion(&info->fw_info.cmd_completion);
	init_completion(&info->dl_rsp_done);
	init_completion(&info->se_mode_set_done);
	mutex_init(&info->info_lock);

	if (info->phy_ops->set_mode) {
		r = info->phy_ops->set_mode(info->phy_id, NXP_NCI_MODE_COLD);
		if (r < 0)
			return r;
	}

	info->mode = NXP_NCI_MODE_COLD;

	info->ndev = nci_allocate_device(&nxp_nci_ops, NXP_NCI_NFC_PROTOCOLS,
					 NXP_NCI_HDR_LEN, 0);
	if (!info->ndev)
		return -ENOMEM;

	nci_set_parent_dev(info->ndev, pdev);
	nci_set_drvdata(info->ndev, info);
	r = nci_register_device(info->ndev);
	if (r < 0) {
		nci_free_device(info->ndev);
		return r;
	}

	*ndev = info->ndev;
	return r;
}
EXPORT_SYMBOL(nxp_nci_probe);

void nxp_nci_remove(struct nci_dev *ndev)
{
	struct nxp_nci_info *info = nci_get_drvdata(ndev);

	if (info->mode == NXP_NCI_MODE_FW)
		nxp_nci_fw_work_complete(info, -ESHUTDOWN);
	cancel_work_sync(&info->fw_info.work);

	/*
	 * A device still up is closed here, through nxp_nci_close(), which
	 * takes info_lock itself.
	 */
	nci_unregister_device(ndev);

	mutex_lock(&info->info_lock);

	if (info->phy_ops->set_mode)
		info->phy_ops->set_mode(info->phy_id, NXP_NCI_MODE_COLD);

	mutex_unlock(&info->info_lock);

	nci_free_device(ndev);
}
EXPORT_SYMBOL(nxp_nci_remove);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("NXP NCI NFC driver");
MODULE_AUTHOR("Clément Perrochaud <clement.perrochaud@nxp.com>");
