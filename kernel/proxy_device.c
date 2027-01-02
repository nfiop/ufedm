/*
 * SPDX-License-Identifier: GPL-2.0-only
 * Copyright (c) 2026 Liav A
 */

#include <linux/cdev.h>
#include <linux/fs.h>
#include <linux/log2.h>
#include <linux/mutex.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/xarray.h>

#include <linux/mtd/rawnand.h>
#include <linux/mtd/spinand.h>

#include "proxy_chrdev.h"
#include "proxy_device.h"
#include "proxy_io.h"
#include "proxy_shm.h"

/* Imported from libufedm-dev */
#include "linux-proxy-mtd/defs.h"

struct proxy_dev_class {
	struct class *device_class;
	dev_t devno;
};

static DEFINE_XARRAY_ALLOC(devices);
static DEFINE_MUTEX(devices_lock);
static struct proxy_dev_class s_proxy_dev_class;

static void proxy_device_fill_shm_info(
    struct ufedm_proxy_device *dev, struct proxy_shm_info *p)
{
	p->proto_ver = 0;
	p->slot_size = sizeof(struct shared_mem_slot) + dev->page_data_size +
		       dev->page_oob_size;
	p->queues_count = PROXY_MAX_QUEUES_COUNT;

	memset(p->reserved, 0, sizeof(__u32) * 6);
}

static void proxy_device_set_total_shm_buf_size(
    struct ufedm_proxy_device *dev, struct proxy_shm_info *p)
{
	size_t queue_idx;
	p->total_buf_size = 0;

	for (queue_idx = 0; queue_idx < p->queues_count; queue_idx++) {
		p->total_buf_size +=
		    dev->queues[queue_idx].info.slots_count * p->slot_size;
	}
}

static void proxy_device_release(struct device *device)
{
	struct ufedm_proxy_device *dev =
	    container_of(device, struct ufedm_proxy_device, device);

	/* Frees the table that nanddev_init() allocated, if there is one */
	nanddev_cleanup(&dev->upper_mtd_dev.base);
	kfree(dev);
}

static int proxy_device_create_locked(struct ufedm_proxy_device *dev)
{
	int ret;

	mutex_init(&dev->shm_mapping.lock);
	atomic_set(&dev->already_open, 0);
	dev->ready = false;

	proxy_device_fill_shm_info(dev, &dev->shm_info);

	ret = init_io_queues(dev);
	if (ret < 0)
		goto exit;

	// Now that we know the sizes of each queue, we can fill this
	// field safely.
	proxy_device_set_total_shm_buf_size(dev, &dev->shm_info);
	BUG_ON(dev->shm_info.total_buf_size == 0);

	ret = proxy_device_init_shared_memory(dev);
	if (ret != 0)
		goto revert_io_queues;

	ret = start_io_watchdog_threads(dev);
	if (ret != 0)
		goto delete_shared_memory;

	ret = proxy_chrdev_create(dev);
	if (ret != 0) {
		pr_err("ufedm: failed to add the proxy device node\n");
		goto stop_io_threads;
	}

	// FIXME: Maybe consider to use refs == 0 as "not ready flag"
	refcount_set(&dev->upper_mtd_dev.refs, 1);
	dev->ready = true;

	return 0;

stop_io_threads:
	stop_io_watchdog_threads(dev);

delete_shared_memory:
	proxy_device_destroy_shared_memory(&dev->shm_mapping);

revert_io_queues:
	destroy_io_queues(dev);

exit:
	return ret;
}

static void proxy_device_destroy(struct ufedm_proxy_device *dev)
{
	// We don't drop a refcount to the backing_dev pointer of a backing
	// MTD device here, we allow the module to do this later on during
	// removal.

	proxy_chrdev_destory(dev);
	stop_io_watchdog_threads(dev);

	proxy_device_destroy_shared_memory(&dev->shm_mapping);
	destroy_io_queues(dev);

	put_backing_chip(&dev->backing_dev);
}

static int upper_mtd_create_device(struct upper_mtd *dev,
    struct backing_chip *chip, struct ufedm_proxy_device *proxy_dev)
{
	int ret;
	struct mtd_info *mtd;
	struct mtd_info *backing_nand_mtd = nanddev_to_mtd(chip->master_nand);
	mutex_init(&dev->lock);

	if (backing_nand_mtd->numeraseregions != 0) {
		pr_err("ufedm: backing MTD has different erasesizes, which we "
		       "don't support currently\n");
		return -EINVAL;
	}

	/* This is probably not possible to happen on a NAND flash MTD, but
	 * it's better to check this to ensure we don't really miss something
	 * and crash the kernel.
	 */
	if (!backing_nand_mtd->_read_oob || !backing_nand_mtd->_write_oob) {
		pr_err("ufedm: failed to register upper MTD on an MTD which "
		       "doesn't support _read_oob or _write_oob callbacks\n");
		return -EOPNOTSUPP;
	}

	mtd = nanddev_to_mtd(&dev->base);
	dev->backing = backing_nand_mtd;

	ret = upper_mtd_non_virtual_nand_dev_init(dev, chip->master_nand);
	if (ret != 0)
		return ret;

	/* Basic identity */
	mtd->name = "upper-mtd";
	mtd->flags =
	    chip->ref_mtd->flags; // Only inherit flags of referenced MTD
	mtd->size = backing_nand_mtd->size;
	mtd->erasesize = backing_nand_mtd->erasesize;
	mtd->writesize = backing_nand_mtd->writesize;

	upper_mtd_set_callbacks(dev);
	mtd->owner = THIS_MODULE;

	/* oobsize is initialized by nanddev_init, but I/O operations, in
	 * MTD_AUTO_OOB mode, might check oobavail instead.
	 * The important thing is to remember that we remain in control, and
	 * adjusting the OOB "available" range in runtime is not something we
	 * would want to do, but reporting a different size is possible.
	 * See upper_mtd read callback to learn more about such scenario.
	 */
	mtd->oobavail = mtd->oobsize;

	mtd->priv = proxy_dev;

	ret = mtd_device_register(mtd, NULL, 0);
	if (ret != 0) {
		pr_err("ufedm: failed to register upper MTD\n");
		return ret;
	}

	return 0;
}

static void init_mtd_info(
    struct ufedm_proxy_device *dev, struct backing_chip *chip)
{
	struct mtd_info *master_backing = nanddev_to_mtd(chip->master_nand);

	// FIXME: I don't really like the mix of nanddev_* API and
	// MTD struct mtd_info fields here. We should use the nanddev API
	// exclusively.
	dev->mtd_info.backing_mtd_index = chip->ref_mtd->index;
	dev->mtd_info.flash_page_size =
	    master_backing->writesize + master_backing->oobsize;
	dev->mtd_info.flash_oob_size =
	    nanddev_per_page_oobsize(chip->master_nand);
	dev->mtd_info.flash_pages_per_sector_cnt =
	    nanddev_pages_per_eraseblock(chip->master_nand);
	dev->mtd_info.flash_erase_sector_size = master_backing->erasesize;
	dev->mtd_info.flash_size = master_backing->size;
	dev->mtd_info.flash_sectors_cnt =
	    nanddev_neraseblocks(chip->master_nand);
	memset(dev->mtd_info.reserved, 0, sizeof(__u32) * 3);
}

static void remove_device_from_array(unsigned long id)
{
	struct ufedm_proxy_device *dev;
	dev = xa_erase(&devices, id);
	if (dev)
		put_device(&dev->device);
}

/* Attaching is rare and there can't be more proxies than MTDs, so a plain
 * iteration is enough. Each proxy holds a reference to its backing MTD, so
 * comparing pointers is safe.
 */
static bool backing_mtd_in_use_locked(const struct backing_chip *chip)
{
	struct ufedm_proxy_device *dev;
	unsigned long index;

	lockdep_assert_held(&devices_lock);

	xa_for_each(&devices, index, dev)
	{
		/* Compare master MTDs, partitions are not interesting. */
		if (dev->backing_dev.master_nand == chip->master_nand)
			return true;
	}

	return false;
}

static int proxy_device_initialize_internals(
    struct ufedm_proxy_device *dev, u32 new_id, const struct backing_chip *chip)
{
	dev->id = new_id;

	if (chip) {
		dev->backing_dev.master_nand = chip->master_nand;
		dev->backing_dev.ref_mtd = chip->ref_mtd;
	}

	dev->devno = MKDEV(MAJOR(s_proxy_dev_class.devno), new_id);
	dev->device.devt = dev->devno;
	return dev_set_name(&dev->device, "ufedm_proxy%u", new_id);
}

int proxy_device_add_new_non_virtual_device(u32 *id, struct backing_chip *chip)
{
	int ret;
	u32 new_id;
	struct ufedm_proxy_device *dev;
	struct mtd_info *backing_nand_mtd = chip->ref_mtd;

	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev) {
		put_backing_chip(chip);
		return -ENOMEM;
	}

	/* From now on, only put_device() may free this struct. */
	device_initialize(&dev->device);
	dev->device.class = s_proxy_dev_class.device_class;
	dev->device.release = proxy_device_release;

	mutex_lock(&devices_lock);

	/* Keep this in the same locked section as xa_alloc, otherwise two
	 * concurrent attaches could both pass the check.
	 */
	if (backing_mtd_in_use_locked(chip)) {
		pr_err("ufedm: mtd%d already has a proxy device\n",
		    backing_nand_mtd->index);
		ret = -EEXIST;
		goto failed_unlock;
	}

	ret =
	    xa_alloc(&devices, &new_id, dev, XA_LIMIT(0, UINT_MAX), GFP_KERNEL);
	if (ret != 0) {
		goto failed_unlock;
	}

	/* Set this before the upper MTD is registered, as it can be used
	 * immediately after that.
	 */
	ret = proxy_device_initialize_internals(dev, new_id, chip);
	if (ret != 0)
		goto failed_proxy_device_create;

	/* Data bytes per page, OOB size not included */
	dev->page_data_size = nanddev_page_size(chip->master_nand);
	dev->page_oob_size = nanddev_per_page_oobsize(chip->master_nand);

	init_mtd_info(dev, chip);
	ret = proxy_device_create_locked(dev);
	if (ret != 0)
		goto failed_proxy_device_create;

	ret = upper_mtd_create_device(&dev->upper_mtd_dev, chip, dev);
	if (ret != 0) {
		proxy_device_destroy(dev);
		remove_device_from_array(new_id);
		mutex_unlock(&devices_lock);
		return ret;
	}

	*id = new_id;

	mutex_unlock(&devices_lock);
	return 0;

failed_proxy_device_create:
	xa_erase(&devices, new_id);
failed_unlock:
	mutex_unlock(&devices_lock);
	put_backing_chip(chip);
	put_device(&dev->device);
	return ret;
}

static int verify_nand_memory_organization(
    const struct uapi_nand_memory_organization *memorg)
{
	u32 total_page_size;
	u32 erasesize;
	u32 total_pages;

	if ((memorg->pages_per_eraseblock == 0) || (memorg->eraseblocks_cnt == 0))
		return -EINVAL;

	if (memorg->eraseblocks_cnt > SZ_1M)
        return -EINVAL;

	if (memorg->page_datasize < 512 || memorg->page_datasize > SZ_16K ||
	    !is_power_of_2(memorg->page_datasize))
		return -EINVAL;

	/* The I/O path relies on having OOB bytes */
	if (memorg->page_oobsize == 0 ||
	    memorg->page_oobsize > memorg->page_datasize)
		return -EINVAL;

	if (check_add_overflow(
		memorg->page_datasize, memorg->page_oobsize, &total_page_size))
		return -EINVAL;

	if (check_mul_overflow(
		total_page_size, memorg->pages_per_eraseblock, &erasesize))
		return -EINVAL;

	if (check_mul_overflow(memorg->pages_per_eraseblock,
		memorg->eraseblocks_cnt, &total_pages))
		return -EINVAL;

	return 0;
}

static int upper_mtd_create_virtual_device(struct upper_mtd *dev,
    struct ufedm_proxy_device *proxy_dev,
    const struct uapi_nand_memory_organization *memorg)
{
	int ret;
	struct mtd_info *mtd;
	mutex_init(&dev->lock);

	ret = upper_mtd_virtual_nand_dev_init(dev, memorg);
	if (ret != 0)
		return ret;

	mtd = nanddev_to_mtd(&dev->base);

	/* Basic identity */
	mtd->name = "upper-mtd";
	mtd->flags = MTD_WRITEABLE;
	mtd->erasesize = memorg->pages_per_eraseblock * memorg->page_datasize;
	mtd->writesize = memorg->page_datasize;
	mtd->size = mul_u32_u32(memorg->eraseblocks_cnt, mtd->erasesize);

	upper_mtd_set_callbacks(dev);
	mtd->owner = THIS_MODULE;

	/* oobsize is initialized by nanddev_init, but I/O operations, in
	 * MTD_AUTO_OOB mode, might check oobavail instead.
	 * The important thing is to remember that we remain in control, and
	 * adjusting the OOB "available" range in runtime is not something we
	 * would want to do, but reporting a different size is possible.
	 * See upper_mtd read callback to learn more about such scenario.
	 */
	mtd->oobavail = mtd->oobsize = memorg->page_oobsize;

	mtd->priv = proxy_dev;

	ret = mtd_device_register(mtd, NULL, 0);
	if (ret != 0) {
		pr_err("ufedm: failed to register upper MTD\n");
		return ret;
	}

	return 0;
}

static void init_mtd_info_with_uapi_src(struct ufedm_proxy_device *dev,
    const struct uapi_nand_memory_organization *memorg)
{
	u64 total_size;

	/* Sentinel value */
	dev->mtd_info.backing_mtd_index = (u32)-1;

	dev->mtd_info.flash_page_size =
	    memorg->page_datasize + memorg->page_oobsize;
	dev->mtd_info.flash_oob_size = memorg->page_oobsize;
	dev->mtd_info.flash_pages_per_sector_cnt = memorg->pages_per_eraseblock;
	dev->mtd_info.flash_erase_sector_size =
	    memorg->pages_per_eraseblock * memorg->page_datasize;
	dev->mtd_info.flash_sectors_cnt = memorg->eraseblocks_cnt;

	total_size = mul_u32_u32(
	    memorg->eraseblocks_cnt, dev->mtd_info.flash_erase_sector_size);
	dev->mtd_info.flash_size = total_size;

	memset(dev->mtd_info.reserved, 0, sizeof(__u32) * 3);
}

int proxy_device_add_new_virtual_device(
    u32 *id, const struct uapi_nand_memory_organization *src_memorg)
{
	int ret;
	u32 new_id;
	struct ufedm_proxy_device *dev;

	ret = verify_nand_memory_organization(src_memorg);
	if (ret < 0)
		return ret;

	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev) {
		return -ENOMEM;
	}

	/* From now on, only put_device() may free this struct. */
	device_initialize(&dev->device);
	dev->device.class = s_proxy_dev_class.device_class;
	dev->device.release = proxy_device_release;

	mutex_lock(&devices_lock);

	ret =
	    xa_alloc(&devices, &new_id, dev, XA_LIMIT(0, UINT_MAX), GFP_KERNEL);
	if (ret != 0) {
		goto failed_unlock;
	}

	/* Set this before the upper MTD is registered, as it can be used
	 * immediately after that.
	 */
	ret = proxy_device_initialize_internals(dev, new_id, NULL);
	if (ret != 0)
		goto failed_proxy_device_create;

	/* Data bytes per page, OOB size not included */
	dev->page_data_size = src_memorg->page_datasize;
	dev->page_oob_size = src_memorg->page_oobsize;

	init_mtd_info_with_uapi_src(dev, src_memorg);
	ret = proxy_device_create_locked(dev);
	if (ret != 0)
		goto failed_proxy_device_create;

	ret = upper_mtd_create_virtual_device(
	    &dev->upper_mtd_dev, dev, src_memorg);
	if (ret != 0) {
		proxy_device_destroy(dev);
		remove_device_from_array(new_id);
		mutex_unlock(&devices_lock);
		return ret;
	}

	*id = new_id;

	mutex_unlock(&devices_lock);
	return 0;

failed_proxy_device_create:
	xa_erase(&devices, new_id);
failed_unlock:
	mutex_unlock(&devices_lock);
	put_device(&dev->device);
	return ret;
}

static struct ufedm_proxy_device *__proxy_device_get_locked(u32 minor_id)
{
	return xa_load(&devices, minor_id);
}

int proxy_device_try_put_last(unsigned long minor)
{
	int ret;
	struct ufedm_proxy_device *dev;
	struct upper_mtd *upper_mtd_dev;

	mutex_lock(&devices_lock);
	dev = __proxy_device_get_locked(minor);
	if (!dev) {
		ret = -ENODEV;
		goto exit;
	}

	upper_mtd_dev = &dev->upper_mtd_dev;

	/* We use the same ref count for opening an upper MTD file and
	 * acquiring the device internally in the kernel for proxy ops.
	 */
	mutex_lock(&upper_mtd_dev->lock);
	if (refcount_read(&upper_mtd_dev->refs) != 1) {
		mutex_unlock(&upper_mtd_dev->lock);
		ret = -EBUSY;
		goto exit;
	}

	upper_mtd_dev->dying = true;
	mutex_unlock(&upper_mtd_dev->lock);

	mtd_device_unregister(nanddev_to_mtd(&upper_mtd_dev->base));

	proxy_device_destroy(dev);
	remove_device_from_array(dev->id);
	ret = 0;

exit:
	mutex_unlock(&devices_lock);
	return ret;
}

void proxy_device_put(struct ufedm_proxy_device *dev)
{
	refcount_dec(&dev->upper_mtd_dev.refs);
}

struct ufedm_proxy_device *proxy_device_get(unsigned long minor)
{
	struct ufedm_proxy_device *dev;
	mutex_lock(&devices_lock);
	dev = __proxy_device_get_locked(minor);
	if (dev)
		refcount_inc(&dev->upper_mtd_dev.refs);
	mutex_unlock(&devices_lock);
	return dev;
}

static void cleanup_devices(void)
{
	struct ufedm_proxy_device *dev;
	struct upper_mtd *upper_mtd_dev;
	unsigned long index;

	xa_for_each(&devices, index, dev)
	{
		upper_mtd_dev = &dev->upper_mtd_dev;
		mtd_device_unregister(nanddev_to_mtd(&upper_mtd_dev->base));
		proxy_device_destroy(dev);
		remove_device_from_array(dev->id);
	}

	xa_destroy(&devices);
}

int proxy_device_class_init(void)
{
	int ret;

	s_proxy_dev_class.device_class = class_create(PROXY_DEVICE_NAME);
	if (IS_ERR(s_proxy_dev_class.device_class))
		return PTR_ERR(s_proxy_dev_class.device_class);

	ret = alloc_chrdev_region(&s_proxy_dev_class.devno, 0,
	    MAX_PROXY_DEVICE_MINORS, PROXY_DEVICE_NAME);
	if (ret != 0)
		goto failed_chrdev_region_alloc;

	pr_info(
	    "ufedm: registered proxydev class, major=%d, up to %zu devices\n",
	    MAJOR(s_proxy_dev_class.devno), (size_t)MAX_PROXY_DEVICE_MINORS);

	return 0;

failed_chrdev_region_alloc:
	class_destroy(s_proxy_dev_class.device_class);
	return ret;
}

void proxy_device_class_exit(void)
{
	cleanup_devices();
	unregister_chrdev_region(
	    s_proxy_dev_class.devno, MAX_PROXY_DEVICE_MINORS);
	class_destroy(s_proxy_dev_class.device_class);
}
