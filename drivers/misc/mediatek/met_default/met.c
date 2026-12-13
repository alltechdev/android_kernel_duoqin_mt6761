// SPDX-License-Identifier: GPL-2.0-only
/*
 * F21 MET_DEFAULT source reconstruction.
 * Copyright (c) 2026 alltechdev
 *
 * Reconstructed from the observable behavior of the owner's supplied GPL
 * met.ko. Its complete executable functions consist of a printk followed by
 * return 0, and an empty exit function. Zero-filled linker placeholders do not
 * contain additional instructions. This specific module has no profiling
 * implementation; that does not classify other MET components in the kernel.
 * The MODULE_AUTHOR field preserves stock binary metadata, not authorship of
 * this newly written source.
 */
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>

static int __init f21_met_init(void)
{
	pr_info("Hello MET default module\n");
	return 0;
}

static void __exit f21_met_exit(void)
{
}

module_init(f21_met_init);
module_exit(f21_met_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("DT_DM5");
MODULE_DESCRIPTION("MET_DEFAULT");
