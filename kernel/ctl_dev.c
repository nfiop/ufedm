/*
 * SPDX-License-Identifier: GPL-2.0-only
 * Copyright (c) 2026 Liav A
 */

#include <asm-generic/errno.h>
#include <linux/cdev.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mtd/rawnand.h>
#include <linux/mtd/spinand.h>
#include <linux/shmem_fs.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/vmalloc.h>

/* Imported from libufedm-dev */
#include "linux-proxy-mtd/defs.h"
#include "linux-proxy-mtd/proxy_ctl_ioctl.h"

#include "ctl_aux.h"
#include "ctl_dev.h"
#include "proxy_device.h"

#define PROXY_CTL_DEVICE_NAME "ufedm_proxyctl"

struct ufedm_proxy_ctl_device {
	struct device *device;

	struct cdev ctl_cdev;

	atomic_t already_open;
};

struct proxy_ctl_dev_class {
	struct class *device_class;
	struct ufedm_proxy_ctl_device dev;
	dev_t devno;
};

static struct proxy_ctl_dev_class s_proxy_ctl_dev_class;

static int proxy_ctl_chrdev_open(struct inode *inode, struct file *filp)
{
	// Don't allow opening more than once, as we can't really
	// handle multiple clients anyway.
	if (atomic_cmpxchg(&s_proxy_ctl_dev_class.dev.already_open, 0, 1)) {
		return -EBUSY;
	}

	filp->private_data = &s_proxy_ctl_dev_class.dev;
	proxy_ctl_aux_connect();
	return 0;
}

static int proxy_ctl_chrdev_release(struct inode *inode, struct file *filp)
{
	struct ufedm_proxy_ctl_device *dev = filp->private_data;

	/* Do this before allowing the next open */
	proxy_ctl_aux_disconnect();
	atomic_set(&dev->already_open, 0);
	return 0;
}

static bool spans_whole_master(struct mtd_info *mtd, struct mtd_info *master)
{
	/* The size in SLC mode is different from the real one */
	if (mtd->flags & MTD_SLC_ON_MLC_EMULATION)
		return false;

	return mtd_get_master_ofs(mtd, 0) == 0 && mtd->size == master->size;
}

static bool master_has_multiple_partitions(struct mtd_info *master)
{
	struct mtd_info *part;
	unsigned int count = 0;

	mutex_lock(&master->master.partitions_lock);
	list_for_each_entry(part, &master->partitions, part.node) count++;
	mutex_unlock(&master->master.partitions_lock);

	return count != 1;
}

static int open_backing_mtd_device(struct backing_chip *chip, uint mtd_index)
{
	struct nand_chip *nand_chip;
	struct nand_device *nanddev;

	/* We call this __master to distinguish this - we don't hold
	 * a refcount on the "master" in any case here explicitly.
	 */
	struct mtd_info *__master;
	struct mtd_info *mtd;

	mtd = get_mtd_device(NULL, mtd_index);
	if (IS_ERR(mtd)) {
		pr_err("ufedm: failed to open mtd%d\n", mtd_index);
		return PTR_ERR(mtd);
	}

	/* The runtime check only works while ufedm is a loadable module.
	 * If it were ever built into the kernel, THIS_MODULE would be NULL.
	 * Every built-in NAND driver has a NULL owner too, so the check would
	 * reject real chips.
	 * That isn't a problem for an out-of-tree module like ours though.
	 */
#ifndef MODULE
#error "ufedm can only be built as a loadable module right now"
#endif
	if (mtd->owner == THIS_MODULE) {
		pr_err("ufedm: failed to open mtd%d - rejecting opening proxy "
		       "MTDs as a backing\n",
		    mtd_index);
		put_mtd_device(mtd);
		return -EINVAL;
	}

	/* This should not increment the refcount on the master, in case
	 * we don't hold it already!
	 * We also do allow attaching to partitions that span over their entire
	 * master range, because apparently many Linux distributions don't use
	 * CONFIG_MTD_PARTITIONED_MASTER option, so we are left with no
	 * user-exposed master MTD.
	 */
	__master = mtd_get_master(mtd);
	if (mtd != __master) {
		if (!spans_whole_master(mtd, __master)) {
			pr_err("ufedm: failed to open mtd%d, is not a master "
			       "MTD, nor "
			       "a partition that spans it!\n",
			    mtd_index);
			put_mtd_device(mtd);
			return -EOPNOTSUPP;
		}

		if (master_has_multiple_partitions(__master)) {
			pr_warn_ratelimited(
			    "ufedm: chosen mtd%d is a partition and its "
			    "master has more partitions. You have been "
			    "warned.\n",
			    mtd_index);
		}
	}

	chip->ref_mtd = mtd;
	mtd = __master;

	if (!(mtd->type == MTD_NANDFLASH || mtd->type == MTD_MLCNANDFLASH)) {
		pr_err(
		    "ufedm: failed to open mtd%d, is not a NAND flash chip!\n",
		    mtd_index);
		put_mtd_device(chip->ref_mtd);
		return -EINVAL;
	}

	nanddev = mtd_to_nanddev(mtd);

	/*
	 * In kernel 6.16.8 we don't have a type variable for SPI NAND or
	 * raw flash chips.
	 * However, by looking at drivers/mtd/nand/raw/nand_base.c and
	 * drivers/mtd/nand/spi/core.c files we can see:
	 * ```c
	 * nand->ecc.defaults.engine_type = NAND_ECC_ENGINE_TYPE_ON_HOST;
	 * ```
	 * against -
	 * ```c
	 * nand->ecc.defaults.engine_type = NAND_ECC_ENGINE_TYPE_ON_DIE;
	 * ```
	 * respectively. And that's it. Nothing else sets it.
	 * So we can infer based the default ECC engine if we handle a SPI
	 * NAND flash chip or not.
	 */
	if (nanddev->ecc.defaults.engine_type == NAND_ECC_ENGINE_TYPE_ON_HOST) {
		nand_chip = mtd_to_nand(mtd);
		/* We don't support NAND flash chips that need scrambling right
		 * now. In case you still need to do I/O on such chip through
		 * this module, consider re-compilation of the kernel for
		 * actually disabling this flag temporarily and then re-try.
		 */
		if ((nand_chip->options & NAND_NEED_SCRAMBLING)) {
			pr_err("ufedm: failed to open mtd%d, requires "
			       "scrambling from the controller driver!\n",
			    mtd_index);
			put_mtd_device(chip->ref_mtd);
			return -EINVAL;
		}
	}

	chip->master_nand = nanddev;

	if (chip->ref_mtd != nanddev_to_mtd(chip->master_nand)) {
		pr_info("ufedm: opened NAND partition, mtd%d (%s)\n",
		    chip->ref_mtd->index, mtd->name);
	} else {
		pr_info("ufedm: opened NAND device, mtd%d (%s)\n",
		    chip->ref_mtd->index, mtd->name);
	}
	return 0;
}

static long proxy_ctl_chrdev_ioctl(
    struct file *filp, unsigned int cmd, unsigned long arg)
{
	int ret;

	switch (cmd) {
	case PROXY_CTL_IOC_CREATE_MTD: {
		struct backing_chip chip;
		struct proxy_mtd_attach_desc tmp;

		if (copy_from_user(&tmp, (int __user *)arg, sizeof(tmp)))
			return -EFAULT;

		ret = open_backing_mtd_device(&chip, tmp.backing_mtd_index);
		if (ret < 0) {
			goto exit;
		}

		/* We actually donate a ref to the backing MTD, so it's
		 * responsible for dropping that ref if it failed.
		 */
		ret = proxy_device_add_new_non_virtual_device(
		    &tmp.new_proxy_dev_index, &chip);
		if (ret < 0) {
			goto exit;
		}

		if (copy_to_user((void __user *)arg, &tmp, sizeof(tmp))) {
			/* This is weird, but it can fail, in which such case,
			 * we just go on */
			if (proxy_device_try_put_last(tmp.new_proxy_dev_index) <
			    0) {
				pr_warn("ufedm: copy_to_user failed, and some "
					"user already opened the proxy dev");
			}
			ret = -EFAULT;
			goto exit;
		}

		ret = 0;
		goto exit;
	}

	case PROXY_CTL_IOC_CREATE_VIRTUAL_MTD: {
		struct proxy_virtual_nand_device_desc tmp;

		if (copy_from_user(&tmp, (int __user *)arg, sizeof(tmp)))
			return -EFAULT;

		ret = proxy_device_add_new_virtual_device(
		    &tmp.new_index.proxy_dev_index, &tmp.memorg);
		if (ret < 0) {
			goto exit;
		}

		if (copy_to_user((void __user *)arg, &tmp, sizeof(tmp))) {
			/* This is weird, but it can fail, in which such case,
			 * we just go on */
			if (proxy_device_try_put_last(
				tmp.new_index.proxy_dev_index) < 0) {
				pr_warn("ufedm: copy_to_user failed, and some "
					"user already opened the proxy dev");
			}
			ret = -EFAULT;
			goto exit;
		}

		ret = 0;
		goto exit;
	}

	case PROXY_CTL_IOC_GET_BACKING_MTD_INFO: {
		/* Not implemented yet. */
		return -EOPNOTSUPP;
	}

	case PROXY_CTL_IOC_DESTROY_MTD: {
		struct proxy_mtd_index_desc tmp;
		if (copy_from_user(&tmp, (int __user *)arg, sizeof(tmp)))
			return -EFAULT;

		ret = proxy_device_try_put_last(tmp.proxy_dev_index);
		goto exit;
	}

	default:
		ret = -EINVAL;
		goto exit;
	}

exit:
	return ret;
}

static const struct file_operations fops = {
    .owner = THIS_MODULE,
    .open = proxy_ctl_chrdev_open,
    .release = proxy_ctl_chrdev_release,
    .read = proxy_ctl_aux_read,
    .write = proxy_ctl_aux_write,
    .poll = proxy_ctl_aux_poll,
    .unlocked_ioctl = proxy_ctl_chrdev_ioctl,
};

int proxy_ctl_device_create(void)
{
	int ret;
	struct ufedm_proxy_ctl_device *dev = &s_proxy_ctl_dev_class.dev;
	struct proxy_ctl_dev_class *dev_class = &s_proxy_ctl_dev_class;

	dev_class->device_class = class_create(PROXY_CTL_DEVICE_NAME);
	if (IS_ERR(dev_class->device_class)) {
		ret = PTR_ERR(dev_class->device_class);
		goto exit;
	}

	ret =
	    alloc_chrdev_region(&dev_class->devno, 0, 1, PROXY_CTL_DEVICE_NAME);
	if (ret != 0)
		goto failed_chrdev_region_alloc;

	cdev_init(&dev->ctl_cdev, &fops);
	dev->ctl_cdev.owner = THIS_MODULE;

	ret = cdev_add(&dev->ctl_cdev, dev_class->devno, 1);
	if (ret != 0)
		goto error_cdev_add;

	dev->device = device_create(dev_class->device_class, NULL,
	    dev_class->devno, NULL, "ufedm_proxyctl");

	if (IS_ERR(dev->device)) {
		pr_err("ufedm: proxy_ctl_device_create failed\n");
		ret = PTR_ERR(dev->device);
		goto delete_chrdev;
	}

	pr_info("ufedm: registered proxyctl class, major=%d\n",
	    MAJOR(dev_class->devno));

	return 0;
delete_chrdev:
	cdev_del(&s_proxy_ctl_dev_class.dev.ctl_cdev);
error_cdev_add:
	unregister_chrdev_region(dev_class->devno, 1);
failed_chrdev_region_alloc:
	class_destroy(dev_class->device_class);
exit:
	return ret;
}

void proxy_ctl_device_create_destroy(void)
{
	device_destroy(
	    s_proxy_ctl_dev_class.device_class, s_proxy_ctl_dev_class.devno);
	cdev_del(&s_proxy_ctl_dev_class.dev.ctl_cdev);
	unregister_chrdev_region(s_proxy_ctl_dev_class.devno, 1);
	class_destroy(s_proxy_ctl_dev_class.device_class);
}
