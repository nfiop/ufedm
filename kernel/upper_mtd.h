/*
 * SPDX-License-Identifier: GPL-2.0-only
 * Copyright (c) 2026 Liav A
 */

#ifndef __MTD__UPPER_DEVICE
#define __MTD__UPPER_DEVICE

#include <linux/mtd/mtd.h>
#include <linux/mtd/nand.h>
#include <linux/types.h>

struct upper_mtd {
	struct nand_device base;
	struct mtd_info *backing;

	/* Upon initializing, this is set to 1.
	 * Then, the last user to drop it is the proxy ctl device
	 * when the destroy ioctl is called.
	 */
	refcount_t refs;

	struct mutex lock;
	bool dying;
};

void upper_mtd_set_callbacks(struct upper_mtd *dev);
void upper_mtd_set_virtual_dev_callbacks(struct upper_mtd *dev);

int upper_mtd_non_virtual_nand_dev_init(
    struct upper_mtd *dev, struct nand_device *backing);
int upper_mtd_virtual_nand_dev_init(
    struct upper_mtd *dev, const struct uapi_nand_memory_organization *memorg);

#endif
