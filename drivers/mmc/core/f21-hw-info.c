// SPDX-License-Identifier: GPL-2.0-only
/* Qin F21 Pro capacity ABI reconstructed from the supplied 4.19 kernel. */
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/mm.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/sysfs.h>

#include "f21-hw-info.h"

static unsigned int emmc_class;

void f21_set_emmc_size(const char *capacity)
{
	unsigned int size = 0;

	/* The stock code uses the integer part of the MMC size string. */
	while (*capacity >= '0' && *capacity <= '9')
		size = size * 10 + *capacity++ - '0';

	if (size > 0 && size < 20)
		size = 16;
	else if (size > 20 && size < 40)
		size = 32;
	else if (size > 40 && size < 60)
		size = 64;
	else if (size > 60 && size < 130)
		size = 128;

	WRITE_ONCE(emmc_class, size);
}

/* These decimal ranges and the gaps between them are part of the ABI. */
static int f21_ram_class(void)
{
	int kb = READ_ONCE(totalram_pages) << (PAGE_SHIFT - 10);

	if (kb < 1500000)
		return 1;
	if (kb >= 1600000 && kb < 2500000)
		return 2;
	if (kb >= 2600000 && kb < 3500000)
		return 3;
	if (kb >= 3600000 && kb < 4500000)
		return 4;
	return kb / 100000;
}

static ssize_t emmc_info_show(struct kobject *kobj, struct kobj_attribute *attr,
			      char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "emmc size = %d\n", READ_ONCE(emmc_class));
}

static ssize_t mem_info_show(struct kobject *kobj, struct kobj_attribute *attr,
			     char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "mem size = %d\n", f21_ram_class());
}

static int hardware_proc_show(struct seq_file *m, void *v)
{
	seq_printf(m, "ROM=%dGB,RAM=%dGB\n", READ_ONCE(emmc_class), f21_ram_class());
	return 0;
}

/* Preserve the published modes. Neither attribute has a store operation. */
static struct kobj_attribute emmc_size = __ATTR(emmc_size, 0644, emmc_info_show, NULL);
static struct kobj_attribute mem_size = __ATTR(mem_size, 0644, mem_info_show, NULL);

static struct attribute *hw_attrs[] = {
	&emmc_size.attr,
	&mem_size.attr,
	NULL,
};

static const struct attribute_group hw_group = {
	.attrs = hw_attrs,
};

static int __init hardware_info_init(void)
{
	struct kobject *obj;
	int ret;

	obj = kobject_create_and_add("hw_info", NULL);
	if (!obj)
		return -ENOMEM;
	ret = sysfs_create_group(obj, &hw_group);
	if (ret)
		goto put;
	if (proc_create_single("version_memInfo", 0660, NULL, hardware_proc_show))
		return 0;
	sysfs_remove_group(obj, &hw_group);
	ret = -ENOMEM;
put:
	kobject_put(obj);
	return ret;
}
device_initcall(hardware_info_init);
