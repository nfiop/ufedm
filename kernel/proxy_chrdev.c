/*
 * SPDX-License-Identifier: GPL-2.0-only
 * Copyright (c) 2026 Liav A
 */

#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/shmem_fs.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/vmalloc.h>

#include "eventfd.h"
#include "proxy_chrdev.h"
#include "proxy_io.h"

/* Imported from libufedm-dev */
#include "linux-proxy-mtd/proxy_ioctl.h"
#include "linux-proxy-mtd/proxy_queue.h"
#include "linux-proxy-mtd/shm_slot.h"

static int proxy_chrdev_open(struct inode *inode, struct file *filp)
{
	dev_t dev = inode->i_rdev;
	int minor = MINOR(dev);
	struct ufedm_proxy_device *proxy_dev;

	proxy_dev = proxy_device_get(minor);
	if (!proxy_dev)
		return -ENODEV;

	mutex_lock(&proxy_dev->shm_mapping.lock);

	if (proxy_dev->shm_mapping.revoked) {
		mutex_unlock(&proxy_dev->shm_mapping.lock);
		proxy_device_put(proxy_dev);
		return -EIO;
	}

	mutex_unlock(&proxy_dev->shm_mapping.lock);

	// Don't allow opening more than once, as we can't really
	// handle multiple clients anyway.
	if (atomic_cmpxchg(&proxy_dev->already_open, 0, 1)) {
		proxy_device_put(proxy_dev);
		return -EBUSY;
	}

	filp->private_data = proxy_dev;
	return 0;
}

static int proxy_chrdev_release(struct inode *inode, struct file *filp)
{
	struct ufedm_proxy_device *proxy_dev = filp->private_data;
	atomic_set(&proxy_dev->already_open, 0);
	proxy_device_put(proxy_dev);
	return 0;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
static int proxy_chrdev_mmap_prepare(struct vm_area_desc *desc)
{
	int ret;
	struct file *filp = desc->file;
	struct ufedm_proxy_device *dev = filp->private_data;
	u64 max_size = PAGE_ALIGN(dev->shm_info.total_buf_size);
	unsigned long len = desc->end - desc->start;

	if (!dev->shm_mapping.filp->f_op->mmap_prepare) {
		return -EOPNOTSUPP;
	}

	if (len > max_size) {
		return -EINVAL;
	}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 0, 0)
	if (!vma_flags_test(&desc->vma_flags, VMA_SHARED_BIT)) {
#else
	if (!(desc->vm_flags & VM_SHARED)) {
#endif
		pr_warn_ratelimited(
		    "ufedm_proxy: failed to mmap, only MAP_SHARED allowed\n");
		return -EINVAL;
	}

	mutex_lock(&dev->shm_mapping.lock);

	if (dev->shm_mapping.revoked) {
		mutex_unlock(&dev->shm_mapping.lock);
		return -EIO;
	}

	desc->vm_file = dev->shm_mapping.filp;
	/*
	 * According to (very nice) people in the Linux kernel mailing list,
	 * I need to donate a ref if I replace the vm_file with something else.
	 * In case of failure somewhere else, the memory subsystem will ensure
	 * to drop it without me worrying about it.
	 */
	get_file(dev->shm_mapping.filp);

	ret = desc->vm_file->f_op->mmap_prepare(desc);

	mutex_unlock(&dev->shm_mapping.lock);
	return ret;
}
#else
static int proxy_chrdev_mmap(struct file *filp, struct vm_area_struct *vma)
{
	int ret;
	struct ufedm_proxy_device *dev = filp->private_data;
	u64 offset = (u64)vma->vm_pgoff << PAGE_SHIFT;
	u64 len = vma->vm_end - vma->vm_start;

	u64 max_size = PAGE_ALIGN(dev->shm_info.total_buf_size);

	if (offset + len > max_size) {
		pr_warn_ratelimited("ufedm_proxy: failed to mmap, (off %llu + "
				    "len %llu) > max_size %llu\n",
		    offset, len, max_size);
		return -EINVAL;
	}

	/* We only support MAP_SHARED semantics. MAP_PRIVATE will require
	 * each process to hold its own pages and mapping, therefore not
	 * allowing the driver to eventually revoke the mappings from any
	 * process that has a memory mapping on this device.
	 */
	if (!(vma->vm_flags & VM_SHARED)) {
		pr_warn_ratelimited(
		    "ufedm_proxy: failed to mmap, only MAP_SHARED allowed\n");
		return -EINVAL;
	}

	mutex_lock(&dev->shm_mapping.lock);

	/*
	 * CRITICAL RACE PROTECTION HERE:
	 * Prevent mmap after revoke (during device removal & module
	 * teardown)
	 */
	if (dev->shm_mapping.revoked) {
		mutex_unlock(&dev->shm_mapping.lock);
		return -EIO;
	}

	/*
	 * Delegate to shmem file mapping f_op function now.
	 * This ensures proper address_space + MM tracking!
	 */

	if (!dev->shm_mapping.filp->f_op->mmap) {
		mutex_unlock(&dev->shm_mapping.lock);
		return -EOPNOTSUPP;
	}

	vma_set_file(vma, dev->shm_mapping.filp);

	ret = dev->shm_mapping.filp->f_op->mmap(dev->shm_mapping.filp, vma);

	mutex_unlock(&dev->shm_mapping.lock);
	return ret;
}
#endif

static long proxy_chrdev_ioctl(
    struct file *filp, unsigned int cmd, unsigned long arg)
{
	int ret;
	struct ufedm_proxy_device *proxy_dev = filp->private_data;
	struct mtd_info *backing;

	WARN_ON(proxy_dev == NULL);
	if (proxy_dev == NULL)
		return -EIO;

	backing = proxy_dev->backing_dev;

	switch (cmd) {
	case PROXY_IOC_GET_STATS: {
		if (copy_to_user((void __user *)arg, &proxy_dev->stats,
			sizeof(struct proxy_stats))) {
			ret = -EFAULT;
			goto exit;
		}

		ret = 0;
		goto exit;
	}
	case PROXY_IOC_GET_SHM_INFO: {
		if (copy_to_user((void __user *)arg, &proxy_dev->shm_info,
			sizeof(struct proxy_shm_info))) {
			ret = -EFAULT;
			goto exit;
		}

		ret = 0;
		goto exit;
	}

	case PROXY_IOC_GET_MTD_INFO: {
		if (copy_to_user((void __user *)arg, &proxy_dev->mtd_info,
			sizeof(struct proxy_mtd_info))) {
			ret = -EINVAL;
			goto exit;
		}

		ret = 0;
		goto exit;
	}

	case PROXY_IOC_GET_QUEUE_INFO: {
		struct proxy_shm_queue_info tmp;
		if (copy_from_user(&tmp, (int __user *)arg,
			sizeof(struct proxy_shm_queue_info)))
			return -EFAULT;

		ret = proxy_device_fill_queue_info(proxy_dev, &tmp);
		if (ret < 0)
			goto exit;

		if (copy_to_user((void __user *)arg, &tmp, sizeof(tmp))) {
			ret = -EINVAL;
			goto exit;
		}

		ret = 0;
		goto exit;
	}

	case PROXY_IOC_ACK: {
		struct proxy_ack tmp;
		if (copy_from_user(
			&tmp, (int __user *)arg, sizeof(struct proxy_ack)))
			return -EFAULT;

		ret = proxy_device_ack_request(proxy_dev, &tmp);
		goto exit;
	}

	case PROXY_IOC_NACK: {
		struct proxy_nack tmp;
		if (copy_from_user(
			&tmp, (int __user *)arg, sizeof(struct proxy_nack)))
			return -EFAULT;

		ret = proxy_device_nack_request(proxy_dev, &tmp);
		goto exit;
	}

	case PROXY_IOC_REGISTER_EVENTFD: {
		struct proxy_register_eventfd tmp;
		if (copy_from_user(&tmp, (int __user *)arg,
			sizeof(struct proxy_register_eventfd)))
			return -EFAULT;
		struct protected_eventfd_ctx *ctx = NULL;

		if (tmp.type != PROXY_QUEUE_TYPE_READ &&
		    tmp.type != PROXY_QUEUE_TYPE_WRITE)
			return -EINVAL;

		ctx = proxy_eventfd_ctx_based_on_type_and_slot(
		    proxy_dev, tmp.type, tmp.slot_idx);

		if (ctx == NULL) {
			ret = -EINVAL;
			goto exit;
		}

		ret = proxy_eventfd_ctx_register(ctx, tmp.fd);
		goto exit;
	}

	case PROXY_IOC_UNREGISTER_EVENTFD: {
		struct proxy_unregister_eventfd tmp;
		if (copy_from_user(&tmp, (int __user *)arg,
			sizeof(struct proxy_unregister_eventfd)))
			return -EFAULT;
		struct protected_eventfd_ctx *ctx = NULL;

		if (tmp.type != PROXY_QUEUE_TYPE_READ &&
		    tmp.type != PROXY_QUEUE_TYPE_WRITE)
			return -EINVAL;

		ctx = proxy_eventfd_ctx_based_on_type_and_slot(
		    proxy_dev, tmp.type, tmp.slot_idx);

		if (ctx == NULL) {
			ret = -EINVAL;
			goto exit;
		}

		proxy_eventfd_ctx_unregister(ctx);
		ret = 0;
		goto exit;
	}

	case PROXY_IOC_UPPER_MTD_WRITE: {
		struct proxy_upper_mtd_write_req tmp;
		if (copy_from_user(&tmp, (int __user *)arg,
			sizeof(struct proxy_upper_mtd_write_req)))
			return -EFAULT;

		ret = proxy_device_upper_write(proxy_dev, &tmp);
		if (ret < 0)
			goto exit;

		tmp.retlen = ret;

		if (copy_to_user((void __user *)arg, &tmp, sizeof(tmp))) {
			ret = -EFAULT;
			goto exit;
		}

		ret = 0;
		goto exit;
	};

	case PROXY_IOC_UPPER_MTD_READ: {
		struct proxy_upper_mtd_read_req tmp;
		if (copy_from_user(&tmp, (int __user *)arg, sizeof(tmp)))
			return -EFAULT;

		ret = proxy_device_upper_read(proxy_dev, &tmp);
		if (ret < 0)
			goto exit;

		tmp.retlen = ret;

		if (copy_to_user((void __user *)arg, &tmp, sizeof(tmp))) {
			ret = -EFAULT;
			goto exit;
		}

		ret = 0;
		goto exit;
	};

	case PROXY_IOC_MTD_ERASE: {
		struct proxy_mtd_erase_req tmp;
		if (copy_from_user(&tmp, (int __user *)arg,
			sizeof(struct proxy_mtd_erase_req)))
			return -EFAULT;
		ret = proxy_device_erase_backing_mtd(proxy_dev, &tmp);
		goto exit;
	};

	default:
		ret = -EINVAL;
		goto exit;
	}

exit:
	return ret;
}

static const struct file_operations fops = {
    .owner = THIS_MODULE,
    .open = proxy_chrdev_open,
    .release = proxy_chrdev_release,

/* FIXME: Sadly, from kernel 6.19, there's no .mmap callback anymore
 * so we need to use .mmap_prepare - remove this once we can ignore
 * old kernels...
 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
    .mmap_prepare = proxy_chrdev_mmap_prepare,
#else
    .mmap = proxy_chrdev_mmap,
#endif

    .unlocked_ioctl = proxy_chrdev_ioctl,
};

int proxy_chrdev_create(struct ufedm_proxy_device *dev)
{
	cdev_init(&dev->proxy_cdev, &fops);
	dev->proxy_cdev.owner = THIS_MODULE;

	/* This also makes the cdev hold a reference to the device, so it
	 * can't be freed while the kernel still uses the cdev.
	 */
	return cdev_device_add(&dev->proxy_cdev, &dev->device);
}

void proxy_chrdev_destory(struct ufedm_proxy_device *dev)
{
	cdev_device_del(&dev->proxy_cdev, &dev->device);
}
