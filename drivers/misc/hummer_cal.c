// SPDX-License-Identifier: GPL-2.0
#include <linux/device.h>
#include <linux/firmware.h>
#include <linux/init.h>
#include <linux/kdev_t.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/sysfs.h>

#define HUMMER_CAL_COUNT 4

struct hummer_cal_entry {
	struct bin_attribute attr;
	const struct firmware *fw;
};

static struct class *hummer_cal_class;
static struct device *hummer_cal_dev;
static struct hummer_cal_entry hummer_cal_entries[HUMMER_CAL_COUNT];

static const char * const hummer_cal_names[HUMMER_CAL_COUNT] = {
	"imx355.toml",
	"imx471.toml",
	"imx906.toml",
	"ov02b10.toml",
};

static ssize_t hummer_cal_read(struct file *filp, struct kobject *kobj,
			       const struct bin_attribute *attr, char *buf,
			       loff_t off, size_t count)
{
	const struct hummer_cal_entry *entry =
		container_of(attr, struct hummer_cal_entry, attr);

	if (!entry->fw || off < 0 || off >= entry->fw->size)
		return 0;
	if (count > entry->fw->size - (size_t)off)
		count = entry->fw->size - (size_t)off;
	memcpy(buf, entry->fw->data + off, count);
	return count;
}

static int __init hummer_cal_init(void)
{
	int i, ret;

	hummer_cal_class = class_create("hummer_cal");
	if (IS_ERR(hummer_cal_class))
		return PTR_ERR(hummer_cal_class);

	hummer_cal_dev = device_create(hummer_cal_class, NULL, MKDEV(0, 0), NULL,
				       "braun");
	if (IS_ERR(hummer_cal_dev)) {
		class_destroy(hummer_cal_class);
		return PTR_ERR(hummer_cal_dev);
	}

	for (i = 0; i < HUMMER_CAL_COUNT; i++) {
		struct hummer_cal_entry *entry = &hummer_cal_entries[i];

		ret = request_firmware_direct(&entry->fw, hummer_cal_names[i],
					      hummer_cal_dev);
		if (ret) {
			entry->fw = NULL;
			dev_dbg(hummer_cal_dev, "no built-in %s (%d)\n",
				hummer_cal_names[i], ret);
			continue;
		}
		sysfs_bin_attr_init(&entry->attr);
		entry->attr.attr.name = hummer_cal_names[i];
		entry->attr.attr.mode = 0444;
		entry->attr.size = entry->fw->size;
		entry->attr.read = hummer_cal_read;
		ret = device_create_bin_file(hummer_cal_dev, &entry->attr);
		if (ret) {
			dev_warn(hummer_cal_dev, "failed to expose %s: %d\n",
				 hummer_cal_names[i], ret);
			release_firmware(entry->fw);
			entry->fw = NULL;
		}
	}
	return 0;
}
device_initcall(hummer_cal_init);
