// SPDX-License-Identifier: GPL-2.0-only
/*
 * I2C link layer for the NXP NCI driver
 *
 * Copyright (C) 2014  NXP Semiconductors  All rights reserved.
 * Copyright (C) 2012-2015  Intel Corporation. All rights reserved.
 *
 * Authors: Clément Perrochaud <clement.perrochaud@nxp.com>
 * Authors: Oleg Zhurakivskyy <oleg.zhurakivskyy@intel.com>
 *
 * Derived from PN544 device driver:
 * Copyright (C) 2012  Intel Corporation. All rights reserved.
 */

#include <linux/acpi.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/ioctl.h>
#include <linux/irq.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/nfc.h>
#include <linux/property.h>
#include <linux/gpio/consumer.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>
#include <linux/wait.h>

#include <net/nfc/nfc.h>

#include "nxp-nci.h"

#define NXP_NCI_I2C_DRIVER_NAME	"nxp-nci_i2c"

/*
 * SN220/SN100 I2C firmware frames use a 0x22a-byte fragment buffer; older
 * PN544 parts used 32 bytes. The larger value matches the stock NXP HAL
 * (PH_TMLNFC_FRGMENT_SIZE_SNXXX = 0x22a).
 */
#define NXP_NCI_I2C_MAX_PAYLOAD	0x22a

/* NXP TML userspace ABI, as used by the Android NFC HAL. */
#define NXP_NCI_RAW_MAGIC		0xE9
#define NXP_NCI_RAW_SET_PWR		_IOW(NXP_NCI_RAW_MAGIC, 0x01, u32)
#define NXP_NCI_RAW_ESE_SET_PWR		_IOW(NXP_NCI_RAW_MAGIC, 0x02, u32)
#define NXP_NCI_RAW_ESE_GET_PWR		_IOR(NXP_NCI_RAW_MAGIC, 0x03, u32)
#define NXP_NCI_RAW_SET_READ_PENDING	_IOW(NXP_NCI_RAW_MAGIC, 0x04, u32)
#define NXP_NCI_RAW_GET_GPIO_STATUS	_IOR(NXP_NCI_RAW_MAGIC, 0x05, u32)
#define NXP_NCI_RAW_GET_PLATFORM_TYPE	_IO(NXP_NCI_RAW_MAGIC, 0x04)
#define NXP_NCI_RAW_GET_IRQ_STATE	_IO(NXP_NCI_RAW_MAGIC, 0x06)

struct nxp_nci_i2c_phy {
	struct i2c_client *i2c_dev;
	struct nci_dev *ndev;

	struct gpio_desc *gpiod_en;
	struct gpio_desc *gpiod_fw;

	int hard_fault; /*
			 * < 0 if hardware error occurred (e.g. i2c err)
			 * and prevents normal operation.
			 */

	/* Raw TML transport for the Android NXP NFC HAL. */
	struct miscdevice raw_misc;
	struct mutex raw_lock;
	wait_queue_head_t raw_wait;
	unsigned int raw_open_count;
	bool raw_irq_ready;
	bool raw_abort;
	bool raw_irq_masked;
};

static int nxp_nci_i2c_set_mode(void *phy_id,
				    enum nxp_nci_mode mode)
{
	struct nxp_nci_i2c_phy *phy = (struct nxp_nci_i2c_phy *) phy_id;

	gpiod_set_value_cansleep(phy->gpiod_fw, (mode == NXP_NCI_MODE_FW) ? 1 : 0);
	gpiod_set_value_cansleep(phy->gpiod_en, (mode != NXP_NCI_MODE_COLD) ? 1 : 0);
	usleep_range(10000, 15000);

	phy->hard_fault = 0;

	return 0;
}

static int nxp_nci_i2c_write(void *phy_id, struct sk_buff *skb)
{
	int r;
	struct nxp_nci_i2c_phy *phy = phy_id;
	struct i2c_client *client = phy->i2c_dev;

	if (phy->hard_fault != 0)
		return phy->hard_fault;

	r = i2c_master_send(client, skb->data, skb->len);
	if (r < 0) {
		/* Retry, chip was in standby */
		msleep(110);
		r = i2c_master_send(client, skb->data, skb->len);
	}

	if (r < 0) {
		nfc_err(&client->dev, "Error %d on I2C send\n", r);
	} else if (r != skb->len) {
		nfc_err(&client->dev,
			"Invalid length sent: %u (expected %u)\n",
			r, skb->len);
		r = -EREMOTEIO;
	} else {
		/* Success but return 0 and not number of bytes */
		r = 0;
	}

	return r;
}

static int nxp_nci_i2c_raw_set_power(struct nxp_nci_i2c_phy *phy,
				     unsigned long arg)
{
	switch (arg) {
	case 0: /* power off */
		gpiod_set_value_cansleep(phy->gpiod_fw, 0);
		gpiod_set_value_cansleep(phy->gpiod_en, 0);
		msleep(10);
		break;
	case 1: /* power on */
		gpiod_set_value_cansleep(phy->gpiod_fw, 0);
		gpiod_set_value_cansleep(phy->gpiod_en, 1);
		msleep(10);
		break;
	case 2: /* firmware download with VEN pulse */
		gpiod_set_value_cansleep(phy->gpiod_fw, 1);
		gpiod_set_value_cansleep(phy->gpiod_en, 0);
		msleep(10);
		gpiod_set_value_cansleep(phy->gpiod_en, 1);
		msleep(10);
		break;
	case 3: /* ISO reset: handled by the controller */
	case 7: /* NFC enable */
	case 8: /* NFC disable */
		break;
	case 4: /* firmware download GPIO high */
		gpiod_set_value_cansleep(phy->gpiod_fw, 1);
		msleep(10);
		break;
	case 5: /* VEN hard reset */
		gpiod_set_value_cansleep(phy->gpiod_fw, 0);
		gpiod_set_value_cansleep(phy->gpiod_en, 0);
		msleep(10);
		gpiod_set_value_cansleep(phy->gpiod_en, 1);
		msleep(10);
		break;
	case 6: /* firmware download GPIO low */
		gpiod_set_value_cansleep(phy->gpiod_fw, 0);
		msleep(10);
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int nxp_nci_i2c_raw_open(struct inode *inode, struct file *file)
{
	struct miscdevice *misc = file->private_data;
	struct nxp_nci_i2c_phy *phy =
		container_of(misc, struct nxp_nci_i2c_phy, raw_misc);
	struct nci_dev *ndev = phy->ndev;
	struct nxp_nci_info *info;
	int r = 0;

	if (!ndev)
		return -ENODEV;

	info = nci_get_drvdata(ndev);
	mutex_lock(&phy->raw_lock);
	mutex_lock(&info->info_lock);
	if (info->mode != NXP_NCI_MODE_COLD &&
	    info->mode != NXP_NCI_MODE_RAW) {
		r = -EBUSY;
		goto unlock;
	}

	if (phy->raw_open_count == 0) {
		phy->raw_irq_ready = false;
		phy->raw_abort = false;
		if (phy->raw_irq_masked) {
			phy->raw_irq_masked = false;
			enable_irq(phy->i2c_dev->irq);
		}
	}
	phy->raw_open_count++;
	info->mode = NXP_NCI_MODE_RAW;
	file->private_data = phy;

unlock:
	mutex_unlock(&info->info_lock);
	mutex_unlock(&phy->raw_lock);
	return r;
}

static int nxp_nci_i2c_raw_release(struct inode *inode, struct file *file)
{
	struct nxp_nci_i2c_phy *phy = file->private_data;
	struct nxp_nci_info *info;

	if (!phy || !phy->ndev)
		return 0;

	info = nci_get_drvdata(phy->ndev);
	mutex_lock(&phy->raw_lock);
	if (phy->raw_open_count > 0)
		phy->raw_open_count--;
	phy->raw_abort = true;
	wake_up_interruptible_all(&phy->raw_wait);
	if (phy->raw_open_count == 0) {
		mutex_lock(&info->info_lock);
		if (phy->raw_irq_masked) {
			phy->raw_irq_masked = false;
			enable_irq(phy->i2c_dev->irq);
		}
		if (info->mode == NXP_NCI_MODE_RAW)
			info->mode = NXP_NCI_MODE_COLD;
		mutex_unlock(&info->info_lock);
	}
	mutex_unlock(&phy->raw_lock);

	return 0;
}

static ssize_t nxp_nci_i2c_raw_read(struct file *file, char __user *buf,
				    size_t count, loff_t *offset)
{
	struct nxp_nci_i2c_phy *phy = file->private_data;
	struct nxp_nci_info *info;
	struct i2c_client *client;
	unsigned char *tmp;
	int r;

	if (!phy || !phy->ndev)
		return -ENODEV;
	if (!count)
		return 0;

	client = phy->i2c_dev;
	info = nci_get_drvdata(phy->ndev);
	if (count > NXP_NCI_I2C_MAX_PAYLOAD)
		count = NXP_NCI_I2C_MAX_PAYLOAD;

	tmp = kzalloc(count, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;

	mutex_lock(&phy->raw_lock);
	if (!phy->raw_open_count) {
		r = -ENODEV;
		goto out;
	}
	if (file->f_flags & O_NONBLOCK) {
		r = -EAGAIN;
		goto out;
	}

	if (!READ_ONCE(phy->raw_irq_ready)) {
		mutex_lock(&info->info_lock);
		if (info->mode != NXP_NCI_MODE_RAW) {
			mutex_unlock(&info->info_lock);
			r = -ENODEV;
			goto out;
		}
		if (phy->raw_irq_masked) {
			phy->raw_irq_masked = false;
			enable_irq(client->irq);
		}
		mutex_unlock(&info->info_lock);

		r = wait_event_interruptible(phy->raw_wait,
					     READ_ONCE(phy->raw_irq_ready) ||
					     READ_ONCE(phy->raw_abort) ||
					     !READ_ONCE(phy->raw_open_count));
		if (r)
			goto out;
		if (!phy->raw_open_count) {
			r = -ENODEV;
			goto out;
		}
		if (phy->raw_abort) {
			phy->raw_abort = false;
			r = -EINTR;
			goto out;
		}
	}

	memset(tmp, 0, count);
	WRITE_ONCE(phy->raw_irq_ready, false);
	r = i2c_master_recv(client, tmp, count);
	if (r < 0)
		goto out;
	if (r > count) {
		r = -EIO;
		goto out;
	}
	if (copy_to_user(buf, tmp, r))
		r = -EFAULT;

out:
	mutex_unlock(&phy->raw_lock);
	kfree(tmp);
	return r;
}

static ssize_t nxp_nci_i2c_raw_write(struct file *file, const char __user *buf,
				     size_t count, loff_t *offset)
{
	struct nxp_nci_i2c_phy *phy = file->private_data;
	unsigned char *tmp;
	int r;

	if (!phy || !phy->ndev)
		return -ENODEV;
	if (!count || count > 4096)
		return -EINVAL;

	tmp = memdup_user(buf, count);
	if (IS_ERR(tmp))
		return PTR_ERR(tmp);

	r = i2c_master_send(phy->i2c_dev, tmp, count);
	kfree(tmp);
	if (r < 0)
		return r;
	if (r != count)
		return -EIO;
	usleep_range(500, 1000);
	return r;
}

static long nxp_nci_i2c_raw_ioctl(struct file *file, unsigned int cmd,
				  unsigned long arg)
{
	struct nxp_nci_i2c_phy *phy = file->private_data;
	u32 status = 0;
	int r;

	if (!phy || !phy->ndev)
		return -ENODEV;

	switch (cmd) {
	case NXP_NCI_RAW_SET_PWR:
		r = nxp_nci_i2c_raw_set_power(phy, arg);
		break;
	case NXP_NCI_RAW_ESE_SET_PWR:
		switch (arg) {
		case 0: /* eSE power on; SN220 shares the NFC VEN */
			if (!gpiod_get_value_cansleep(phy->gpiod_en)) {
				gpiod_set_value_cansleep(phy->gpiod_en, 1);
				msleep(10);
			}
			r = 0;
			break;
		case 1: /* keep VEN up if NFC is running */
			r = 0;
			break;
		case 2: /* power state */
			r = gpiod_get_value_cansleep(phy->gpiod_en);
			break;
		default:
			r = 0;
			break;
		}
		break;
	case NXP_NCI_RAW_ESE_GET_PWR:
		r = gpiod_get_value_cansleep(phy->gpiod_en);
		break;
	case NXP_NCI_RAW_SET_READ_PENDING:
		if (!arg) {
			phy->raw_abort = true;
			phy->raw_irq_ready = false;
			wake_up_interruptible_all(&phy->raw_wait);
		} else {
			phy->raw_abort = false;
		}
		r = 0;
		break;
	case NXP_NCI_RAW_GET_GPIO_STATUS:
		if (put_user(status, (u32 __user *)arg))
			r = -EFAULT;
		else
			r = 0;
		break;
	case NXP_NCI_RAW_GET_PLATFORM_TYPE:
		r = 0;
		break;
	case NXP_NCI_RAW_GET_IRQ_STATE:
		r = READ_ONCE(phy->raw_irq_ready) ? 1 : 0;
		break;
	default:
		r = -ENOIOCTLCMD;
		break;
	}

	return r;
}

static const struct file_operations nxp_nci_i2c_raw_fops = {
	.owner = THIS_MODULE,
	.llseek = noop_llseek,
	.open = nxp_nci_i2c_raw_open,
	.release = nxp_nci_i2c_raw_release,
	.read = nxp_nci_i2c_raw_read,
	.write = nxp_nci_i2c_raw_write,
	.unlocked_ioctl = nxp_nci_i2c_raw_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = nxp_nci_i2c_raw_ioctl,
#endif
};

static const struct nxp_nci_phy_ops i2c_phy_ops = {
	.set_mode = nxp_nci_i2c_set_mode,
	.write = nxp_nci_i2c_write,
};

static int nxp_nci_i2c_fw_read(struct nxp_nci_i2c_phy *phy,
			       struct sk_buff **skb)
{
	struct i2c_client *client = phy->i2c_dev;
	u8 buf[NCI_MAX_PACKET_SIZE];
	size_t frame_len, total_len;
	__be16 header;
	int r;

	/*
	 * The stock nq-nci driver lets the NXP HAL read a whole firmware
	 * response buffer (up to NCI_MAX_PACKET_SIZE) in one I2C transfer.
	 * Do the same here instead of splitting the header and payload into
	 * two transfers.
	 */
	r = i2c_master_recv(client, buf, sizeof(buf));
	if (r < 0)
		return r;

	if (r < NXP_NCI_FW_HDR_LEN) {
		nfc_err(&client->dev, "Incorrect header length: %u\n", r);
		return -EBADMSG;
	}

	memcpy(&header, buf, NXP_NCI_FW_HDR_LEN);
	frame_len = (be16_to_cpu(header) & NXP_NCI_FW_FRAME_LEN_MASK) +
		    NXP_NCI_FW_CRC_LEN;
	total_len = NXP_NCI_FW_HDR_LEN + frame_len;

	if (r < total_len) {
		nfc_err(&client->dev,
			"Invalid frame length: %u (expected %zu)\n",
			r, total_len);
		return -EBADMSG;
	}

	*skb = alloc_skb(total_len, GFP_KERNEL);
	if (!*skb)
		return -ENOMEM;

	skb_put_data(*skb, buf, total_len);
	return 0;
}

static int nxp_nci_i2c_nci_read(struct nxp_nci_i2c_phy *phy,
				struct sk_buff **skb)
{
	struct nci_ctrl_hdr header; /* May actually be a data header */
	struct i2c_client *client = phy->i2c_dev;
	int r;

	r = i2c_master_recv(client, (u8 *) &header, NCI_CTRL_HDR_SIZE);
	if (r < 0) {
		goto nci_read_exit;
	} else if (r != NCI_CTRL_HDR_SIZE) {
		nfc_err(&client->dev, "Incorrect header length: %u\n", r);
		r = -EBADMSG;
		goto nci_read_exit;
	}

	*skb = alloc_skb(NCI_CTRL_HDR_SIZE + header.plen, GFP_KERNEL);
	if (*skb == NULL) {
		r = -ENOMEM;
		goto nci_read_exit;
	}

	skb_put_data(*skb, (void *)&header, NCI_CTRL_HDR_SIZE);

	if (!header.plen)
		return 0;

	r = i2c_master_recv(client, skb_put(*skb, header.plen), header.plen);
	if (r < 0) {
		goto nci_read_exit_free_skb;
	} else if (r != header.plen) {
		nfc_err(&client->dev,
			"Invalid frame payload length: %u (expected %u)\n",
			r, header.plen);
		r = -EBADMSG;
		goto nci_read_exit_free_skb;
	}

	return 0;

nci_read_exit_free_skb:
	kfree_skb(*skb);
nci_read_exit:
	return r;
}

/*
 * The controller asks for its reference clock on CLKREQ. Where that line
 * reaches the clock buffer through the SoC's interrupt controller, as with
 * the Qualcomm PDC, it only gets there while an interrupt is requested on
 * it; nothing has to be done with the edges themselves.
 */
static irqreturn_t nxp_nci_i2c_clkreq_irq(int irq, void *phy_id)
{
	return IRQ_HANDLED;
}

static irqreturn_t nxp_nci_i2c_irq_thread_fn(int irq, void *phy_id)
{
	struct nxp_nci_i2c_phy *phy = phy_id;
	struct i2c_client *client;
	struct nxp_nci_info *info;

	struct sk_buff *skb = NULL;
	int r = 0;

	if (!phy || !phy->ndev)
		goto exit_irq_none;

	client = phy->i2c_dev;

	if (!client || irq != client->irq)
		goto exit_irq_none;

	info = nci_get_drvdata(phy->ndev);

	if (!info)
		goto exit_irq_none;

	mutex_lock(&info->info_lock);

	if (phy->hard_fault != 0)
		goto exit_irq_handled;

	if (info->mode == NXP_NCI_MODE_RAW) {
		if (!phy->raw_irq_masked) {
			phy->raw_irq_masked = true;
			disable_irq_nosync(irq);
		}
		WRITE_ONCE(phy->raw_irq_ready, true);
		wake_up_interruptible_all(&phy->raw_wait);
		goto exit_irq_handled;
	}

	switch (info->mode) {
	case NXP_NCI_MODE_NCI:
		r = nxp_nci_i2c_nci_read(phy, &skb);
		break;
	case NXP_NCI_MODE_FW:
		r = nxp_nci_i2c_fw_read(phy, &skb);
		break;
	case NXP_NCI_MODE_COLD:
	case NXP_NCI_MODE_RAW:
		goto exit_irq_handled;
	}

	if (r == -EREMOTEIO) {
		phy->hard_fault = r;
		if (info->mode == NXP_NCI_MODE_FW)
			nxp_nci_fw_recv_frame(phy->ndev, NULL);
	}
	if (r == -ENXIO) {
		/*
		 * -ENXIO may occur if the controller has not yet
		 * provided data after asserting IRQ.
		 */
		dev_dbg(&client->dev, "No data available yet\n");
		goto exit_irq_handled;
	}
	if (r < 0) {
		nfc_err(&client->dev, "Read failed with error %d\n", r);
		goto exit_irq_handled;
	}

	if (info->dl_rsp_wait) {
		info->dl_rsp_skb = skb;
		info->dl_rsp_wait = false;
		complete(&info->dl_rsp_done);
		goto exit_irq_handled;
	}

	switch (info->mode) {
	case NXP_NCI_MODE_NCI:
		nci_recv_frame(phy->ndev, skb);
		break;
	case NXP_NCI_MODE_FW:
		nxp_nci_fw_recv_frame(phy->ndev, skb);
		break;
	case NXP_NCI_MODE_COLD:
	case NXP_NCI_MODE_RAW:
		break;
	}

exit_irq_handled:
	mutex_unlock(&info->info_lock);
	return IRQ_HANDLED;
exit_irq_none:
	WARN_ON_ONCE(1);
	return IRQ_NONE;
}

static const struct acpi_gpio_params firmware_gpios = { 1, 0, false };
static const struct acpi_gpio_params enable_gpios = { 2, 0, false };

static const struct acpi_gpio_mapping acpi_nxp_nci_gpios[] = {
	{ "enable-gpios", &enable_gpios, 1 },
	{ "firmware-gpios", &firmware_gpios, 1 },
	{ }
};

static int nxp_nci_i2c_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct nxp_nci_i2c_phy *phy;
	unsigned long irqflags;
	int clkreq_irq;
	int r;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C)) {
		nfc_err(&client->dev, "Need I2C_FUNC_I2C\n");
		return -ENODEV;
	}

	phy = devm_kzalloc_obj(&client->dev, struct nxp_nci_i2c_phy);
	if (!phy)
		return -ENOMEM;

	phy->i2c_dev = client;
	i2c_set_clientdata(client, phy);
	mutex_init(&phy->raw_lock);
	init_waitqueue_head(&phy->raw_wait);

	r = devm_acpi_dev_add_driver_gpios(dev, acpi_nxp_nci_gpios);
	if (r)
		dev_dbg(dev, "Unable to add GPIO mapping table\n");

	phy->gpiod_en = devm_gpiod_get(dev, "enable", GPIOD_OUT_LOW);
	if (IS_ERR(phy->gpiod_en)) {
		nfc_err(dev, "Failed to get EN gpio\n");
		return PTR_ERR(phy->gpiod_en);
	}

	phy->gpiod_fw = devm_gpiod_get_optional(dev, "firmware", GPIOD_OUT_LOW);
	if (IS_ERR(phy->gpiod_fw)) {
		nfc_err(dev, "Failed to get FW gpio\n");
		return PTR_ERR(phy->gpiod_fw);
	}

	clkreq_irq = fwnode_irq_get_byname(dev_fwnode(dev), "clkreq");
	if (clkreq_irq > 0) {
		r = devm_request_irq(dev, clkreq_irq, nxp_nci_i2c_clkreq_irq, 0,
				     "nxp-nci-clkreq", phy);
		if (r)
			return dev_err_probe(dev, r, "Failed to request CLKREQ IRQ\n");
	} else if (clkreq_irq == -EPROBE_DEFER) {
		return clkreq_irq;
	}

	r = nxp_nci_probe(phy, &client->dev, &i2c_phy_ops,
			  NXP_NCI_I2C_MAX_PAYLOAD, &phy->ndev);
	if (r < 0)
		return r;

	/*
	 * ACPI platforms may report incorrect IRQ trigger types
	 * (e.g. level-high), which can lead to interrupt storms.
	 *
	 * Use the historically stable rising-edge trigger for ACPI devices.
	 *
	 * On non-ACPI systems (e.g. Device Tree), prefer the firmware-
	 * provided trigger type, falling back to rising-edge if not set.
	 */
	if (ACPI_COMPANION(dev)) {
		irqflags = IRQF_TRIGGER_RISING;
	} else {
		irqflags = irq_get_trigger_type(client->irq);
		if (!irqflags)
			irqflags = IRQF_TRIGGER_RISING;
	}

	r = request_threaded_irq(client->irq, NULL,
				 nxp_nci_i2c_irq_thread_fn,
				 irqflags | IRQF_ONESHOT,
				 NXP_NCI_I2C_DRIVER_NAME, phy);
	if (r < 0) {
		nfc_err(&client->dev, "Unable to register IRQ handler\n");
		nxp_nci_remove(phy->ndev);
		return r;
	}

	phy->raw_misc.minor = MISC_DYNAMIC_MINOR;
	phy->raw_misc.name = "nq-nci";
	phy->raw_misc.fops = &nxp_nci_i2c_raw_fops;
	phy->raw_misc.parent = dev;
	r = misc_register(&phy->raw_misc);
	if (r < 0) {
		nfc_err(&client->dev, "Unable to register raw NFC device\n");
		free_irq(client->irq, phy);
		nxp_nci_remove(phy->ndev);
		return r;
	}

	return r;
}

static void nxp_nci_i2c_remove(struct i2c_client *client)
{
	struct nxp_nci_i2c_phy *phy = i2c_get_clientdata(client);

	misc_deregister(&phy->raw_misc);
	free_irq(client->irq, phy);
	nxp_nci_remove(phy->ndev);
}

/*
 * While the controller polls it keeps raising its level interrupt. Once the
 * I2C bus is suspended the handler can no longer read the frame, so the line
 * stays high and the interrupt fires again until resume. Hold it off across
 * system sleep; frames the controller queued meanwhile are read on resume.
 */
static int nxp_nci_i2c_suspend(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);

	disable_irq(client->irq);

	return 0;
}

static int nxp_nci_i2c_resume(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);

	enable_irq(client->irq);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(nxp_nci_i2c_pm_ops, nxp_nci_i2c_suspend,
				nxp_nci_i2c_resume);

static const struct i2c_device_id nxp_nci_i2c_id_table[] = {
	{ .name = "nxp-nci_i2c" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, nxp_nci_i2c_id_table);

static const struct of_device_id of_nxp_nci_i2c_match[] = {
	{ .compatible = "nxp,nxp-nci-i2c" },
	{ }
};
MODULE_DEVICE_TABLE(of, of_nxp_nci_i2c_match);

#ifdef CONFIG_ACPI
static const struct acpi_device_id acpi_id[] = {
	{ .id = "NXP1001" },
	{ .id = "NXP1002" },
	{ .id = "NXP7471" },
	{ }
};
MODULE_DEVICE_TABLE(acpi, acpi_id);
#endif

static struct i2c_driver nxp_nci_i2c_driver = {
	.driver = {
		   .name = NXP_NCI_I2C_DRIVER_NAME,
		   .acpi_match_table = ACPI_PTR(acpi_id),
		   .of_match_table = of_nxp_nci_i2c_match,
		   .pm = pm_sleep_ptr(&nxp_nci_i2c_pm_ops),
		  },
	.probe = nxp_nci_i2c_probe,
	.id_table = nxp_nci_i2c_id_table,
	.remove = nxp_nci_i2c_remove,
};

module_i2c_driver(nxp_nci_i2c_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("I2C driver for NXP NCI NFC controllers");
MODULE_AUTHOR("Clément Perrochaud <clement.perrochaud@nxp.com>");
MODULE_AUTHOR("Oleg Zhurakivskyy <oleg.zhurakivskyy@intel.com>");
